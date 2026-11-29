# ACPI: the ACPICA interpreter and the services built on it

Files: `third_party/acpica/` (imported), `kernel/acpi/` (ours), `kernel/include/kernel/acpi.h`,
`kernel/include/kernel/acpi_irq.h`, `user/bin/acpi.c`, `user/bin/lsacpi.c`,
`kernel/tests/acpi/`. Owner: the ACPI engineer (docs/CONVENTIONS.md, milestone 5).

Everything this document says about behaviour was checked in QEMU (section 10 lists the
tests and what each proves). Nothing has been run on real laptop firmware yet; section 12
says exactly what that leaves unproven.

## 1. What ACPI is, and why the kernel needs an interpreter

ACPI (Advanced Configuration and Power Interface, spec 6.5) is how PC firmware describes the
machine to the OS and how the OS asks the firmware to do platform-specific things. It has
two halves:

- **Static tables** in memory: the RSDP points to the XSDT, which lists tables such as the
  MADT (interrupt controllers), HPET, MCFG (PCI Express config space), FADT (fixed hardware:
  PM1 registers, the SCI interrupt, the reset register). kern36 has parsed these since
  milestone 1 (`kernel/acpi/acpi.c`) - that needs no interpreter, just C structs.
- **AML** (ACPI Machine Language): bytecode in the DSDT and SSDT tables that builds a tree of
  named objects, the **namespace** (`\_SB.PCI0.LPCB.EC0`, `\_SB.BAT0._BST`, ...), with
  *methods* the OS must execute. Everything that differs from one laptop to the next lives
  there: which GSI each PCI slot's INTA# pin is wired to (`_PRT`), how to read the battery
  (`_BST`, usually by talking to the embedded controller), what value to write to the PM1
  control register to power off (`\_S5`), what the lid switch says (`_LID`), which event
  happened when the firmware raises an SCI (`_Lxx`/`_Exx`/`_Qxx` methods).

AML is a real programming language (loops, mutexes, sleeping, I/O to any address space), so
the OS needs an interpreter. Writing one is a project of its own; kern36 imports ACPICA, the
reference implementation that Linux, FreeBSD, Haiku and many others use, and writes the glue:
the **OS services layer** (OSL), the bring-up sequence, and the drivers that use the
namespace.

## 2. What was imported and what was written here

| Imported (`third_party/acpica/`, see `README.kern36`) | Written for kern36 (`kernel/acpi/`) |
|---|---|
| ACPICA release 20260930 (commit e85aa3be): `source/components/{dispatcher, events, executer, hardware, namespace, parser, resources, tables, utilities}`, `source/include` - byte-identical to upstream (checked with `diff -r` against a clone of the tag) | `osl.c` every `AcpiOs*` function, acpid, the watchdog; `gsi.c` IOAPIC lines, sharing, storm protection |
| one documented change in `source/include/platform/acenv.h` (selects our platform header) | `bringup.c` `acpi_late_init()`, command line, fallback |
| `LICENSE.BSD-3-Clause` (the licence we use), `LICENSE.GPL-2.0-only` (as shipped) | `pci_irq.c` `_PRT`, link devices, bridges, `irq_register_pci()` |
| `kern36/ackern36.h`, `acpica.mk`, `README.kern36` (ours, kept in the import directory) | `power.c` power/sleep button, lid, S5 power-off, reset |
| | `ec.c` + `ec_proto.c` embedded controller; `ec_sim.c` a simulated EC for tests |
| | `battery.c` battery, AC adapter, thermal zones; `kinfo.c` text for `k36_kinfo` |
| | `irqtest.c` boot-time routing/storm tests; `acpica_libc.c` 5 string functions |
| | `user/bin/acpi.c`, `user/bin/lsacpi.c`, `kernel/tests/acpi/` |

Hooks in other subsystems (each a few lines): `kernel/main.c` calls `acpi_late_init(bi)`;
`kernel/arch/x86_64/usermode.c` calls `acpi_reset()` / `acpi_power_off()` first in
`machine_restart()` / `machine_power_off()`; `kernel/fs/sys_kinfo.c` passes codes 7-12 to
`acpi_kinfo()`; `kernel/drivers/net/e1000.c` asks `irq_register_pci()` for INTx; the USB
driver (`kernel/drivers/usb/xhci.c`) does the same through a weak reference. `user/sbin/init.c`
needed no change (section 6).

ACPICA is about 63k lines of C. It is compiled with the kernel's flags minus `-Wall -Wextra`
(plus `-w -fno-strict-aliasing`, as other ACPICA hosts do), so our own files stay
zero-warning. `make ACPI_DEBUG=1` builds it with `ACPI_DEBUG_OUTPUT` (ACPICA's internal
tracing; bigger kernel).

**Cost** (QEMU 8.2 TCG, q35, OVMF): ACPICA adds 220 KB of code (`.text`) and 16 KB of
data/bss, the glue 41 KB of code and 40 KB of bss; the whole kernel's `.text` is 770 KB.
`acpi_late_init` takes 63-150 ms on q35 (most of it is printing the log lines on the serial
port; with `acpi=debug` the phases are timed one by one), 230-270 ms on `-machine pc`, where
QEMU's `_PRT` is a method that builds its 128 entries in an AML loop (about 150 ms under
TCG). Boot-to-login time is within the run-to-run noise (3.3-3.8 s with ACPI, 3.5 s with
`acpi=off`).

## 3. The OS services layer, function by function (`osl.c`)

ACPICA is portable: whenever it needs the operating system it calls an `AcpiOs*` function.
kern36's concurrency model shapes all of them: **one CPU, kernel code is not preempted**; it
keeps the CPU until it sleeps. Interrupt handlers may run whenever interrupts are on.

| Function(s) | kern36 implementation and why |
|---|---|
| `AcpiOsInitialize`, `AcpiOsTerminate` | nothing to do |
| `AcpiOsGetRootPointer` | the RSDP address from `boot_info` (UEFI gives it to the bootloader; there is no BIOS area to scan) |
| `AcpiOsPredefinedOverride`, `AcpiOsTableOverride`, `AcpiOsPhysicalTableOverride` | no overrides: we run the firmware's own tables |
| `AcpiOsAllocate`, `AcpiOsFree` | `kmalloc`/`kfree` (interrupt-safe in kern36). ACPICA's object caches are its own (`ACPI_USE_LOCAL_CACHE`) |
| `AcpiOsMapMemory`, `AcpiOsUnmapMemory` | RAM-type ranges (memory map: usable, ACPI reclaim/NVS, EFI runtime...) below `vmm_hhdm_limit()` use the direct map. Everything else - MMIO, holes, "reserved", or anything above the direct map - gets a fresh strong-uncached mapping (`vmm_map_mmio`; RAM above the direct map: write-back `vmm_map_phys`). The vmm cannot give virtual addresses back, so these mappings go into a 256-entry cache and are reused when ACPICA maps the same pages again (it does, constantly); unmapping drops a reference, and when the cache is full an unreferenced entry is really unmapped (`vmm_unmap_page`). If all 256 are in use a mapping is made without the cache (logged once) |
| `AcpiOsReadPort`, `AcpiOsWritePort` | `inb/inw/inl`, `outb/outw/outl` |
| `AcpiOsReadMemory`, `AcpiOsWriteMemory` | map (cached), volatile 8/16/32/64-bit access |
| `AcpiOsReadPciConfiguration`, `AcpiOsWritePciConfiguration` | the drivers' `pci_read*/pci_write*` with a temporary `struct pci_device` holding only segment/bus/device/function (ECAM from the MCFG, else ports 0xCF8/0xCFC); 64-bit = two dwords |
| `AcpiOsCreateLock`, `AcpiOsAcquireLock`, `AcpiOsReleaseLock` | an ACPICA "spinlock" protects data shared with the SCI handler; on one CPU that is exactly `irq_save()`/`irq_restore()`, and the returned flags are the saved RFLAGS |
| `AcpiOsCreateSemaphore`, `AcpiOsWaitSemaphore`, `AcpiOsSignalSemaphore`, `AcpiOsDeleteSemaphore` | a counter and a `wait_queue`; a waiter sleeps with `wq_sleep_timeout` (standard kern36 pattern under `irq_save`). ACPICA builds its mutexes on these (binary semaphores), including AML `Mutex`/`Acquire` and the interpreter lock. **Before the scheduler runs** there is only the boot thread: a semaphore that is not available can never become available (interrupt handlers never signal semaphores), so a timed wait waits out its timeout and an endless wait is refused with `AE_TIME` and a log line naming the AML method - instead of hanging the boot. After the scheduler starts, an endless wait logs a warning every 10 s |
| `AcpiOsGetThreadId` | boot thread 1, any process/kernel thread its pid + 2 (must be non-zero and unique) |
| `AcpiOsExecute`, `AcpiOsWaitEventsComplete` | deferred work: GPE methods, `Notify()` handlers, EC queries. Interrupt handlers queue a work item (kmalloc + list under `irq_save`) for the **`acpid`** kernel thread - one queue for all three kinds (Linux has separate ones; ours cannot deadlock on the EC because our EC driver polls, see section 7). acpid can only exist once the scheduler runs and init is PID 1 (a thread created earlier would take PID 1), so the timer tick hook creates it the first time the tick interrupts the idle thread (whose only interruptible instruction is its `sti; hlt`, so no process-table update can be half done). Work queued during boot is run by the boot thread at the end of bring-up (`acpi_worker_drain`, at most 256 items) |
| `AcpiOsSleep`, `AcpiOsStall`, `AcpiOsGetTimer` | `sched_sleep_ms` in a process (others run meanwhile), `timer_sleep_ms` before the scheduler; `timer_udelay`; `timer_ns()/100` (ACPICA counts in 100 ns units) |
| `AcpiOsInstallInterruptHandler`, `AcpiOsRemoveInterruptHandler` | the SCI. FADT `SCI_INT` is an ISA IRQ number: the MADT interrupt source override gives its GSI, polarity and trigger; without one the SCI is level-triggered, active-low (ACPI 6.5 5.2.12.5). Installed through `gsi.c` like any other line (section 5) |
| `AcpiOsPrintf`, `AcpiOsVprintf`, `AcpiOsRedirectOutput` | ACPICA's own `vsnprintf` (it uses `%8.8X`, `%*s`, which `kprintf` does not support) into a buffer, then `kputs` |
| `AcpiOsSignal` | logs AML `Fatal()` and `Breakpoint` |
| `AcpiOsEnterSleep` | for S5 only: writes SLP_TYP\|SLP_EN itself, waits 2 s and returns `AE_CTRL_TERMINATE`. Reason: when the machine is still running after that write, ACPICA's own code stalls 10 s, writes again and then waits **forever, with interrupts off**, for WAK_STS - a firmware with a broken S5 would hang instead of reaching our fallback (section 6) |
| `ACPI_ACQUIRE/RELEASE_GLOBAL_LOCK` (macros in `ackern36.h`, code in `osl.c`) | the FACS global lock shared with firmware/SMM: the compare-and-exchange algorithm from ACPI 6.5 5.2.10.1 |

Verbosity: ACPICA's own errors, warnings and info lines always reach the log (`ACPI: ...`,
`ACPI Error: ...`); `acpi=debug` adds kern36-side detail (phase timings, every `_PRT`
route, every `Notify()`, mappings) and makes AML `Store(x, Debug)` print.

## 4. The initialisation sequence (`bringup.c`)

The kernel calls one function, `acpi_late_init(bi)`, from `kmain` right after `pci_init()`:

```
cpu, pmm, vmm, heap -> acpi_init (static tables) -> apic_init -> timer_init -> sti
-> pci_init -> acpi_late_init -> keyboard, block, ahci, nvme, usb, net ... -> userspace_start
```

Why there: ACPICA needs the heap, the IOAPIC (the SCI), a calibrated timer (stalls, AML
`Sleep`), interrupts on (waits), and PCI configuration access (PCI_Config operation regions,
`_REG`). And it must come before any driver that wants `irq_register_pci()`. It runs before
the scheduler, which section 3 explains how the OSL copes with.

| Step | What happens | `acpi=` |
|---|---|---|
| 1 `AcpiInitializeSubsystem` | globals, caches, the empty namespace root | `off` stops before this |
| 2 `AcpiInitializeTables` | RSDP -> XSDT -> table list (checksummed) | `noaml` stops after this |
| 3 `AcpiLoadTables` | the DSDT and every SSDT are parsed into the namespace | |
| 4 EC from the ECDT | the EC address-space handler, **without** `_REG` yet (`AcpiInstallAddressSpaceHandlerNo_Reg`), so AML in `_INI` can already reach the EC | |
| 5 `AcpiEnableSubsystem` | legacy -> ACPI mode (write `ACPI_ENABLE` to `SMI_CMD`, wait for `SCI_EN`), SCI handler, fixed events, GPE blocks, default SystemMemory/SystemIO/PCI_Config handlers | |
| 6 `AcpiInitializeObjects` | `_STA` and `_INI` of every device, `_REG` of the default regions | |
| 7 EC | ECDT EC: its `_REG(3, 1)` now; otherwise the `PNP0C09` device (handler install runs `_REG`); its GPE | |
| 8 `\_PIC(1)` | "the OS uses the IOAPIC": firmware switches its `_PRT` to APIC routing. **Must precede every `_PRT` evaluation** | |
| 9 services | buttons/lid, battery/AC/thermal, PCI root bridges and their `_PRT` | |
| 10 `AcpiUpdateAllGpes` | enable the GPEs that have `_Lxx`/`_Exx` methods | |
| 11 boot events | work queued so far (EC queries, notifications) runs on the boot thread | |

Steps 6-7 follow Linux (`drivers/acpi/bus.c`: `acpi_initialize_objects`, then
`acpi_ec_dsdt_probe`): on many laptops the EC's `_STA`, and what its `_REG` does, depend on
`\_SB._INI` having run (that is where firmware asks `_OSI` which Windows it runs on).

A failure in steps 3-5 logs the ACPICA status and the step and leaves the kernel in "tables"
mode: everything works as it did before ACPICA (static MADT/HPET/MCFG/FADT, the DSDT
byte-pattern power-off, no ACPI interrupt routing), only the AML services are missing (this
state is tested by `acpitest=amlfail`, which gives up right after ACPI mode was entered; a
real ACPICA failure in steps 3-5 could not be provoked with QEMU's tables). A failing `_INI`
(step 6) is logged and bring-up continues (tested: scenario `hang`). The bring-up is timed:
`acpi: ready in N ms`.

Command line (comma-separated values combine, e.g. `acpi=debug,noaml`):

| Option | Effect |
|---|---|
| `acpi=off` | no ACPICA at all; static tables only. The boot log is line for line the one of the kernel before the import, plus `acpi: acpi=off: ...` (checked by diffing the two logs) |
| `acpi=noaml` | ACPICA's table manager only (it logs the table list), no namespace, no AML executed. Drivers, reset and power-off behave exactly as with `acpi=off` (old ICH9 INTx check in e1000, old 0xCF9/8042 reset, DSDT byte-pattern power-off) |
| `acpi=debug` | verbose (phase timings, routes, notifications, mappings, AML Debug object) |
| `acpitest=...` | the tests of section 10 (`irq`, `storm`: need `net=off`; `ec`, `ecpower`, `s5fail`, `amlfail`) |

## 5. How an interrupt gets from `_PRT` to a handler

A PCI function raises INTA#-INTD# (config register 0x3D: 1-4). Where that wire ends up is
board-specific, so the firmware describes it in a `_PRT` (PCI Routing Table, ACPI 6.5
6.2.13) under each PCI root bridge (`PNP0A03`/`PNP0A08`), often also under PCI-to-PCI
bridges and PCIe root ports. Each entry is `{ Address = device<<16 | 0xFFFF, Pin, Source,
SourceIndex }`:

- `Source = 0`: the pin is hard-wired to GSI `SourceIndex` (level-triggered, active-low as
  PCI requires) - what most Intel laptops use in APIC mode;
- `Source = \_SB.LNKA` (a "link device", `PNP0C0F`): an interrupt router input. Its current
  setting (`_CRS`) gives the GSI **and** trigger/polarity. A link that is not yet set up gets
  one of its possible settings (`_PRS`) through `_SRS`; kern36 picks the least shared one.

For a device behind bridges, kern36 walks up: if the bridge has its own `_PRT` (its namespace
node is found by matching `_ADR = device<<16 | function` among the children of the parent's
node), that is used; otherwise the standard swizzle applies (PCI-to-PCI Bridge spec 9.1):
pin' = (pin + device) mod 4 at the bridge's own slot, repeated until the root bus.

Then `gsi.c` programs the IOAPIC redirection entry for that GSI (vector from
`irq_alloc_vector`, fixed delivery to the BSP, the trigger mode and polarity from ACPI) and
installs `gsi_dispatch` on the vector. PCI INTx lines are shared: `gsi_dispatch` calls every
handler registered on the line; the core sends one LAPIC EOI after it returns, which
(broadcast to the IOAPIC) clears the entry's Remote-IRR so the line can fire again.

```c
#include <kernel/acpi_irq.h>
static void my_irq(struct interrupt_frame *f, void *ctx) {
    struct mydev *d = ctx;
    uint32_t cause = read_and_clear_interrupt_status(d);   /* MUST deassert the line */
    if (!cause) return;                                    /* shared line: not ours */
    ...
}
int vec = irq_register_pci(pcidev, my_irq, d);   /* < 0: fall back (see acpi_irq.h) */
...
irq_unregister_pci(pcidev, my_irq, d);           /* e.g. when a self-test failed */
```

Every registration logs a line such as
`acpi: route 00:03.0 INTA -> GSI 23 (level, active-high) via \_SB_.GSIH`; `lsacpi -r` shows
what `_PRT` says for every PCI function, `lsacpi -i` the lines in use with interrupt counts.

**The e1000 driver** (`setup_intx()` in `kernel/drivers/net/e1000.c`) first asks
`irq_register_pci()` and checks the line with a self-raised interrupt (ICS); only when ACPI
cannot route (`acpi=off`, `acpi=noaml`, no `_PRT` entry) or nothing arrives does it use its
old ICH9 PIRQ-register check with `irq_register_isa()`. Boot log:
`e1000: eth0: INTx pin A, ACPI _PRT routing -> vector 0x41 (level, shared)` versus
`e1000: eth0: INTx pin A, ICH9 PIRQ routing -> IRQ 11 (level)`.

**QEMU's wiring** (from QEMU's `hw/i386/acpi-build.c`; the tests check the routes against
it and prove them with real interrupts): q35, device slot s < 0x18, pin p (0 = INTA) ->
link `GSIE`+((s + p) mod 4) = GSI 20 + ((s + p) mod 4); slots 0x18-0x1f -> GSI 16 + p.
`-machine pc`: slot s, pin p -> `LNKA`+((s + p - 1) mod 4), links set by the firmware to
IRQ 10/11 (level, active-high).

**Storm protection.** A level-triggered line whose device nobody acknowledges (a driver bug,
a device without a driver sharing the line, wrong polarity) interrupts again right after the
EOI, forever: the machine stops making progress. `gsi_dispatch` counts: more than 5000
interrupts within 100 ms on a level line, or 100,000 in a row that no handler claimed, and
the line is masked at the IOAPIC with a log line naming the devices on it:
`acpi: interrupt storm on GSI 23 (more than 5000 interrupts in 100 ms): line MASKED; devices
on it: 00:03.0 (drivers must fall back to polling)`. When the last handler of a masked line
is unregistered, the verdict is forgotten, so the next registration gets a working line.

## 6. How the power button reaches init (`power.c`)

```
button -> PM1 status PWRBTN_STS -> SCI (GSI 9) -> gsi_dispatch -> ACPICA AcpiEvSciXruptHandler
       -> fixed-event handler fixed_power() [interrupt context]
       -> signal_send(1, SIGUSR2)                    (init.c: SIGUSR2 = power off, busybox style)
init: shutdown entries, SIGTERM/SIGKILL to all, sync, umount -> reboot(RB_POWER_OFF)
       -> sys_reboot: vfs_umount("/") -> machine_power_off() -> acpi_power_off()
       -> AcpiEnterSleepStatePrep(5) (_PTS) ; cli ; AcpiEnterSleepState(5)
       -> PM1a/b_CNT <- SLP_TYP(\_S5) | SLP_EN  -> power is cut
```

Machines with a control-method power button (a `PNP0C0C` device; FADT `PWR_BUTTON` flag)
get `Notify(PWRB, 0x80)` instead - on laptops usually from an EC query method (`_Qxx`); the
notify handler, on acpid, does the same `signal_send`. Both kinds are handled whatever the
FADT flag says. Presses within 1 s are debounced. `init` needed no change: it already
understood SIGUSR2. Sleep button (fixed or `PNP0C0E`) and lid (`PNP0C0D`, `_LID` read on
`Notify 0x80`) are logged only - kern36 has no suspend.

`machine_restart()` first tries `acpi_reset()` (the FADT reset register via `AcpiReset`, no
AML needed), then its old 0xCF9 / 8042 / triple-fault chain. `machine_power_off()` first
tries `acpi_power_off()`, then the old DSDT `_S5_` byte-pattern search. Both ACPI functions
return at once unless the interpreter is fully up (`acpi=off`, `acpi=noaml`, failed AML), so
those modes use exactly the old paths. If S5 through ACPICA does not cut the power within
2 s (`AcpiOsEnterSleep`, section 3), `acpi: S5 through ACPICA did not power off; falling
back` is logged and the old path runs (tested with `acpitest=s5fail`).

## 7. The embedded controller (`ec.c`, `ec_proto.c`)

On laptops a small microcontroller, the EC, owns the battery gauge, AC detection, the lid,
fans and hotkeys. AML reaches it through `EmbeddedControl` operation regions (address
space 3, 256 bytes); ACPICA calls our handler for each byte. Protocol (ACPI 6.5 ch. 12) over
two I/O ports, DATA and SC (status/command):

| Status bit | Meaning |
|---|---|
| 0 OBF | output buffer full: a byte from the EC is waiting in DATA |
| 1 IBF | input buffer full: the EC has not consumed our last byte yet |
| 5 SCI_EVT | the EC has an event: send QR_EC |

```
read  : wait IBF=0; SC <- 0x80 (RD_EC); wait IBF=0; DATA <- address; wait OBF=1; value <- DATA
write : wait IBF=0; SC <- 0x81 (WR_EC); wait IBF=0; DATA <- address; wait IBF=0; DATA <- value; wait IBF=0
query : wait IBF=0; SC <- 0x84 (QR_EC); wait OBF=1; n <- DATA     (n = 0: no event)
```

Every wait is bounded (500 ms); a byte left in DATA by an aborted transaction is drained
first; after 4 failed transactions in a row the EC is declared dead and later accesses fail
at once (AML gets `AE_TIME`) instead of stalling 500 ms each. The waits busy-poll: a
transaction never sleeps, and on one non-preemptive CPU nothing else can start an EC
transaction in between, so no lock is needed (the FACS global lock is taken when the EC's
`_GLK` says so). Because the driver polls instead of waiting for the EC's GPE, an EC access
from a work item on acpid can never wait for another work item.

Where it is: the ECDT table (early EC, section 4) or the `PNP0C09` device's `_CRS` (first
I/O port = DATA, second = SC). `_REG(3, 1)` tells the AML "the EC can be used now" (firmware
usually guards every EC access with a flag set there); it runs after `_INI`. An EC whose
status port reads 0xFF (nothing there) gets no handler, so `_REG` never runs and well-written
AML leaves it alone. Events: the EC's GPE (`_GPE` or ECDT; the package form of `_GPE`, a GPE
block device, is not supported and logged) -> our GPE handler (interrupt context) sees
SCI_EVT and queues a query; acpid sends QR_EC (up to 8 in a row) and evaluates `_Qnn` (e.g.
`_Q20` "AC plugged in", which typically does `Notify(ADP1, 0x80)`).

**Testing without an EC.** QEMU has none. The protocol is tested on the host against a
simulated EC with fault modes (`run_ec_test.sh`, 168 checks). The same model,
`kernel/acpi/ec_sim.c`, can stand in for the ports inside the kernel (`acpitest=ec`), so that
the ACPICA side runs for real in QEMU: the handler install and `_REG`, AML reading and
writing EC registers through the handler, the global lock (`Field (..., Lock, ...)`), a
query pending at boot, a query raised from the timer interrupt at run time (calling the GPE
handler as the GPE would: QEMU cannot set a GPE status bit), `_Qxx` methods that
`Notify()` the battery, lid, AC adapter and a control-method power button.

## 8. Battery, AC, thermal, and the user programs

`battery.c` finds `PNP0C0A` batteries (`_STA` bit 4, `_BIX` or `_BIF`, `_BST`), `ACPI0003` AC
adapters (`_PSR`) and thermal zones (`_TMP` in 0.1 K, `_CRT`, `_PSV`; read-only - kern36
does no cooling, the firmware/EC stays in charge). Notifications: battery 0x80 status /
0x81 information changed, AC 0x80, thermal 0x80 temperature / 0x81 trip points - each
re-reads the device. AC changes, battery information changes and trip-point changes are
logged; battery status and temperature notifications (some firmware sends them every few
seconds) only with `acpi=debug`; `acpi -s` counts them all. Values are read into a private
copy and stored in one go, because evaluating AML can sleep and another process may read
the same battery meanwhile.

User space reads text through `k36_kinfo` (`<kernel/kinfo.h>`, the methods are evaluated in
the caller's context, so values are current): `K36_KINFO_ACPI_POWER` (7), `_THERMAL` (8),
`_DEVICES` (9), `_PCIIRQ` (10), `_IRQS` (11), `_STATUS` (12); all but `_STATUS` give
`ENODATA` when the interpreter is not running. Both programs are installed in `/bin` (package
`coreutils`, which claims `/bin/*` in `tools/pkg/manifest`).

```
$ acpi -V                                    (QEMU with kernel/tests/acpi/k36test.aml)
Battery 0: Charging, 84%, 00:32:00 until charged
Battery 0: design capacity 5200 mWh, last full capacity 5000 mWh = 96%
Battery 0: rechargeable, voltage 12000 mV, cycles 7, K36_Battery LION kern36
Adapter 0: on-line
Thermal 0: ok, 37.0 degrees C (critical 100.0)
Thermal 0: trip point 0 switches to mode critical at temperature 100.0 degrees C
Thermal 0: trip point 1 switches to mode passive at temperature 85.0 degrees C
$ lsacpi            # devices with a _HID and their _STA;  -a all objects, -r routes, -i lines
$ acpi -s           # mode, ACPICA version, SCI/GPE/power-button counters, acpid pid, EC state
```

## 9. Debugging AML problems on a real laptop

1. **Boot hangs or crashes during ACPI**: boot with `acpi=off`. If that boots, try
   `acpi=noaml` (tables only) to split "table parsing" from "AML". Then `acpi=debug`: every
   bring-up phase is logged before it runs, so the last `acpi: phase: ...` line on the
   screen names the step that hung. While AML runs during bring-up, a watchdog prints
   `acpi: WATCHDOG: '<phase>' running for N s, AML method \_SB_.PCI0.LPCB.EC0_._REG` every
   5 s (checked whenever the AML does I/O, stalls or sleeps; pure AML `While` loops end after
   ACPICA's own 30 s limit with `AE_AML_LOOP_TIMEOUT`, and the boot continues - tested).
   The kernel command line lives in `\kern36.cfg` on the EFI System Partition.
2. **What to photograph** (there is no serial port on the Nitro 5): the screen from the
   `acpi: ACPICA ...` line to the end - especially every `ACPI Error`/`ACPI Exception`/
   `ACPI BIOS Error`/`ACPI Warning` line (they name the failing method and the status, e.g.
   `AE_AML_OPERAND_TYPE`), any `WATCHDOG` line, `acpi: EC ...` lines, `acpi: route ...` and
   `acpi: prt ... no route` lines, `acpi: interrupt storm` lines, and the
   `acpi: ready in N ms` line. With a shell: `dmesg`, `acpi -s`, `acpi -V`, `lsacpi -a`,
   `lsacpi -r`, `lsacpi -i`.
3. **Read the firmware's AML** on another OS: `sudo acpidump > nitro.dat; acpixtract -a
   nitro.dat; iasl -d dsdt.dat ssdt*.dat` (acpica-tools) gives the ASL source of every
   method named in an error.
4. **Reproduce in QEMU**: a table can be added with `-acpitable file=x.aml` (see
   `kernel/tests/acpi/k36test.asl` and `k36hang.asl`); `ACPI_DEBUG=1` builds ACPICA with its
   full tracing.
5. **EC trouble**: `acpi -s` shows `ec dead` and timeout counts; `acpi: EC read of byte 0x..
   failed: <which wait>` names the protocol step.
6. **Interrupt trouble** (network or USB dead with ACPI, fine with `acpi=off`): compare
   `lsacpi -r` (what `_PRT` says) with `lsacpi -i` (counts per line). A line whose count
   stays 0 is wrongly routed; a masked line had a storm (wrong polarity is the usual cause).

## 10. Tests (`kernel/tests/acpi/`)

One command runs everything: `kernel/tests/acpi/run_all.sh /tmp/<you>-acpi` (builds the
images, runs the host EC test, then every QEMU scenario two at a time; PASS/FAIL per
scenario and per check). `run_acpi_tests.py O_DIR [SCENARIO...]` runs selected scenarios.

| Scenario | What it boots and proves |
|---|---|
| `q35` | 512M, test SSDT, e1000s on the root bus (slots 3, 9), behind a pci-bridge, behind a pcie-root-port, an xHCI; `acpitest=irq`: every NIC's INTA routed by `irq_register_pci` and 5/5 self-raised interrupts delivered; routes equal QEMU's wiring (GSI 23, 21, swizzled 20, 22); battery/AC/lid/thermal found; `acpi -V`, `lsacpi`, `-r`, `-i`, `acpi -s`; reading the battery makes the SSDT `Notify()` the AC adapter and battery, handled on acpid; four concurrent `acpi` readers; then QEMU `system_powerdown` -> fixed power button -> init -> S5, QEMU exits, `fsck.k36fs` clean |
| `pc` | the same on `-machine pc` (i440fx/PIIX4): links `LNKA`-`LNKD`, IRQ 10/11 shared |
| `mem256`, `mem4g` | q35 with 256M / 4G: ACPICA up, `poweroff` -> S5, fsck clean |
| `reboot` | `reboot` -> FADT reset register (port 0xCF9 <- 0x0F), fsck clean |
| `storm` | `acpitest=storm`: a level interrupt nobody acknowledges is masked after 5001 interrupts with a log line; the machine stays usable (login) |
| `debug` | `acpi=debug`: every root-bus `_PRT` route (slots 3, 4, 5, 6, 9, 0x1f) matches QEMU's q35 wiring |
| `pcdebug` | `acpi=debug` on pc, plus PCI hot-plug (`device_add`): SCI -> GPE 1 -> `_E01` method on acpid -> `Notify(\_SB_.PCI0.S80_, 1)` seen; SCI and GPE counters > 0 |
| `e1000` | the network driver with ACPI: both cards (root bus and behind a pci-bridge, GSI 23 and 20) use `irq_register_pci`, lines on in `lsacpi -i` |
| `ec` | `acpitest=ec`: EC found from `_CRS`/`_GPE`, `_REG` ran (thermal 45.0 C read from EC byte 0x30), `_Q20` pending at boot handled (AC off-line), `_Q21` raised from the timer interrupt at run time -> battery info change and lid notify on acpid, `_PSV` reads back the byte `_Q20` wrote (85.0 C), no EC timeouts |
| `ecpower` | `acpitest=ecpower`: EC query `_Q22` -> `Notify(PWRB, 0x80)` -> control-method power button -> init -> S5, fsck clean |
| `s5fail` | `acpitest=s5fail`: ACPICA's S5 write skipped; after the 2 s bound the old DSDT-pattern path powers off; fsck clean |
| `hang` | a second SSDT whose `_INI` never returns: `WATCHDOG` lines every 5 s name `\_SB_.HANG._INI`, ACPICA ends it after 30 s (`AE_AML_LOOP_TIMEOUT`), boot completes, battery etc. still work, login |
| `off` | `acpi=off`: no `ACPI:` lines, e1000 uses the old ICH9 path, `acpi` reports ENODATA, `system_powerdown` ignored (as before the import), `poweroff` via the DSDT pattern, fsck clean |
| `amlfail` | `acpitest=amlfail`: bring-up falls back to tables mode just after ACPI mode was entered: e1000 ICH9 path, `acpi -s` says `mode tables`, `lsacpi` ENODATA, power-off via the DSDT pattern, fsck clean |
| `noaml`, `noamlreboot` | `acpi=noaml`: e1000 ICH9 path, `lsacpi` ENODATA, power-off via the DSDT pattern; `reboot` via the old 0xCF9 path (no FADT reset register line) |

Files: `k36test.asl` (the test SSDT: battery, AC adapter, lid, control-method power button,
thermal zone, an EC at 0x62/0x66 with query methods; every 4th `_BST` toggles the AC state
and `Notify()`s), `k36hang.asl`, `ec_test.c` + `run_ec_test.sh` (host EC protocol test:
speeds, queries, stale bytes, stuck IBF, no answer, absent EC, the dead-EC cut-off). Both
ASL files are compiled with the host `iasl` (acpica-tools) by the runner. No AML errors or
warnings appear in any scenario's log except the deliberate one of `hang`.

## 11. Licence notes

ACPICA is "BSD-3-Clause OR GPL-2.0-only"; kern36 uses it under **BSD-3-Clause**
(`third_party/acpica/LICENSE.BSD-3-Clause`; the GPL text is kept as shipped upstream). Every
upstream file keeps its Intel copyright header. Distributing kern36 (source or a disk image)
must include that licence text and copyright notice, and Intel's name must not be used to
promote kern36. kern36's own ACPI code is original.

## 12. Limitations, and what is untested on real firmware

Not implemented:

- No suspend/resume (S1-S4), no wake events, no `_PRW`/wake GPEs; the sleep button and lid
  are only logged. Only S5 (power off) and reset.
- No CPU power states (`_CST`, C-states), no performance states (`_PSS`, P-states), no
  throttling; the idle loop is `hlt`.
- No hot-plug handling (hot-plug notifications are only logged), no docks, no `_EJx`.
- One CPU: everything assumes the BSP; IOAPIC entries target it (8-bit APIC IDs only).
- Thermal zones are read-only (no active/passive cooling policy).
- No `_OSC` negotiation (PCIe native hot-plug, AER and PME stay with the firmware); no `_DSM`
  calls; no ACPI-described I2C/GPIO devices (the Nitro 5's touchpad is I2C-HID behind
  `_CRS` GpioInt/I2cSerialBus resources: not supported). No `_PS0`/`_PS3` device power
  management: a device the firmware leaves powered down stays down.
- `_OSI`: ACPICA's defaults (it answers "Windows 20xx" queries like Windows does).
- The EC `_GPE` package form (EC on a GPE block device) is not supported.
- AML that runs at run time (notify handlers, GPE methods, EC queries on acpid; battery reads
  in a process) has no watchdog: a stuck method blocks acpid, or the reading process, until
  ACPICA's 30 s loop limit or an AML timeout ends it.
- The IOAPIC is programmed both by `apic.c` (ISA IRQs) and `gsi.c` (ACPI lines): `gsi.c`
  refuses a GSI that `apic.c` already uses, but the two keep separate tables, and `apic.c`'s
  register accesses are not protected against an interrupt between IOREGSEL and IOWIN (the
  only interrupt-time IOAPIC write is the storm masking in `gsi.c`). One IOAPIC owner in the
  kernel core would be cleaner.
- The direct map is write-back; a SystemMemory region in "reserved" memory below the direct
  map's limit gets a second, uncached mapping (two memory types for one page). Harmless in
  QEMU; on real hardware it is what the kernel core already does for every MMIO range.

**Untested on real firmware** (the target is an Acer Nitro 5, Intel CPU + Nvidia GPU;
nothing could be run on it from here). Everything below was exercised only in QEMU 8.2 with
OVMF, whose AML is small and well-behaved:

- The whole bring-up against the Nitro 5's DSDT and its many SSDTs (Intel reference code:
  `_OSI` checks, `\_SB._INI`, mutex-heavy EC access, SystemMemory regions in PCH/MCH
  register space, `_PIC`-dependent `_PRT`s under PCIe root ports).
- A real EC: only the host simulation and the in-kernel model were driven. Not proven: the
  ECDT path (QEMU has no ECDT), real EC timing, a real EC GPE delivering `_Qxx` events, burst
  mode (not used), the FACS global lock against SMM firmware actually holding it.
- Real batteries, AC adapters and thermal zones (only the AML ones of `k36test.asl`); the
  battery's `Notify()` behaviour on AC plug/unplug.
- The control-method power button as the firmware sends it (only `Notify()` from our SSDT
  via the simulated EC), the sleep button, a real lid `Notify`.
- Hard-wired `_PRT` entries with active-low GSIs 16-119 (QEMU uses link devices); bridge and
  root-port `_PRT`s (QEMU's bridges have none, so only the swizzle path ran); `_SRS` on link
  devices (OVMF has already set every link); multiple PCI segments or root bridges.
- S5 and reset on Intel PCH hardware (QEMU's PM1 and 0xCF9 emulation only); `_PTS` that
  talks to the EC; a hardware-reduced platform (the Nitro 5 is not one).
- GPE blocks larger than QEMU's, GPE storms from firmware-enabled GPEs, x2APIC destinations.

The first boot on the Nitro 5 should be done with `acpi=debug` and the screen photographed
(section 9); if it hangs, `acpi=noaml`, then `acpi=off`.
