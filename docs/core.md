# Kernel core: design notes

Files: `kernel/arch/x86_64/{entry.S,isr.S,cpu.c,interrupt.c,exceptions.c,apic.c,timer.c}`,
`kernel/mm/{pmm.c,vmm.c,heap.c}`, `kernel/acpi/acpi.c`, internal header
`kernel/include/kernel/core.h` (vector map, selectors, LAPIC register access,
`CORE_SELFTEST`). Public interfaces: `irq.h`, `mm.h`, `acpi.h`, `timer.h`.

## Virtual address space

| Range | Contents |
|---|---|
| `0x0000000000000000` - user half | **unmapped** (identity map dropped in `vmm_init`; NULL faults) |
| `0xffff800000000000` + phys | HHDM: all of `[0, vmm_hhdm_limit())`, RW, NX, global, 1 GiB pages if the CPU has them, else 2 MiB |
| `0xffffc00000000000` (1 TiB) | `vmm_map_mmio` / `vmm_map_phys` bump region; 4 KiB unmapped gap between ranges; 2 MiB pages for the aligned middle of big ranges |
| `0xffffd00000000000` (1 TiB) | kernel heap arena (grows upward) |
| `0xffffffff80000000` | kernel image, 4 KiB pages: `.text` R-X, `.rodata` R-- NX, `.data/.bss` RW- NX, global |

`vmm_hhdm_limit()` = max(4 GiB, end of the highest memory-map entry, framebuffer end),
rounded up to the HHDM page size: the same coverage the bootloader promises, so every
pointer in `boot_info` and the framebuffer HHDM address stay valid. In QEMU q35 the map
contains a reserved range at `0xfd00000000-0xffffffffff`, so the HHDM spans 1 TiB; with
2 MiB pages (QEMU's `qemu64` has no 1 GiB pages) that costs 4 MiB of page tables.

Guard pages (left unmapped): one below the 64 KiB boot stack (`entry.S`) and one below each
16 KiB IST stack. A kernel stack overflow therefore gives #PF -> #DF on IST1 with CR2 in the
guard page (verified).

## CPU tables (`cpu.c`, `isr.S`)
GDT: null, kernel code 0x08, kernel data 0x10, user data 0x18, user code 0x20, TSS 0x28
(order chosen for a later SYSCALL/SYSRET). CS is reloaded with `lretq`. TSS: RSP0 = boot
stack at first (the scheduler rewrites it on every context switch), IST1 #DF, IST2 NMI, IST3 #MC. IDT: 256 interrupt gates to 16-byte stubs (stride checked
at assembly time with `.org`); stubs push a dummy error code where the CPU does not, then the
vector, and `isr_common` builds `struct interrupt_frame` and calls `interrupt_dispatch`.

## Interrupts (`interrupt.c`, `exceptions.c`)
Vector map: 0x00-0x1F exceptions, 0x20-0x2F legacy 8259 (remapped + masked; only spurious
IRQ7/15 handled), 0x30-0x3F ISA IRQ n via IOAPIC (vector 0x30+n), 0x40-0xEF
`irq_alloc_vector`, 0xF0 LAPIC timer, 0xFE LAPIC error, 0xFF LAPIC spurious (no EOI).
A `(handler, ctx)` table per vector; the LAPIC EOI is sent after the handler returns.
Exceptions without a registered handler dump all registers, CR0/2/3/4, a decoded error code
(#PF bits, selector errors) and a frame-pointer backtrace (each frame is checked to be mapped
before it is read), then `panic`. NMI, #DB and #BP are logged and execution continues.
Backtrace addresses: `addr2line -f -e kernel.elf <addr>`.

## pmm (`pmm.c`)
Bitmap, 1 bit per 4 KiB page up to the end of the highest USABLE region. Only
`BOOT_MEM_USABLE` pages are ever free; page 0 is never handed out; BOOTLOADER memory (boot_info,
bootloader page tables) is not reclaimed. The bitmap is placed in the first usable region above
1 MiB big enough (fallback: below 1 MiB). Single-page allocation scans words from a hint;
`pmm_alloc_pages(n)` is first fit. Frees are checked (alignment, range, double free, and that
the range was USABLE in the boot map). `pmm_total_bytes` = usable + bootloader + kernel.
Interrupt-safe via `irq_save` (single CPU, no spinlock yet).

## vmm (`vmm.c`)
In the student tree `vmm.c` ships only as `prebuilt/kernel/mm/vmm.o` (it contains a complete
page-table walk, which is Project 5).

**Rebuilds** the page tables instead of adopting the bootloader's (unknown page sizes/permissions,
possibly global identity mappings). The kernel's physical pages are found by walking the
bootloader's live tables (no contiguity assumption). After `mov cr3`, CR4.PGE is toggled to
flush global TLB entries, then left on. EFER.NXE is set if the CPU supports NX; if not,
`VMM_NX` is silently dropped (it would be a reserved bit). `vmm_map_page` overwrites an existing
4 KiB mapping and always `invlpg`s; it fails (-1) if a large page covers the address.
`vmm_unmap_page` ignores (and logs) addresses inside large pages. `vmm_virt_to_phys` walks the
live CR3 and handles 2 MiB / 1 GiB pages. `vmm_map_mmio` = `vmm_map_phys(..., W|PCD|PWT|NX|G)`
(PAT index 3 = strong UC with the power-on PAT), works for any physical address, e.g. 64-bit
BARs above the HHDM. Intermediate entries are P|W only (no U), so `VMM_USER` leaves are not yet
user-accessible. Page tables are never freed.

## heap (`heap.c`)
Boundary-tag allocator (16-byte header and footer carrying size|free + magic) with an explicit
doubly linked free list, first fit, block splitting, O(1) coalescing with both neighbours.
Grows by >= 64 KiB at a time by mapping pmm pages at the arena end. Payloads are 16-byte aligned.
`kfree` panics on non-heap pointers, corrupted header/footer (overflow) and double frees.
Memory is not returned to the pmm.

## ACPI (`acpi.c`)
RSDP checksum (20 bytes) and, for revision >= 2, the extended checksum; XSDT preferred, RSDT
fallback if the XSDT is missing/bad. Every table is length-sanity-checked and checksummed; bad
ones are listed as `SIG(BAD)` and not returned. The DSDT is added from the FADT (X_DSDT
preferred). `acpi_map()` returns an HHDM pointer if the range is below `vmm_hhdm_limit()`,
else creates a read-only WB mapping in the MMIO region.

## APIC (`apic.c`)
8259s are remapped to 0x20/0x28 and fully masked, only if the MADT says PCAT_COMPAT. MADT
parsing: LAPIC address (+ type 5 64-bit override; the IA32_APIC_BASE MSR wins if they differ),
processor entries (types 0/9), IOAPICs, interrupt source overrides (polarity/trigger per
ACPI MPS INTI flags, ISA default edge/active-high), IOAPIC NMI sources (type 3), LAPIC NMI
(types 4/0xA, matched to our ACPI UID or 0xFF/all, programmed into LINT0/1 as NMI). LAPIC mode:
stay in x2APIC if firmware enabled it; otherwise switch to x2APIC if CPUID says it is supported
and the DMAR table does not set X2APIC_OPT_OUT; otherwise xAPIC through an uncached MMIO
mapping. All LVTs (incl. perf/thermal/CMCI when present) are masked; error LVT -> 0xFE;
SVR enable + spurious 0xFF; TPR 0. All IOAPIC pins start masked. `irq_register_isa` applies
the override, programs fixed/physical delivery to the BSP and unmasks.

## Timer (`timer.c`)
Reference clock: HPET (ACPI table, validated period, enabled if off, checked to be counting)
-> PIT channel 2 gate/OUT2 polling (rejected if OUT2 is high immediately, finishes impossibly
fast, or times out) -> CPUID 0x15 crystal. 3 x 50 ms windows, median. LAPIC timer runs at
divide-by-1, periodic at `TIMER_HZ`. `timer_ns`: invariant TSC (mult/shift, no 128-bit
division) if CPUID 0x80000007 EDX[8], else ticks + LAPIC current count (pending-IRR check,
clamped monotonic). `timer_udelay` busy-waits on the TSC (port 0x80 loop before
`timer_init`). `timer_sleep_ms` hlt-waits on `timer_ns` when IF=1, else falls back to
`timer_udelay`. TSC-deadline is detected and logged but not used.

## Verification (QEMU 8.2 TCG + OVMF, q35)
- Default 512M, `QEMU_MEM=256M`, `QEMU_MEM=6G`: all self-tests pass, PS/2 keys typed via
  the monitor's `sendkey` arrive through IOAPIC vector 0x31.
- `-machine hpet=off`: PIT calibration path works.
- `timer_sleep_ms(1000)` measured at ~1.006 s wall time, 5000 ms at ~5.04 s (TCG overhead).
- Forced invariant-TSC `timer_ns` path (temporary hack) gives the same results.
- Deliberate #PF (write to .rodata), #DE and stack overflow (#DF via guard page) produce
  the expected dumps and backtraces (resolved with addr2line).
- `vmm_map_mmio` of a 3.9 MiB range used one 2 MiB page plus 4 KiB pages (`info tlb`).

## Unverified / real-hardware notes
- **x2APIC mode is untested**: QEMU 8.2 TCG filters the CPUID x2apic bit ("TCG doesn't
  support requested feature"), so every QEMU run used xAPIC. The Nitro 5 firmware may enable
  x2APIC itself; that path (`EXTD` already set) is code-reviewed only. If the BSP APIC ID is
  > 255 the IOAPIC cannot target it without interrupt remapping (logged; not handled).
- Invariant TSC is not offered by TCG; that `timer_ns` path was only tested by forcing it.
- CPUID 0x15 fallback and the "PIT absent" detection are untested (QEMU always has a PIT).
- No IMCR (port 0x22/0x23) handling: modern platforms do not use PIC mode.
- HHDM maps MMIO holes as WB in the page tables; MTRRs (UC for MMIO on PC firmware) make the
  effective type UC, and drivers should use `vmm_map_mmio` anyway. The framebuffer is not
  mapped write-combining yet (PAT not reprogrammed).
- Single CPU only; locking is `irq_save`/`irq_restore`.
- Real hardware may deliver NMIs (e.g. watchdog, IOCHK); they are logged and ignored.
