# Storage: block layer, partitions, ramdisk, AHCI, NVMe

Files: `kernel/block/{block,gpt,ramdisk,selftest}.c`, `kernel/drivers/{ahci,nvme}.c`,
`kernel/include/kernel/block.h` (frozen contract), `kernel/include/kernel/storage.h`
(internal: error codes, DMA/poll helpers, CRC32, self-test switch).

## Block layer (`block.c`)
- Static registry of 32 devices (`BLOCK_MAX_DEVICES`); duplicate names refused. Each
  registration logs one line: name, size, sector count/size, model (partitions: start and parent).
- `block_read/write` check `lba + count <= sector_count` without overflow, NULL device/buffer,
  `read_only` (also inherited: a partition write goes through its parent's check).
  `count == 0` succeeds. `block_flush` with no `ops->flush` returns 0.
- Partitions get `block_partition_ops`, which re-check bounds and forward to the parent with
  `start_lba` added, so calling `dev->ops->read` on a partition directly is also safe.
- Errors (negative, same values as `KFS_E*`/Linux): `BLK_EIO -5`, `BLK_ENOMEM -12`,
  `BLK_ENODEV -19`, `BLK_EINVAL -22`, `BLK_EROFS -30`, `BLK_ERANGE -34`, `BLK_ETIMEDOUT -110`.
- No locking: single CPU, no scheduler, drivers must not be called from IRQ context.
- **Names follow PCI enumeration order** (`ahci0`, `ahci1` across all AHCI controllers;
  `nvme<controller>n<nsid>`; partitions `<disk>pN`). They are not stable identifiers: find
  volumes by GPT type GUID / superblock, as the VFS does.
- Every wait uses `storage_deadline`: bounded by `timer_ns()` *and* by a poll count with a
  1 us `timer_udelay` per poll, so waits terminate even if the LAPIC timer never started.

## Partitions (`gpt.c`)
- LBA 0 with 55AA and a 0xEE entry -> GPT. Header checks: signature, revision 1.x, header size
  92..sector size, header CRC32, MyLBA, usable range inside the disk, entry size >= 128 and a
  multiple of 8, array <= 1 MiB and inside the disk, entry array CRC32. If the primary fails, the
  backup at the last LBA is used (logged loudly); a bad backup with a good primary is a warning.
  Works with 512 and 4096-byte sectors. Entries outside the disk are skipped.
- Registered as `<disk>p<entry index + 1>` with `part_type_guid` (on-disk mixed-endian bytes) and
  the GPT name (ASCII) in `model`. Known types logged by name: EFI System, Linux filesystem,
  Microsoft basic data/reserved, Windows recovery, Linux swap, BIOS boot, K36FS.
- No 0xEE: legacy MBR. All four slots must be plausible (status 0/0x80, start > 0, inside the
  disk), otherwise "no partition table" (this is what keeps the FAT superfloppy boot image, whose
  boot sector also ends in 55AA, from producing bogus partitions). Primary `p1-p4`, extended
  (0x05/0x0F/0x85) EBR chain -> logical `p5...` (max 64, cycle-safe).
- No 55AA at all: a GPT at LBA 1 is still accepted (warning). No nesting (partitions are not scanned).

## Ramdisk (`ramdisk.c`)
`ramdisk_create(bytes)`: rounded up to 512, contiguous pmm pages via the HHDM (kmalloc
fallback), zeroed, `ram0`, `ram1`, ...; checks bounds against its own stored size. Never freed.

## AHCI (`ahci.c`)
- PCI 01.06.01; memory space + bus master enable, INTx disabled. ABAR = BAR5.
- BIOS/OS handoff if CAP2.BOH and BOHC.BOS (25 ms, 2 s if BB). GHC.AE, then HBA reset (1 s
  bound; on timeout the controller is left alone). CAP and PI are saved and rewritten if the reset
  lost them (RWO/HwInit on some chipsets, as Linux does).
- Per implemented port: stop (ST/CR, FRE/FR, 500 ms each), command list + FIS area (1 page) and
  slot-0 command table with 248 PRDs (1 page), below 4 GiB unless CAP.S64A; 64 KiB bounce buffer.
  FRE, spin-up (SUD if SSS), POD if CPD. Link: 50 ms for DET != 0 (empty port), then 1 s for
  DET = 3, COMRESET + 1 s as fallback; ICC=active if the link is in partial/slumber; 5 s for BSY to
  clear (COMRESET + 5 s once more). Signature: only 0x101 (ATA) is used; ATAPI, SEMB and port
  multipliers are logged and skipped.
- IDENTIFY DEVICE: model/serial/firmware, LBA48 (word 83) and count (100-103, else 60-61),
  logical sector size (106 bit 12 + 117-118, 4Kn), physical (106 bit 13, 512e), FLUSH CACHE
  (EXT) support, write cache state, security-locked warning.
- I/O: READ/WRITE DMA EXT (LBA28 READ/WRITE DMA fallback), <= 960 KiB and 65536 sectors per
  command, PRDT built from `vmm_virt_to_phys` of each page (merging contiguous pages); odd
  addresses or pages above 4 GiB on 32-bit HBAs use the bounce buffer. PRDBC checked for short
  transfers. FLUSH CACHE EXT (30 s bound). Completion is polled (PxIS, PxCI), 10 s bound.
- Errors: TFES/HBFS/HBDS/IFS or timeout -> log PxTFD/PxSERR/PxIS/PxCI, recover per §6.2.2.1
  (stop, clear SERR/IS, CLO or COMRESET if still busy, restart), return -EIO/-ETIMEDOUT; if
  recovery fails the disk is marked dead and fails fast from then on.
- No interrupts (GHC.IE = 0, PxIE = 0). MSI would need `irq_alloc_vector` + the MSI capability;
  not needed while all I/O is synchronous.

## NVMe (`nvme.c`)
- PCI 01.08.02; PCI PM capability: D3hot -> D0 (+10 ms); memory + bus master, INTx disabled.
  BAR0 (64-bit) mapped with `vmm_map_mmio`. CAP: MQES, DSTRD (doorbell stride), TO (ready
  timeout, capped at 30 s), CSS must include NVM, MPSMIN must allow 4 KiB. All-ones CAP = device off.
- Disable (waits for RDY=1 first if EN=1/RDY=0, then EN=0 -> RDY=0), admin SQ/CQ (64 entries
  or MQES+1), CC = NVM, 4 KiB pages, 64/16-byte entries, enable, wait RDY (fails on CFS),
  INTMS = all masked. IDENTIFY controller (model/serial/fw, MDTS, NN, VWC), Get Features power
  state -> PS0 if not 0, Set Features Number of Queues (1+1), create I/O CQ 1 and SQ 1.
- Namespaces: active list (CNS 2, NVMe >= 1.1) else 1..NN, max 8; IDENTIFY namespace: NSZE,
  FLBAS (incl. the NVMe 2.0 upper index bits), LBADS 512..64K, namespaces with metadata skipped,
  NSATTR write-protect -> `read_only`. Registered as `nvme<c>n<nsid>`, partitions scanned.
- I/O: READ/WRITE with PRP1/PRP2 or a PRP list (one page per controller), per command
  <= min(MDTS, 1 MiB) and <= 65536 blocks; non-dword-aligned buffers bounce (64 KiB). FLUSH.
  Phase-tag polling, CID checked, CQ head doorbell, status decoded (SCT/SC names, DNR).
- A timeout (10 s I/O, 5 s admin, 30 s flush) or a CID mismatch disables the controller
  (CC.EN=0 aborts DMA) and marks it dead; later I/O returns -EIO immediately. No controller reset
  / re-init yet.

## Self-test (`selftest.c`)
Enable with `#define STORAGE_SELFTEST` in `storage.h` and set `STORAGE_SELFTEST_DEV` (disk or
partition). Runs at the end of `nvme_init`: lists partitions with the K36FS type GUID, then on a
4 MiB ramdisk and on the scratch device: single sectors at the start/middle/end, multi-sector
transfers across page boundaries with buffers at +2 (direct DMA) and +1 (bounce), a >1 MiB
transfer (several commands), flush, out-of-range/overflow/NULL/read-only rejection, and a
device error (read past the end through the driver, then a normal read must work).
**Interlock:** it only writes if the device's sector 0 is all zeros or holds its own pattern,
because device names depend on enumeration order. Pattern: 32-bit LE word k (device byte 4k)
= k * 2654435761 ^ seed, seeds 0x11111111..0x66666666 per region, so the image can be checked
from the host after QEMU exits.

## Verified in QEMU 8.2 (q35, OVMF)
- AHCI (ICH9 8086:2922): one disk, two disks, second AHCI controller, empty ports, empty and
  loaded ATAPI drive (skipped), 512e disk (physical 4096 reported), 6 GiB guest; self-test passed,
  image checked on the host; device error -> TFES (TFD 0x41 / ERR 0x04) -> recovery -> next I/O ok.
- NVMe (1b36:0010): 512-byte and 4096-byte LBAs, `mdts=1` (8 KiB per command; PRP lists for
  unaligned buffers) and `mdts=2`, controller without namespaces, namespaces 2 and 5 only; error
  status decode ("LBA out of range"); host-side check of the image.
- GPT (sgdisk, 512) with ESP + K36FS + Linux + Microsoft: GUID bytes equal
  `K36FS_GPT_TYPE_GUID`, self-test on the K36FS partition landed at the right offset and
  `sgdisk -v` was still clean. GPT on 4096-byte sectors (generated), primary header corrupt and
  primary entry array corrupt (backup used), both corrupt (no partitions), MBR with an extended
  chain (p1, p5, p6). VFS mounted K36FS through `ahci1` and `nvme0n1`.
- Testing note: **OVMF repairs a corrupt primary GPT from the backup** (EDK2 PartitionDxe) on
  any disk it can write before our kernel runs. To test the backup path attach the disk
  read-only (e.g. `-drive if=none,id=b,readonly=on,file=x.img -device nvme,drive=b,serial=b`).

## Not verified / limits
- **Nothing has run on the real Nitro 5 yet.** Expect an Intel PCH AHCI (often with no SATA
  disk: all ports "no device") and the boot SSD on NVMe. If firmware setup has the SATA mode on
  "Optane without RAID"/RST, the SSD is hidden behind an Intel class 01.04 RAID/VMD function: the
  driver logs a hint to switch to AHCI (Acer: F2 setup, Main; Ctrl+S may reveal the option). VMD
  itself is not supported.
- 4Kn SATA (logical 4096) is code-reviewed only: QEMU's IDE/AHCI cannot emulate it.
- No Intel PCS (config 0x92) port-enable quirk (old ICH only), no port multipliers, no NCQ, no
  hot-plug, no MSI/MSI-X, no NVMe reset after a timeout, no APST changes, no NVMe shutdown
  notification (CC.SHN) at power-off (we have no power-off path yet; data is safe after FLUSH).
- AHCI controllers without S64A need DMA pages below 4 GiB; the pmm has no zones, so this fails
  (logged) if the allocation lands higher. Never seen with the first-fit pmm.
- No unregister; ramdisks and port memory are never freed.

## UTM notes
UTM's x86_64 "q35" machines (QEMU underneath) expose the same Intel ICH9 AHCI controller
(8086:2922): UTM's "IDE" drive interface on q35 lands on it, so disks appear as `ahciN`; the
CD drive is ATAPI and is skipped. UTM's "NVMe" interface gives a QEMU NVMe controller (`nvme0n1`).
Avoid "VirtIO" for disks (no virtio-blk driver). On Apple Silicon hosts, x86_64 VMs are
emulated (TCG): slow, but the same code paths as in our QEMU runs.
