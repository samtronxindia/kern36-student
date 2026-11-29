/* ACPI Embedded Controller driver (ACPI 6.5 chapter 12). On laptops the EC owns the
 * battery gauge, the AC detect line, the lid switch, fans and hotkeys; the firmware's AML
 * reaches it through "EmbeddedControl" operation regions (space 3), which ACPICA hands to
 * the address-space handler below, one byte at a time.
 *
 * Where the EC is: the ECDT table (an "early" EC description, ACPI 5.2.15, so AML that runs
 * during _INI can already use it) or the PNP0C09 device's _CRS (first I/O resource = DATA,
 * second = SC). Its SCI events arrive on the GPE named by ECDT.GPE_BIT or _GPE: the GPE
 * handler (interrupt context) only queues a query; the query work (acpid) sends QR_EC and
 * evaluates the _Qxx method whose number the EC returned (e.g. _Q20 = "AC plugged in",
 * which then Notify()s the AC adapter).
 *
 * The protocol is ec_proto.c. _REG(3, 1) tells the AML "the EC region is usable now"
 * (firmware typically sets an ECAV/ECOK flag there and refuses to touch the EC before).
 * Order, as in Linux: the ECDT EC gets its handler right after the tables are loaded but
 * WITHOUT running _REG (AcpiInstallAddressSpaceHandlerNo_Reg); after AcpiInitializeObjects
 * (every _INI has run) acpi_ec_init() runs the EC's _REG, or finds the PNP0C09 device and
 * installs the handler there (which runs _REG). An EC that does not respond at all (status
 * 0xFF: nothing at those ports) gets no handler, so _REG is never called and well-written
 * AML stays away from it.
 *
 * Test mode (acpitest=ec / acpitest=ecpower, kernel/tests/acpi/): QEMU has no EC, so the
 * EC's ports are served by the simulated EC of ec_sim.c instead of inb/outb, and the
 * tick hook injects events as a real EC's GPE would (see the end of this file). */
#include "acpi.h"
#include "acpi_internal.h"
#include "ec_proto.h"
#include "ec_sim.h"
#include <kernel/io.h>
#include <kernel/printk.h>
#include <kernel/string.h>
#include <kernel/timer.h>

static struct ec_dev ec;
static int ec_present, ec_from_ecdt, ec_gpe_on;
static ACPI_HANDLE ec_handle;
static uint32_t ec_gpe, ec_glk;
static volatile int query_pending;
static uint64_t gpe_count, query_count, errors_logged;

static uint8_t k_inb(void *c, uint16_t p) { (void)c; return inb(p); }
static void k_outb(void *c, uint16_t p, uint8_t v) { (void)c; outb(p, v); }
static void k_udelay(void *c, uint32_t us) { (void)c; timer_udelay(us); }
static uint64_t k_now_us(void *c) { (void)c; return timer_ns() / 1000; }

/* acpitest=ec|ecpower: the simulated EC. Its state is shared with the tick hook (interrupt
 * context), hence irq_save around every access. */
static struct ec_sim sim;
static int sim_mode;
static uint8_t s_inb(void *c, uint16_t p) {
    (void)c;
    uint64_t f = irq_save();
    uint8_t v = ec_sim_inb(&sim, p);
    irq_restore(f);
    return v;
}
static void s_outb(void *c, uint16_t p, uint8_t v) {
    (void)c;
    uint64_t f = irq_save();
    ec_sim_outb(&sim, p, v);
    irq_restore(f);
}

static void ec_setup(uint16_t data, uint16_t sc) {
    memset(&ec, 0, sizeof ec);
    ec.data_port = data;
    ec.sc_port = sc;
    ec.io = (struct ec_io){ k_inb, k_outb, k_udelay, k_now_us, NULL };
    if (acpi_testing("ec") || acpi_testing("ecpower")) {
        sim_mode = 1;
        ec_sim_init(&sim, data, sc, 3);
        sim.ram[0x30] = 45;                       /* k36test.asl: ETMP, 45 C */
        ec_sim_queue_event(&sim, 0x20);           /* pending at boot: _Q20 */
        ec.io = (struct ec_io){ s_inb, s_outb, k_udelay, k_now_us, NULL };
        kprintf("acpi: acpitest=%s: the EC at ports 0x%x/0x%x is SIMULATED (kernel/acpi/ec_sim.c)\n",
                acpi_test, data, sc);
    }
}

/* EmbeddedControl region access: Address is the EC byte offset (0-255). Wider accesses
 * are split into bytes, least significant first (ACPI 6.5 12.3). */
static ACPI_STATUS ec_space(UINT32 Function, ACPI_PHYSICAL_ADDRESS Address, UINT32 BitWidth,
                            UINT64 *Value, void *HandlerContext, void *RegionContext) {
    (void)HandlerContext; (void)RegionContext;
    uint32_t bytes = BitWidth / 8;
    if (!Value || !bytes || BitWidth % 8 || Address + bytes > 256) return AE_BAD_PARAMETER;
    int write = (Function & ACPI_IO_MASK) == ACPI_WRITE;
    UINT32 glk = 0;
    if (ec_glk && ACPI_FAILURE(AcpiAcquireGlobalLock(1000, &glk))) return AE_TIME;
    int r = 0;
    if (!write) *Value = 0;
    for (uint32_t i = 0; i < bytes && r == 0; i++) {
        uint8_t b;
        if (write) r = ec_write(&ec, (uint8_t)(Address + i), (uint8_t)(*Value >> (8 * i)));
        else if ((r = ec_read(&ec, (uint8_t)(Address + i), &b)) == 0) *Value |= (UINT64)b << (8 * i);
    }
    if (ec_glk) AcpiReleaseGlobalLock(glk);
    if (r) {
        if (errors_logged++ < 10 || acpi_debug) {
            char m[64];
            kprintf("acpi: EC %s of byte 0x%lx failed: %s%s (during %s, method %s)\n",
                    write ? "write" : "read", (unsigned long)Address, ec.last_error,
                    ec.dead ? "; EC now disabled" : "", acpi_phase_name(), acpi_current_method(m, sizeof m));
        }
        return AE_TIME;
    }
    return AE_OK;
}

static void query_work(void *arg) {
    (void)arg;
    for (int i = 0; i < 8; i++) {          /* bounded: a stuck SCI_EVT must not loop forever */
        uint8_t q;
        if (ec_query(&ec, &q) != 0) { kprintf("acpi: EC query failed: %s\n", ec.last_error); break; }
        if (!q) break;                      /* no (more) events */
        char method[5] = { '_', 'Q', "0123456789ABCDEF"[q >> 4], "0123456789ABCDEF"[q & 15], 0 };
        query_count++;
        ACPI_STATUS st = AcpiEvaluateObject(ec_handle, method, NULL, NULL);
        if (ACPI_FAILURE(st) && st != AE_NOT_FOUND)
            kprintf("acpi: EC %s: %s\n", method, AcpiFormatException(st));
        else acpi_dbg("acpi: EC event 0x%02x -> %s%s\n", q, method, st == AE_NOT_FOUND ? " (no such method)" : "");
    }
    query_pending = 0;
}

/* Interrupt context (ACPICA's SCI handler -> GPE dispatch). Reading SC is side-effect free,
 * so it is safe even if acpid is in the middle of a transaction. */
static UINT32 ec_gpe_handler(ACPI_HANDLE dev, UINT32 num, void *ctx) {
    (void)dev; (void)num; (void)ctx;
    gpe_count++;
    if (!ec.dead && !query_pending && (ec_status(&ec) & EC_STS_SCI_EVT)) {
        query_pending = 1;
        if (acpi_defer(query_work, NULL) < 0) query_pending = 0;
    }
    return ACPI_REENABLE_GPE;
}

static int ec_alive(const char *where) {
    uint8_t s = ec_status(&ec);
    if (s == 0xFF) {
        kprintf("acpi: EC (%s) at ports 0x%x/0x%x does not respond (status 0xFF): not used\n",
                where, ec.data_port, ec.sc_port);
        return 0;
    }
    return 1;
}

static void ec_install_gpe(void) {
    if (ec_gpe_on || !ec_present || ec_gpe == 0xFFFFFFFF) return;
    ACPI_STATUS st = AcpiInstallGpeHandler(NULL, ec_gpe, ACPI_GPE_EDGE_TRIGGERED, ec_gpe_handler, NULL);
    if (ACPI_SUCCESS(st)) st = AcpiEnableGpe(NULL, ec_gpe);
    if (ACPI_FAILURE(st)) { kprintf("acpi: EC GPE 0x%x: %s (no EC events)\n", ec_gpe, AcpiFormatException(st)); return; }
    ec_gpe_on = 1;
    if (ec_status(&ec) & EC_STS_SCI_EVT) { query_pending = 1; acpi_defer(query_work, NULL); }
}

int acpi_ec_early_init(void) {
    ACPI_TABLE_HEADER *t;
    if (ACPI_FAILURE(AcpiGetTable(ACPI_SIG_ECDT, 1, &t))) return 0;
    ACPI_TABLE_ECDT *e = (ACPI_TABLE_ECDT *)t;
    if (e->Control.SpaceId != ACPI_ADR_SPACE_SYSTEM_IO || e->Data.SpaceId != ACPI_ADR_SPACE_SYSTEM_IO ||
        !e->Control.Address || !e->Data.Address) {
        kprintf("acpi: ECDT present but empty or not port I/O; using the DSDT EC instead\n");
        return 0;
    }
    ec_setup((uint16_t)e->Data.Address, (uint16_t)e->Control.Address);
    if (!ec_alive("ECDT")) return 0;
    if (ACPI_FAILURE(AcpiGetHandle(NULL, (char *)e->Id, &ec_handle))) ec_handle = ACPI_ROOT_OBJECT;
    /* _REG runs later, after _INI (acpi_ec_init), as Linux does. */
    ACPI_STATUS st = AcpiInstallAddressSpaceHandlerNo_Reg(ec_handle, ACPI_ADR_SPACE_EC, ec_space, NULL, NULL);
    if (ACPI_FAILURE(st)) { kprintf("acpi: ECDT EC handler: %s\n", AcpiFormatException(st)); return 0; }
    ec_present = ec_from_ecdt = 1;
    ec_gpe = e->Gpe;
    kprintf("acpi: EC from ECDT %s: data 0x%x, command 0x%x, GPE 0x%x\n", (char *)e->Id,
            ec.data_port, ec.sc_port, ec_gpe);
    return 1;
}

struct io_pick { int n; uint16_t port[2]; };
static ACPI_STATUS io_cb(ACPI_RESOURCE *r, void *ctx) {
    struct io_pick *p = ctx;
    if (p->n >= 2) return AE_OK;
    if (r->Type == ACPI_RESOURCE_TYPE_IO) p->port[p->n++] = r->Data.Io.Minimum;
    else if (r->Type == ACPI_RESOURCE_TYPE_FIXED_IO) p->port[p->n++] = r->Data.FixedIo.Address;
    return AE_OK;
}

static ACPI_STATUS ec_dev_cb(ACPI_HANDLE h, UINT32 level, void *ctx, void **ret) {
    (void)level; (void)ctx; (void)ret;
    char path[64];
    acpi_path(h, path, sizeof path);
    if (ec_present) {
        if (h != ec_handle) kprintf("acpi: second EC %s ignored\n", path);
        return AE_OK;
    }
    struct io_pick pick = { 0, { 0, 0 } };
    ACPI_BUFFER crs = { ACPI_ALLOCATE_BUFFER, NULL };
    if (ACPI_SUCCESS(AcpiGetCurrentResources(h, &crs))) {
        AcpiWalkResourceBuffer(&crs, io_cb, &pick);
        AcpiOsFree(crs.Pointer);
    }
    if (pick.n < 2) { kprintf("acpi: EC %s: _CRS has no two I/O ports\n", path); return AE_OK; }
    ec_setup(pick.port[0], pick.port[1]);
    uint64_t v;
    ec_gpe = acpi_eval_int(h, "_GPE", &v) == 0 ? (uint32_t)v : 0xFFFFFFFF;
    if (ec_gpe == 0xFFFFFFFF)   /* absent, or the package form (a GPE block device): unsupported */
        kprintf("acpi: EC %s: no integer _GPE: EC events (_Qxx) will not be seen\n", path);
    ec_glk = acpi_eval_int(h, "_GLK", &v) == 0 ? (uint32_t)v : 0;
    if (!ec_alive(path)) return AE_OK;
    ec_handle = h;
    ACPI_STATUS st = AcpiInstallAddressSpaceHandler(h, ACPI_ADR_SPACE_EC, ec_space, NULL, NULL);
    if (ACPI_FAILURE(st)) { kprintf("acpi: EC %s handler: %s\n", path, AcpiFormatException(st)); return AE_OK; }
    ec_present = 1;
    kprintf("acpi: EC %s: data 0x%x, command 0x%x, GPE %s%x%s\n", path, ec.data_port, ec.sc_port,
            ec_gpe == 0xFFFFFFFF ? "none " : "0x", ec_gpe == 0xFFFFFFFF ? 0 : ec_gpe,
            ec_glk ? ", uses the global lock" : "");
    return AE_OK;
}

void acpi_ec_init(void) {
    if (!ec_from_ecdt) AcpiGetDevices("PNP0C09", ec_dev_cb, NULL, NULL);
    else {
        /* The ECDT's path should name the PNP0C09 device; use its _GLK, and run the _REG
         * methods that AcpiInstallAddressSpaceHandlerNo_Reg skipped. */
        uint64_t v;
        if (ec_handle != ACPI_ROOT_OBJECT && acpi_eval_int(ec_handle, "_GLK", &v) == 0) ec_glk = (uint32_t)v;
        ACPI_STATUS st = AcpiExecuteRegMethods(ec_handle, ACPI_ADR_SPACE_EC);
        if (ACPI_FAILURE(st)) kprintf("acpi: ECDT EC _REG: %s\n", AcpiFormatException(st));
    }
    ec_install_gpe();
}

void acpi_ec_report(struct acpi_text *t) {
    if (!ec_present) { acpi_tprintf(t, "ec none\n"); return; }
    if (sim_mode) acpi_tprintf(t, "ec_simulated 1\n");
    acpi_tprintf(t, "ec %s\nec_ports 0x%x,0x%x\nec_gpe %d\nec_transactions %lu\nec_timeouts %lu\n"
                 "ec_gpe_events %lu\nec_queries %lu\n", ec.dead ? "dead" : "ok", ec.data_port, ec.sc_port,
                 ec_gpe == 0xFFFFFFFF ? -1 : (int)ec_gpe, ec.transactions, ec.timeouts, gpe_count, query_count);
}

/* ---- acpitest=ec|ecpower: event injection ----------------------------------------------
 * Called from the timer tick hook (osl.c), i.e. in interrupt context like a real GPE. Once
 * acpid runs, a queued event is "raised" by calling the GPE handler directly (QEMU cannot
 * set a GPE status bit): 1 s later event 0x21 (k36test.asl _Q21: battery information
 * changed, lid notify), and with ecpower 3 s later 0x22 (_Q22: Notify(PWRB, 0x80), the
 * control-method power button). */
void acpi_ec_test_tick(void) {
    static uint64_t t0;
    static int stage;
    if (!sim_mode || !ec_gpe_on || acpi_worker_pid() <= 0 || stage >= 2) return;
    uint64_t now = timer_ns();
    if (!t0) { t0 = now; return; }
    if (stage == 0 && now - t0 > 1000000000ULL) {
        stage = 1;
        ec_sim_queue_event(&sim, 0x21);
        ec_gpe_handler(NULL, ec_gpe, NULL);
    } else if (stage == 1 && now - t0 > 4000000000ULL) {
        stage = 2;
        if (acpi_testing("ecpower")) {
            ec_sim_queue_event(&sim, 0x22);
            ec_gpe_handler(NULL, ec_gpe, NULL);
        }
    }
}
