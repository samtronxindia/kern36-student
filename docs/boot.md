# kern36 UEFI loader (boot/)

A from-scratch UEFI application (`BOOTX64.EFI`, PE32+) that loads `\kernel.elf` from the
volume it was started from and enters it in the state described in `include/bootinfo.h`.
There is no gnu-efi/EDK2 code: `boot/efi.h` holds hand-written UEFI 2.10 definitions for
just what the loader uses.

| File | Contents |
|---|---|
| `boot/efi.h` | UEFI types, protocols, GUIDs (MS x64 ABI via `EFIAPI`) |
| `boot/main.c` | boot flow, file reading, GOP, config tables, ExitBootServices |
| `boot/elf.c` | ELF64 validation and loading |
| `boot/paging.c` | CPUID feature detection, page-table construction |
| `boot/mmap.c` | EFI memory map -> `boot_mmap_entry[]` |
| `boot/console.c` | ConOut printf, fatal-error screen, post-EBS COM1 output |
| `boot/trampoline.S` | CR3 + stack switch and jump to `e_entry` |
| `tools/mkusb.sh` | GPT + FAT32 ESP image for a USB stick |

Build: clang `--target=x86_64-unknown-windows -ffreestanding -fshort-wchar -mno-red-zone
-mno-stack-arg-probe -mgeneral-regs-only`, linked with `lld-link /subsystem:efi_application
/entry:efi_main /nodefaultlib`. `make -C boot O=<abs dir>` -> `<O>/BOOTX64.EFI`, objects
in `<O>/boot/`. Zero warnings with `-Wall -Wextra`.

## Boot flow

1. `SetWatchdogTimer(0)` (otherwise the firmware resets after 5 minutes, e.g. on the
   error screen), clear ConOut, print firmware vendor/revision and CPU features.
   Refuse to continue if the firmware enabled 5-level paging (CR4.LA57).
2. Loaded Image -> `DeviceHandle` -> Simple File System -> open `\kernel.elf`.
   The file is read in 1 MiB chunks (some firmware FAT drivers misbehave on big reads).
3. ELF checks: magic, ELFCLASS64, little-endian, version, `ET_EXEC`, `EM_X86_64`,
   `e_phentsize`, phdr table inside the file, no PT_INTERP/PT_DYNAMIC, every PT_LOAD
   `filesz <= memsz`, data inside the file, `vaddr >= KERNEL_VIRT_BASE`, no wrap,
   `p_align` a power of two and congruent, no overlapping segments, span <= 1 GiB, and
   the entry point inside an executable segment. Each failure has its own message.
4. The whole PT_LOAD span goes into ONE physically contiguous zeroed allocation
   (`kernel_phys_base`), so virt->phys is a constant offset and .bss is zero.
5. `\kern36.cfg` (optional): first line (CR/LF terminated, UTF-8 BOM stripped, max 1023
   chars) becomes `boot_info.cmdline`; otherwise `""`.
6. GOP: taken from `ConsoleOutHandle` first (on hybrid-graphics machines that is the GOP
   actually driving the screen), else `LocateProtocol`. The current mode is kept if it is
   32bpp direct colour (RGBX, BGRX or a contiguous bitmask format whose highest bit is >24);
   otherwise the largest 32bpp mode <= 1920x1080 is set (or the smallest 32bpp mode if
   none fits). `pitch = PixelsPerScanLine * 4`, `size_bytes = pitch * height`, shifts and
   sizes come from the pixel format or the masks. No usable mode -> `fb.phys_addr = 0`.
7. Configuration table: ACPI 2.0 RSDP (signature + both checksums verified) preferred over
   1.0; SMBIOS3 (`_SM3_`) preferred over SMBIOS (`_SM_`).
8. A preliminary memory map gives `top = max(4 GiB, highest map address, fb end)`. From it
   the loader sizes and allocates (all `EfiLoaderData`, tracked in a table):
   page-table pool, 64 KiB kernel stack, and one block for `boot_info` + cmdline + the
   output memory-map array (capacity `2 * (EFI map slots + allocations) + 16`).
9. Page tables (fresh PML4):
   * identity `[0, top)` and HHDM `HHDM_OFFSET + [0, top)`, RW, with 1 GiB pages when
     CPUID.80000001h:EDX[26] says so, else 2 MiB pages. The window is rounded up to the
     page size and clamped to MAXPHYADDR. Identity and HHDM do NOT share lower-level
     tables, so the kernel can tear down the identity map freely.
   * kernel segments with 4 KiB pages: W only for PF_W, NX for segments without PF_X (if
     the CPU has NX). A page shared by two segments would get the union of permissions.
10. If `boot.wait` is on the command line, wait for a key (lets you read the loader output
    on a machine without a serial port before the kernel takes over the screen).
11. ExitBootServices loop: `GetMemoryMap` into the pre-allocated buffer, then EBS with
    that key; on failure (stale key) fetch the map again and retry (up to 16 times).
    Nothing allocates or prints inside the loop (after a failed EBS only memory services
    are allowed, UEFI 2.10 s7.4.6).
12. After EBS: `cli`, convert the map (below), set `EFER.NXE` (if supported) and
    `CR0.WP`, print one line to COM1 if a UART answers the scratch-register probe, then
    `boot_jump_to_kernel`: load CR3 (the loader keeps running because the identity map
    covers it), RSP = HHDM stack top minus a fake 0 return address
    (`(RSP + 8) % 16 == 0`), RDI = HHDM pointer to `boot_info`, jump to `e_entry`.

Memory map conversion: descriptors are walked by the firmware's `DescriptorSize` (OVMF
uses 48, not `sizeof`). Types: Loader*/BootServices*/Conventional -> USABLE (unless the
`EFI_MEMORY_SP` attribute is set -> RESERVED), Runtime* -> EFI_RUNTIME, Unusable -> BAD,
ACPIReclaim/NVS, MMIO/MMIOPortSpace -> MMIO, everything else (Reserved, PalCode,
Persistent, Unaccepted, OEM types) -> RESERVED. Ranges are painted in priority order
(usable, other firmware types, then our overlays: BOOTLOADER allocations, KERNEL, the
FRAMEBUFFER range, which is added even if the firmware did not list it), each paint
cutting itself out of existing entries. Then sort by base, merge touching entries of the
same type; usable ranges are page-aligned inwards, everything else outwards.

Error handling: every failure before EBS prints `FATAL: <what>` plus the EFI status in
red on ConOut and waits for a key, then returns to the firmware via `Exit()` (the boot
manager moves on to the next boot option). If EBS keeps failing, the loader prints to COM1
(if present) and halts.

## Notes for the kernel

* `boot_info`, cmdline, mmap array, the initial stack and page tables are BOOTLOADER
  memory; the kernel image is KERNEL. The loader's own image, pool buffers and the
  firmware's boot-services memory are reported USABLE: they are dead once the kernel runs.
  The firmware's GDT/IDT live in such memory, so install your own before allocating.
* `kernel_virt_base` is the lowest PT_LOAD vaddr rounded down to 4 KiB, and corresponds to
  `kernel_phys_base`; `kernel_size` is the page-aligned span.
* The identity/HHDM window ends at the highest address in the EFI map. QEMU q35 reports a
  reserved range at 0xfd00000000-0xffffffffff, so in QEMU the window is 1 TiB: with 2 MiB
  pages (the default `qemu64` CPU has no 1 GiB pages) that costs ~8 MiB of page tables.
  With `+pdpe1gb` (and on any Skylake-or-later laptop CPU) it is 8 pages.
* Large pages may cover ranges with different MTRR types (e.g. RAM next to MMIO below
  4 GiB). The SDM (Vol. 3A 11.11.9) says the processor then may use UC or behave
  inconsistently for that page; touch MMIO through mappings you create yourself.

## Testing in QEMU

```
make O=/tmp/me-build && timeout 30 make run-headless O=/tmp/me-build   # serial.log
QEMU_MEM=6G timeout 30 make run-headless O=/tmp/me-build
QEMU_EXTRA="-cpu qemu64,+pdpe1gb" ...        # exercise the 1 GiB-page path
```
To see the loader screen: put `boot.wait` in `kern36.cfg`, then use the monitor socket
(`echo 'screendump /tmp/x.ppm' | socat - UNIX-CONNECT:$O/monitor.sock`, then
`sendkey ret` to continue). Boot the USB image as a real USB stick:
```
tools/mkusb.sh -o /tmp/usb.img /tmp/me-build
qemu-system-x86_64 -machine q35 -m 512M -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=<copy of OVMF_VARS_4M.fd> -device qemu-xhci \
  -drive if=none,id=stick,format=raw,file=/tmp/usb.img -device usb-storage,drive=stick -serial stdio
```

Verified in QEMU/OVMF (EDK II, UEFI 2.7): 256 MiB, 512 MiB, 6 GiB; 2 MiB and 1 GiB page
paths; cmdline from `kern36.cfg`; register state at `e_entry` checked with gdb (CR0.WP,
EFER.NXE/LME/LMA, IF=0, DF=0, RSP alignment, RDI) and kernel page permissions
(text R-X, rodata R-- NX, data RW- NX); fatal screens for a missing, truncated or
non-ET_EXEC kernel; the EBS retry path (stale key forced twice by a temporary test hack);
the GOP mode-switch path (forced, picks 1920x1080); `mkusb.sh` images booted from an
emulated xHCI USB stick, with both sgdisk+mkfs.fat and sfdisk+mformat.

## Booting the Acer Nitro 5 (UNVERIFIED on real hardware)

Nothing below has been tried on the actual laptop yet. The BIOS details are the usual ones
for Acer InsydeH2O setups and may differ by model/BIOS version.

1. `make O=build && tools/mkusb.sh build` -> `build/kern36-usb.img`. Optional:
   `tools/mkusb.sh -c my.cfg build` with `boot.wait` in `my.cfg` for the first attempts.
2. Write it to the WHOLE stick (not a partition): `sudo dd if=build/kern36-usb.img
   of=/dev/sdX bs=4M conv=fsync`. Double-check `sdX` with `lsblk`.
3. Enter setup with **F2** at power-on. Under *Main*, enable **F12 Boot Menu**.
4. **Secure Boot**: the loader is unsigned. On Acer you usually must set a **supervisor
   password** (*Security*) before the *Secure Boot* option becomes changeable; then set
   *Boot -> Secure Boot* to **Disabled**. (Alternative, unverified: keep Secure Boot on and
   enrol `BOOTX64.EFI`'s hash via *Security -> Select an UEFI file as trusted for
   executing*.) Remove the password again afterwards if you want.
5. Boot mode must be **UEFI** (these models have no legacy/CSM option anyway).
6. Save (F10), reboot, press **F12**, choose the USB stick (shown by vendor/model name).
7. Expected: the white "kern36 UEFI loader" banner and progress lines, then the kernel
   console on the framebuffer. There is no serial port, so if it stops, the last ConOut
   line (or a red `FATAL:` line) is the diagnosis; with `boot.wait` the loader pauses
   before ExitBootServices so you can photograph the screen.

Known real-hardware risks (unverified): the panel may be 1920x1080 or 2560x1440 (kept as
is if 32bpp); with the Nvidia dGPU in "discrete only"/MUX mode the GOP may belong to the
Nvidia option ROM; the firmware's memory map can contain MMIO entries far above RAM,
which grows the identity/HHDM window (cheap with 1 GiB pages); USB 3 ports sometimes are
not bootable on older BIOS versions - try a USB 2 port.
