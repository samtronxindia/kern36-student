/* The ACPICA OS services layer (OSL) for kern36: every AcpiOs* function the imported
 * interpreter calls (third_party/acpica/source/include/acpiosxf.h), implemented on the
 * kernel's own primitives. Read docs/acpi.md "The OS services layer" first.
 *
 * Concurrency (kernel/include/kernel/proc.h): one CPU, kernel code is not preempted.
 *  - ACPICA "spinlocks" protect data shared with the SCI handler: irq_save/irq_restore.
 *  - Semaphores (and ACPICA's mutexes, which it builds on binary semaphores) are a counter
 *    plus a wait queue. A process that must wait sleeps on the queue. Before the scheduler
 *    runs there is only the boot thread: an unavailable semaphore can then never become
 *    available (no other thread exists, interrupt handlers never signal semaphores), so a
 *    timed wait just waits out its timeout and an endless wait is refused with AE_TIME and
 *    a log line instead of hanging the boot.
 *  - AcpiOsExecute (Notify handlers, GPE control methods, EC queries) queues work for the
 *    "acpid" kernel thread. That thread can only be created once the scheduler runs and
 *    init is PID 1; a timer tick hook creates it the first time the CPU is idle (the idle
 *    thread is interrupted only in its `sti; hlt`, so no process-table update can be
 *    half-done at that moment). Work queued during boot runs from acpi_worker_drain(). */
#include "acpi.h"
#include "accommon.h"
#include "acpi_internal.h"
#include <kernel/core.h>
#include <kernel/io.h>
#include <kernel/mm.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/string.h>
#include <kernel/timer.h>

static const char *volatile phase;               /* bring-up watchdog, see the end */
static volatile uint64_t phase_start, phase_next_report;
const char *acpi_current_method(char *buf, size_t cap);
static void phase_watchdog(void);

/* ---- start-up / shutdown --------------------------------------------------------- */

ACPI_STATUS AcpiOsInitialize(void) { return AE_OK; }
ACPI_STATUS AcpiOsTerminate(void) { return AE_OK; }

ACPI_PHYSICAL_ADDRESS AcpiOsGetRootPointer(void) {
    /* UEFI gives the RSDP in the system table; the bootloader passes it in boot_info.
     * (AcpiFindRootPointer scans the legacy BIOS areas, which UEFI machines lack.) */
    return (ACPI_PHYSICAL_ADDRESS)acpi_rsdp_phys();
}

/* No overrides: we run the firmware's own tables and its own _OS_/_REV values. */
ACPI_STATUS AcpiOsPredefinedOverride(const ACPI_PREDEFINED_NAMES *InitVal, ACPI_STRING *NewVal) {
    (void)InitVal;
    if (!NewVal) return AE_BAD_PARAMETER;
    *NewVal = NULL;
    return AE_OK;
}
ACPI_STATUS AcpiOsTableOverride(ACPI_TABLE_HEADER *ExistingTable, ACPI_TABLE_HEADER **NewTable) {
    (void)ExistingTable;
    if (!NewTable) return AE_BAD_PARAMETER;
    *NewTable = NULL;
    return AE_OK;
}
ACPI_STATUS AcpiOsPhysicalTableOverride(ACPI_TABLE_HEADER *ExistingTable,
                                        ACPI_PHYSICAL_ADDRESS *NewAddress, UINT32 *NewTableLength) {
    (void)ExistingTable;
    if (!NewAddress || !NewTableLength) return AE_BAD_PARAMETER;
    *NewAddress = 0;
    *NewTableLength = 0;
    return AE_OK;
}

/* ---- memory ------------------------------------------------------------------------ */

void *AcpiOsAllocate(ACPI_SIZE Size) { return kmalloc((size_t)Size); }
void AcpiOsFree(void *Memory) { kfree(Memory); }

/* Physical memory: tables (ACPI reclaim/NVS, sometimes "reserved") and operation regions
 * (SystemMemory: chipset MMIO, NVS variables), anywhere in the physical space.
 *  - RAM-like ranges below vmm_hhdm_limit(): the direct map (HHDM, write-back).
 *  - Everything else (reserved, MMIO, holes, or above the direct map): a strong-uncached
 *    mapping from vmm_map_mmio, or write-back vmm_map_phys for RAM above the direct map.
 * The vmm has no way to give virtual address space back, so mappings outside the HHDM are
 * cached in a small table and reused by later calls for the same pages (ACPICA maps the
 * same windows over and over); AcpiOsUnmapMemory drops a reference and, when the table is
 * full, an unreferenced entry is really unmapped (vmm_unmap_page) to make room. */
#define MAP_CACHE 256
struct mapping { uint64_t phys, len; uint8_t *virt; int refs; uint64_t last_use; };
static struct mapping maps[MAP_CACHE];
static uint64_t map_clock;

static int ram_like(uint64_t base, uint64_t end) {
    const struct boot_info *bi = acpi_bootinfo;
    if (!bi) return 0;
    for (uint64_t i = 0; i < bi->mmap_count; i++) {
        const struct boot_mmap_entry *e = &bi->mmap[i];
        if (base < e->base || end > e->base + e->length) continue;
        switch (e->type) {
        case BOOT_MEM_USABLE: case BOOT_MEM_ACPI_RECLAIM: case BOOT_MEM_ACPI_NVS:
        case BOOT_MEM_BOOTLOADER: case BOOT_MEM_KERNEL: case BOOT_MEM_EFI_RUNTIME:
            return 1;
        default:
            return 0;
        }
    }
    return 0;
}

void *AcpiOsMapMemory(ACPI_PHYSICAL_ADDRESS Where, ACPI_SIZE Length) {
    uint64_t phys = Where, len = Length ? Length : 1;
    uint64_t base = PAGE_ALIGN_DOWN(phys), end = PAGE_ALIGN_UP(phys + len);
    if (end < base) return NULL;
    int ram = ram_like(base, end);
    if (ram && end <= vmm_hhdm_limit()) return phys_to_virt(phys);
    uint64_t f = irq_save();
    struct mapping *free_slot = NULL, *victim = NULL;
    for (int i = 0; i < MAP_CACHE; i++) {
        struct mapping *m = &maps[i];
        if (!m->virt) { if (!free_slot) free_slot = m; continue; }
        if (base >= m->phys && end <= m->phys + m->len) {
            m->refs++;
            m->last_use = ++map_clock;
            irq_restore(f);
            return m->virt + (phys - m->phys);
        }
        if (!m->refs && m->len < (2ULL << 20) && (!victim || m->last_use < victim->last_use)) victim = m;
    }
    if (!free_slot && victim) {
        /* Ranges under 2 MiB are mapped with 4 KiB pages only, so they can be unmapped. */
        for (uint64_t off = 0; off < victim->len; off += PAGE_SIZE)
            vmm_unmap_page((uint64_t)victim->virt + off);
        victim->virt = NULL;
        free_slot = victim;
    }
    irq_restore(f);
    uint8_t *v = ram ? vmm_map_phys(base, end - base, VMM_WRITE | VMM_NX)
                     : vmm_map_mmio(base, end - base);
    if (!v) {
        kprintf("acpi: cannot map phys %lx+%lx\n", phys, len);
        return NULL;
    }
    acpi_dbg("acpi: mapped %lx-%lx %s at %p\n", base, end - 1, ram ? "WB" : "UC", (void *)v);
    f = irq_save();
    int cached = 0;
    if (free_slot && !free_slot->virt) {
        *free_slot = (struct mapping){ base, end - base, v, 1, ++map_clock };
        cached = 1;
    }
    irq_restore(f);
    static int warned;
    if (!cached && !warned++)
        kprintf("acpi: mapping cache full (%d entries in use): %lx+%lx mapped uncached-in-table; "
                "its virtual range is never reused\n", MAP_CACHE, phys, len);
    return v + (phys - base);
}

void AcpiOsUnmapMemory(void *LogicalAddress, ACPI_SIZE Size) {
    (void)Size;
    uint64_t va = (uint64_t)LogicalAddress;
    if (va >= VMM_HHDM_BASE && va < VMM_HHDM_BASE + vmm_hhdm_limit()) return;
    uint64_t f = irq_save();
    for (int i = 0; i < MAP_CACHE; i++) {
        struct mapping *m = &maps[i];
        if (m->virt && va >= (uint64_t)m->virt && va < (uint64_t)m->virt + m->len) {
            if (m->refs > 0) m->refs--;
            break;
        }
    }
    irq_restore(f);
}

ACPI_STATUS AcpiOsGetPhysicalAddress(void *LogicalAddress, ACPI_PHYSICAL_ADDRESS *PhysicalAddress) {
    if (!LogicalAddress || !PhysicalAddress) return AE_BAD_PARAMETER;
    uint64_t p = vmm_virt_to_phys((uint64_t)LogicalAddress);
    if (!p) return AE_ERROR;
    *PhysicalAddress = p;
    return AE_OK;
}

/* ---- port, memory and PCI configuration I/O --------------------------------------- */

ACPI_STATUS AcpiOsReadPort(ACPI_IO_ADDRESS Address, UINT32 *Value, UINT32 Width) {
    phase_watchdog();
    uint16_t port = (uint16_t)Address;
    switch (Width) {
    case 8:  *Value = inb(port); break;
    case 16: *Value = inw(port); break;
    case 32: *Value = inl(port); break;
    default: return AE_BAD_PARAMETER;
    }
    return AE_OK;
}

ACPI_STATUS AcpiOsWritePort(ACPI_IO_ADDRESS Address, UINT32 Value, UINT32 Width) {
    uint16_t port = (uint16_t)Address;
    switch (Width) {
    case 8:  outb(port, (uint8_t)Value); break;
    case 16: outw(port, (uint16_t)Value); break;
    case 32: outl(port, Value); break;
    default: return AE_BAD_PARAMETER;
    }
    return AE_OK;
}

ACPI_STATUS AcpiOsReadMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64 *Value, UINT32 Width) {
    phase_watchdog();
    void *p = AcpiOsMapMemory(Address, Width / 8);
    if (!p) return AE_NO_MEMORY;
    switch (Width) {
    case 8:  *Value = *(volatile uint8_t *)p; break;
    case 16: *Value = *(volatile uint16_t *)p; break;
    case 32: *Value = *(volatile uint32_t *)p; break;
    case 64: *Value = *(volatile uint64_t *)p; break;
    default: AcpiOsUnmapMemory(p, Width / 8); return AE_BAD_PARAMETER;
    }
    AcpiOsUnmapMemory(p, Width / 8);
    return AE_OK;
}

ACPI_STATUS AcpiOsWriteMemory(ACPI_PHYSICAL_ADDRESS Address, UINT64 Value, UINT32 Width) {
    void *p = AcpiOsMapMemory(Address, Width / 8);
    if (!p) return AE_NO_MEMORY;
    switch (Width) {
    case 8:  *(volatile uint8_t *)p = (uint8_t)Value; break;
    case 16: *(volatile uint16_t *)p = (uint16_t)Value; break;
    case 32: *(volatile uint32_t *)p = (uint32_t)Value; break;
    case 64: *(volatile uint64_t *)p = Value; break;
    default: AcpiOsUnmapMemory(p, Width / 8); return AE_BAD_PARAMETER;
    }
    AcpiOsUnmapMemory(p, Width / 8);
    return AE_OK;
}

/* PCI_Config operation regions and ACPICA's own PCI probing (e.g. the root bridge's bus
 * number for a region's _ADR) go through the drivers' pci.h accessors: ECAM (from MCFG)
 * when pci_init found it, else ports 0xCF8/0xCFC. The device need not be one pci_init
 * recorded, so a temporary struct pci_device carries just the address. */
static struct pci_device pci_addr(const ACPI_PCI_ID *id) {
    struct pci_device d;
    memset(&d, 0, sizeof d);
    d.segment = id->Segment;
    d.bus = (uint8_t)id->Bus;
    d.dev = (uint8_t)id->Device;
    d.func = (uint8_t)id->Function;
    return d;
}

ACPI_STATUS AcpiOsReadPciConfiguration(ACPI_PCI_ID *PciId, UINT32 Reg, UINT64 *Value, UINT32 Width) {
    if (!PciId || !Value || Reg > 4095) return AE_BAD_PARAMETER;
    struct pci_device d = pci_addr(PciId);
    switch (Width) {
    case 8:  *Value = pci_read8(&d, (uint16_t)Reg); break;
    case 16: *Value = pci_read16(&d, (uint16_t)Reg); break;
    case 32: *Value = pci_read32(&d, (uint16_t)Reg); break;
    case 64: *Value = pci_read32(&d, (uint16_t)Reg) | ((uint64_t)pci_read32(&d, (uint16_t)(Reg + 4)) << 32); break;
    default: return AE_BAD_PARAMETER;
    }
    return AE_OK;
}

ACPI_STATUS AcpiOsWritePciConfiguration(ACPI_PCI_ID *PciId, UINT32 Reg, UINT64 Value, UINT32 Width) {
    if (!PciId || Reg > 4095) return AE_BAD_PARAMETER;
    struct pci_device d = pci_addr(PciId);
    switch (Width) {
    case 8:  pci_write8(&d, (uint16_t)Reg, (uint8_t)Value); break;
    case 16: pci_write16(&d, (uint16_t)Reg, (uint16_t)Value); break;
    case 32: pci_write32(&d, (uint16_t)Reg, (uint32_t)Value); break;
    case 64: pci_write32(&d, (uint16_t)Reg, (uint32_t)Value);
             pci_write32(&d, (uint16_t)(Reg + 4), (uint32_t)(Value >> 32)); break;
    default: return AE_BAD_PARAMETER;
    }
    return AE_OK;
}

/* ---- spinlocks: interrupts off (one CPU) ------------------------------------------ */

static char lock_token;
ACPI_STATUS AcpiOsCreateLock(ACPI_SPINLOCK *OutHandle) {
    if (!OutHandle) return AE_BAD_PARAMETER;
    *OutHandle = &lock_token;           /* nothing to store: disabling interrupts is the lock */
    return AE_OK;
}
void AcpiOsDeleteLock(ACPI_SPINLOCK Handle) { (void)Handle; }
ACPI_CPU_FLAGS AcpiOsAcquireLock(ACPI_SPINLOCK Handle) { (void)Handle; return irq_save(); }
void AcpiOsReleaseLock(ACPI_SPINLOCK Handle, ACPI_CPU_FLAGS Flags) { (void)Handle; irq_restore(Flags); }

/* ---- semaphores --------------------------------------------------------------------- */

#define SEM_MAGIC 0x4b33364d
struct ksem { uint32_t magic, max; volatile uint32_t count; struct wait_queue wq; };

static int sched_running(void) {
    struct proc *p = proc_current();
    return p && proc_pid(p) != 0;      /* a real process or kernel thread, not idle/boot */
}

ACPI_STATUS AcpiOsCreateSemaphore(UINT32 MaxUnits, UINT32 InitialUnits, ACPI_SEMAPHORE *OutHandle) {
    if (!OutHandle || InitialUnits > MaxUnits) return AE_BAD_PARAMETER;
    struct ksem *s = kzalloc(sizeof *s);
    if (!s) return AE_NO_MEMORY;
    s->magic = SEM_MAGIC;
    s->max = MaxUnits;
    s->count = InitialUnits;
    *OutHandle = s;
    return AE_OK;
}

ACPI_STATUS AcpiOsDeleteSemaphore(ACPI_SEMAPHORE Handle) {
    struct ksem *s = Handle;
    if (!s || s->magic != SEM_MAGIC) return AE_BAD_PARAMETER;
    if (s->wq.head) kprintf("acpi: deleting a semaphore that has sleepers\n");
    s->magic = 0;
    kfree(s);
    return AE_OK;
}

ACPI_STATUS AcpiOsWaitSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units, UINT16 Timeout) {
    struct ksem *s = Handle;
    if (!s || s->magic != SEM_MAGIC || Units == 0) return AE_BAD_PARAMETER;
    uint64_t f = irq_save();
    if (s->count >= Units) { s->count -= Units; irq_restore(f); return AE_OK; }
    if (Timeout == 0) { irq_restore(f); return AE_TIME; }
    char m[64];
    if (!sched_running() && Timeout == ACPI_WAIT_FOREVER) {
        irq_restore(f);
        kprintf("acpi: endless wait on an unavailable semaphore before the scheduler runs "
                "(%s, method %s): refused (AE_TIME) instead of hanging the boot\n",
                acpi_phase_name(), acpi_current_method(m, sizeof m));
        return AE_TIME;
    }
    uint64_t start = timer_ns();
    uint64_t deadline = Timeout == ACPI_WAIT_FOREVER ? 0 : start + (uint64_t)Timeout * 1000000ULL;
    uint64_t next_warn = start + 10000000000ULL;
    while (s->count < Units) {
        uint64_t now = timer_ns();
        if (deadline && now >= deadline) { irq_restore(f); return AE_TIME; }
        uint64_t ms = deadline ? (deadline - now + 999999) / 1000000 : 1000;
        wq_sleep_timeout(&s->wq, 0, ms ? ms : 1);   /* before the scheduler: halts until an interrupt */
        phase_watchdog();
        if (!deadline && timer_ns() >= next_warn) {
            next_warn += 10000000000ULL;
            kprintf("acpi: pid %d still waiting for an ACPI semaphore after %lu s (method %s)\n",
                    proc_current() ? proc_pid(proc_current()) : -1,
                    (unsigned long)((timer_ns() - start) / 1000000000ULL), acpi_current_method(m, sizeof m));
        }
    }
    s->count -= Units;
    irq_restore(f);
    return AE_OK;
}

ACPI_STATUS AcpiOsSignalSemaphore(ACPI_SEMAPHORE Handle, UINT32 Units) {
    struct ksem *s = Handle;
    if (!s || s->magic != SEM_MAGIC || Units == 0) return AE_BAD_PARAMETER;
    uint64_t f = irq_save();
    if (s->count + Units > s->max && s->max != ACPI_NO_UNIT_LIMIT) {
        irq_restore(f);
        return AE_LIMIT;
    }
    s->count += Units;
    irq_restore(f);
    wq_wake_all(&s->wq);               /* every sleeper re-checks; few ever contend */
    return AE_OK;
}

/* ---- threads, deferred work ----------------------------------------------------------- */

ACPI_THREAD_ID AcpiOsGetThreadId(void) {
    /* Must be non-zero and distinct per thread: the boot thread is 1, processes pid+2. */
    struct proc *p = proc_current();
    return p ? (ACPI_THREAD_ID)proc_pid(p) + 2 : 1;
}

struct work { void (*fn)(void *); void *ctx; struct work *next; };
static struct work *work_head, *work_tail;
static struct wait_queue work_wq, done_wq;
static volatile int worker_busy, worker_wanted;
static int worker_pid;
static uint64_t work_count;

int acpi_worker_pid(void) { return worker_pid; }
uint64_t acpi_defer_count(void) { return work_count; }

int acpi_defer(void (*fn)(void *), void *ctx) {
    struct work *w = kmalloc(sizeof *w);     /* kmalloc is interrupt-safe (heap.c) */
    if (!w) return -1;
    w->fn = fn;
    w->ctx = ctx;
    w->next = NULL;
    uint64_t f = irq_save();
    if (work_tail) work_tail->next = w; else work_head = w;
    work_tail = w;
    work_count++;
    irq_restore(f);
    wq_wake_one(&work_wq);
    return 0;
}

static struct work *work_pop(void) {
    struct work *w = work_head;
    if (w) {
        work_head = w->next;
        if (!work_head) work_tail = NULL;
    }
    return w;
}

void acpi_worker_drain(void) {
    /* Boot thread only (no scheduler yet). Bounded: AML can queue Notify from a notify
     * handler, which must not keep the boot here forever. */
    for (int n = 0; n < 256; n++) {
        uint64_t f = irq_save();
        struct work *w = work_pop();
        irq_restore(f);
        if (!w) return;
        w->fn(w->ctx);
        kfree(w);
    }
    kprintf("acpi: more than 256 deferred ACPI events during boot; the rest waits for acpid\n");
}

static void worker_main(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t f = irq_save();
        while (!work_head) wq_sleep(&work_wq, 0);
        struct work *w = work_pop();
        worker_busy = 1;
        irq_restore(f);
        w->fn(w->ctx);
        kfree(w);
        f = irq_save();
        worker_busy = 0;
        irq_restore(f);
        wq_wake_all(&done_wq);
    }
}

ACPI_STATUS AcpiOsExecute(ACPI_EXECUTE_TYPE Type, ACPI_OSD_EXEC_CALLBACK Function, void *Context) {
    (void)Type;   /* one queue: the EC driver polls, so no work item waits for another */
    if (!Function) return AE_BAD_PARAMETER;
    return acpi_defer(Function, Context) == 0 ? AE_OK : AE_NO_MEMORY;
}

void AcpiOsWaitEventsComplete(void) {
    if (!sched_running()) { acpi_worker_drain(); return; }
    if (proc_pid(proc_current()) == worker_pid) return;     /* called from a work item */
    uint64_t f = irq_save();
    for (int i = 0; (work_head || worker_busy) && i < 300; i++)   /* at most ~30 s */
        wq_sleep_timeout(&done_wq, 0, 100);
    irq_restore(f);
}

/* ---- time ------------------------------------------------------------------------------ */

static int irqs_on(void) {
    uint64_t fl;
    __asm__ volatile("pushfq; popq %0" : "=r"(fl));
    return (fl >> 9) & 1;
}

void AcpiOsSleep(UINT64 Milliseconds) {
    phase_watchdog();
    if (sched_running()) sched_sleep_ms(Milliseconds);   /* AML Sleep(): let others run */
    else if (irqs_on()) timer_sleep_ms(Milliseconds);
    else timer_udelay(Milliseconds * 1000);
}

void AcpiOsStall(UINT32 Microseconds) { phase_watchdog(); timer_udelay(Microseconds); }

UINT64 AcpiOsGetTimer(void) { return timer_ns() / 100; }   /* 100 ns units */

/* ---- interrupts: the SCI ------------------------------------------------------------- */

struct osd { ACPI_OSD_HANDLER fn; void *ctx; UINT32 irq; uint32_t gsi; int used; };
static struct osd osds[4];

static int osd_call(void *ctx) {
    struct osd *o = ctx;
    return o->fn(o->ctx) == ACPI_INTERRUPT_HANDLED;
}

ACPI_STATUS AcpiOsInstallInterruptHandler(UINT32 InterruptNumber, ACPI_OSD_HANDLER ServiceRoutine,
                                          void *Context) {
    if (!ServiceRoutine) return AE_BAD_PARAMETER;
    struct osd *o = NULL;
    for (int i = 0; i < 4; i++) {
        if (osds[i].used && osds[i].irq == InterruptNumber) return AE_ALREADY_EXISTS;
        if (!osds[i].used && !o) o = &osds[i];
    }
    if (!o) return AE_NO_MEMORY;
    /* FADT SCI_INT is an ISA IRQ number subject to the MADT overrides; without an override
     * the SCI is level-triggered, active-low (ACPI 6.5 5.2.12.5 note on the SCI). */
    int level = 1, low = 1;
    uint32_t gsi = InterruptNumber < 16 ? acpi_isa_to_gsi((uint8_t)InterruptNumber, 1, 1, &level, &low)
                                        : InterruptNumber;
    *o = (struct osd){ ServiceRoutine, Context, InterruptNumber, gsi, 1 };
    int vec = acpi_gsi_add(gsi, level, low, osd_call, NULL, o, "acpi-sci");
    if (vec < 0) {
        o->used = 0;
        kprintf("acpi: cannot install the SCI on IRQ %u / GSI %u\n", InterruptNumber, gsi);
        return AE_ERROR;
    }
    kprintf("acpi: SCI IRQ %u -> GSI %u (%s, active-%s), vector 0x%x\n", InterruptNumber, gsi,
            level ? "level" : "edge", low ? "low" : "high", vec);
    return AE_OK;
}

ACPI_STATUS AcpiOsRemoveInterruptHandler(UINT32 InterruptNumber, ACPI_OSD_HANDLER ServiceRoutine) {
    for (int i = 0; i < 4; i++) {
        struct osd *o = &osds[i];
        if (o->used && o->irq == InterruptNumber && o->fn == ServiceRoutine) {
            acpi_gsi_remove(o->gsi, osd_call, NULL, o);
            o->used = 0;
            return AE_OK;
        }
    }
    return AE_NOT_EXIST;
}

/* ---- the FACS global lock (ACPI 6.5 5.2.10.1): bit 0 pending, bit 1 owned ---------- */

int kern36_acpi_acquire_global_lock(void *facs) {
    volatile uint32_t *lock = &((ACPI_TABLE_FACS *)facs)->GlobalLock;
    uint32_t old, nw;
    do {
        old = *lock;
        nw = (old & ~3u) | 2u | ((old >> 1) & 1u);     /* owned; pending if it was owned */
    } while (!__atomic_compare_exchange_n(lock, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    return (nw & 3u) < 3u;                              /* acquired unless we set pending */
}

int kern36_acpi_release_global_lock(void *facs) {
    volatile uint32_t *lock = &((ACPI_TABLE_FACS *)facs)->GlobalLock;
    uint32_t old, nw;
    do {
        old = *lock;
        nw = old & ~3u;
    } while (!__atomic_compare_exchange_n(lock, &old, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
    return old & 1u;                                    /* pending: firmware wants it (GBL_RLS) */
}

/* ---- output ------------------------------------------------------------------------------ */

void ACPI_INTERNAL_VAR_XFACE AcpiOsPrintf(const char *Format, ...) {
    va_list ap;
    va_start(ap, Format);
    AcpiOsVprintf(Format, ap);
    va_end(ap);
}

void AcpiOsVprintf(const char *Format, va_list Args) {
    /* ACPICA's own vsnprintf (utprint.c) understands every format ACPICA uses (%8.8X,
     * %*s, ...), which the kernel's kvsnprintf does not. */
    char buf[256];
    vsnprintf(buf, sizeof buf, Format, Args);
    kputs(buf);
}

void AcpiOsRedirectOutput(void *Destination) { (void)Destination; }

/* ---- misc --------------------------------------------------------------------------------- */

ACPI_STATUS AcpiOsSignal(UINT32 Function, void *Info) {
    if (Function == ACPI_SIGNAL_FATAL && Info) {
        ACPI_SIGNAL_FATAL_INFO *fi = Info;
        kprintf("acpi: AML Fatal() opcode: type 0x%x code 0x%x arg 0x%x (firmware reports a "
                "fatal error; continuing)\n", fi->Type, fi->Code, fi->Argument);
    } else if (Function == ACPI_SIGNAL_BREAKPOINT) {
        kprintf("acpi: AML Breakpoint: %s\n", Info ? (const char *)Info : "");
    }
    return AE_OK;
}

/* Called by ACPICA (hwsleep.c, hwesleep.c) right before it writes SLP_TYP|SLP_EN. For S5
 * we do that write ourselves and return AE_CTRL_TERMINATE, because ACPICA's own code, when
 * the machine is still running afterwards, stalls 10 s, writes again and then waits FOREVER
 * (with interrupts off) for WAK_STS - so a firmware whose S5 does not work would hang the
 * machine instead of letting machine_power_off() try its fallback. Here the wait is 2 s and
 * then acpi_power_off() returns to the caller. acpitest=s5fail skips the write (to test the
 * fallback path in QEMU). */
ACPI_STATUS AcpiOsEnterSleep(UINT8 SleepState, UINT32 RegaValue, UINT32 RegbValue) {
    if (SleepState != ACPI_STATE_S5) return AE_OK;
    if (acpi_testing("s5fail")) {
        kprintf("acpi: acpitest=s5fail: NOT writing SLP_TYP|SLP_EN\n");
        return AE_CTRL_TERMINATE;
    }
    ACPI_STATUS st = AcpiGbl_ReducedHardware
        ? AcpiWrite((UINT64)RegaValue, &AcpiGbl_FADT.SleepControl)
        : AcpiHwWritePm1Control(RegaValue, RegbValue);
    if (ACPI_FAILURE(st)) return st;
    for (int i = 0; i < 2000; i++) timer_udelay(1000);    /* power should be gone by now */
    return AE_CTRL_TERMINATE;
}

/* ---- bring-up phase watchdog + starting acpid (one timer tick hook) ------------------ */


void acpi_phase_begin(const char *what) {
    uint64_t now = timer_ns();
    if (phase) acpi_dbg("acpi: phase '%s' took %lu us\n", phase, (unsigned long)((now - phase_start) / 1000));
    phase_start = now;
    phase_next_report = phase_start + 5000000000ULL;
    phase = what;
    acpi_dbg("acpi: phase: %s\n", what);
}
void acpi_phase_end(void) {
    if (phase) acpi_dbg("acpi: phase '%s' took %lu us\n", phase, (unsigned long)((timer_ns() - phase_start) / 1000));
    phase = NULL;
}
const char *acpi_phase_name(void) { const char *p = phase; return p ? p : "runtime"; }

/* Name of the AML method the interpreter is executing, e.g. "\_SB.PCI0.LPCB.EC0._REG"
 * (deepest four levels). Read from ACPICA's walk list without locks: only for logging. */
const char *acpi_current_method(char *buf, size_t cap) {
    ACPI_THREAD_STATE *t = AcpiGbl_CurrentWalkList;
    ACPI_WALK_STATE *w = t ? t->WalkStateList : NULL;
    ACPI_NAMESPACE_NODE *n = w ? w->MethodNode : NULL;
    if (!n) { strlcpy(buf, "-", cap); return buf; }
    const ACPI_NAMESPACE_NODE *chain[4];
    int k = 0;
    for (; n && n->Parent && k < 4; n = n->Parent) chain[k++] = n;
    size_t pos = 0;
    buf[0] = 0;
    if (n && n->Parent) pos += (size_t)ksnprintf(buf, cap, "...");
    for (int i = k - 1; i >= 0 && pos < cap; i--)
        pos += (size_t)ksnprintf(buf + pos, cap - pos, "%s%.4s", (i == k - 1 && !(n && n->Parent)) ? "\\" : ".",
                                 chain[i]->Name.Ascii);
    return buf;
}

/* Called from the tick hook (after the scheduler starts) and from the OSL's I/O, stall and
 * sleep functions (before it: the boot thread is the one running AML, and AML that hangs
 * almost always polls a register or stalls; pure AML loops end after ACPICA's own 30 s
 * While() limit, AE_AML_LOOP_TIMEOUT). */
static void phase_watchdog(void) {
    if (!phase) return;
    uint64_t now = timer_ns();
    if (now < phase_next_report) return;
    char m[64];
    phase_next_report = now + 5000000000ULL;
    kprintf("acpi: WATCHDOG: '%s' running for %lu s, AML method %s (boot with acpi=off "
            "or acpi=noaml to skip ACPI)\n", phase, (unsigned long)((now - phase_start) / 1000000000ULL),
            acpi_current_method(m, sizeof m));
}

static void acpi_tick(void) {
    phase_watchdog();
    if (acpi_test[0]) acpi_ec_test_tick();
    if (worker_wanted && !worker_pid) {
        struct proc *p = proc_current();
        if (p && proc_pid(p) == 0) {          /* interrupted the idle thread's sti;hlt */
            int pid = kthread_create("acpid", worker_main, NULL, 0);
            worker_pid = pid > 0 ? pid : -1;
            /* Only with acpi=debug: this runs at the first idle moment, typically just
             * after a login prompt was printed, and would land behind it on the console
             * (tests look for the prompt at the end of the output). */
            if (pid > 0) acpi_dbg("acpi: acpid started (pid %d)\n", pid);
            else kprintf("acpi: cannot start acpid (%d); ACPI events will not be handled\n", pid);
            if (pid > 0 && work_head) wq_wake_one(&work_wq);
        }
    }
}

void acpi_osl_early_init(void) {
    static int done;
    if (done) return;
    done = 1;
    worker_wanted = 1;
    if (sched_tick_hook_register(acpi_tick) < 0)
        kprintf("acpi: no free tick hook: no watchdog, acpid not started\n");
}
