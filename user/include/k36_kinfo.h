/* Copy of kernel/include/kernel/kinfo.h (the k36_kinfo "what" codes and formats). Keep in sync. */
/* k36_kinfo(2), kern36 system call 1001: kernel information as text, for user-space
 * replacements of lsblk, df, lspci, free and for tests. Owned by I/O. Self-contained so user
 * programs may include it.
 *
 *   long k36_kinfo(int what, char *buf, size_t cap);
 *
 * Writes at most cap bytes of the text (NUL-terminated if it fits) and returns the length
 * of the WHOLE text, without the NUL - like snprintf: if the result is >= cap, call again
 * with a bigger buffer. buf may be NULL when cap is 0. Errors: -EINVAL (unknown what),
 * -EFAULT, -ENODATA (information not available), -ENOMEM.
 *
 * Every format is line based; lines starting with '#' are a header naming the columns;
 * columns are separated by one space; '-' marks an empty field; only the LAST column may
 * contain spaces. */
#ifndef K36_KINFO_H_USER
#define K36_KINFO_H_USER

/* NAME MAJ:MIN SIZE_BYTES SECTOR_SIZE RO PARENT CONTENT MOUNTPOINT MODEL
 * e.g. "ahci0p2 8:3 67108864 512 0 ahci0 k36fs / -" */
#define K36_KINFO_BLOCKDEVS 1
/* DEVICE MOUNTPOINT FSTYPE RO BLOCK_SIZE BLOCKS FREE_BLOCKS INODES FREE_INODES LABEL */
#define K36_KINFO_MOUNTS    2
/* SLOT VENDOR:DEVICE CLASS.SUB.PROGIF IRQ DESCRIPTION
 * e.g. "00:1f.2 8086:2922 01.06.01 10 SATA controller (AHCI) [Intel]" */
#define K36_KINFO_PCI       3
/* "Key: value unit" lines, /proc/meminfo style: MemTotal, MemFree, MemUsed (kB) */
#define K36_KINFO_MEMINFO   4
/* START END SIZE_KIB TYPE: the firmware memory map, physical addresses in hex */
#define K36_KINFO_MEMMAP    5
/* "key value" lines for tests: open_files, mounts, tty_rx_bytes, tty_signals, tty_opens */
#define K36_KINFO_IOSTAT    6

/* --- Additions (ACPI, milestone 5: kernel/acpi/kinfo.c, docs/acpi.md). -ENODATA when the
 * ACPI interpreter is not running (acpi=off, acpi=noaml, AML failure). --- */
/* NAME TYPE PRESENT STATE PERCENT RATE REMAINING FULL DESIGN VOLTAGE UNIT TECHNOLOGY CYCLES
 * DESCRIPTION: AC adapters (TYPE ac, STATE online|offline|unknown, other fields '-') and
 * batteries (TYPE battery, STATE charging|discharging|full|idle|absent|unknown; RATE in mW
 * or mA, capacities in mWh or mAh per UNIT "mW"/"mA"; VOLTAGE in mV), e.g.
 * "BAT0 battery 1 discharging 75 1500 3750 5000 5200 12000 mW rechargeable 7 K36BAT LION kern36" */
#define K36_KINFO_ACPI_POWER   7
/* NAME TEMP_DC CRITICAL_DC PASSIVE_DC PATH: thermal zones, tenths of a degree Celsius */
#define K36_KINFO_ACPI_THERMAL 8
/* PATH TYPE HID STATUS UID CIDS: namespace devices (TYPE device|processor|thermal|power),
 * STATUS = _STA in hex (0xf = present, enabled, shown, functioning), e.g.
 * "\_SB_.PCI0.SF8_ device PNP0700 0xf - -" */
#define K36_KINFO_ACPI_DEVICES 9
/* SLOT PIN GSI TRIGGER POLARITY REGISTERED SOURCE: PCI INTx routing from the _PRT */
#define K36_KINFO_ACPI_PCIIRQ  10
/* GSI VECTOR TRIGGER POLARITY STATE COUNT DEVICES: IOAPIC lines managed by ACPI */
#define K36_KINFO_ACPI_IRQS    11
/* "key value" lines: mode, acpica_version, tables, sci_events, gpe_events, ec, ... */
#define K36_KINFO_ACPI_STATUS  12

/* --- Additions (USB, milestone 5: kernel/drivers/usb/core.c, docs/usb.md). -ENODATA when
 * there is no xHCI controller (or usb=off). --- */
/* BUS ADDR PORT SPEED ID CLASS DRIVER SERIAL NAME: one line per root hub (ADDR 0, PORT and
 * SPEED '-', ID = PCI vendor:device, DRIVER xhci, SERIAL = PCI slot) and per device (PORT =
 * root port, then hub ports: "3.2"; SPEED low|full|high|super|super+; CLASS = device class
 * triple, or the first interface's when the device's is 0; DRIVER = bound class drivers,
 * comma-separated; SERIAL with spaces as '_'), e.g.
 * "1 2 5 super 46f4:0001 08.06.50 usb-storage 1-0000:00:04.0-1 QEMU QEMU USB HARDDRIVE".
 * A last "# dma_pages N devices N usbd PID" line gives resource counts for tests. */
#define K36_KINFO_USB          13
/* BUS ADDR KIND INDEX DATA: raw descriptors for lsusb -v. KIND device (INDEX 0) and config
 * (INDEX = bConfigurationValue): DATA in hex; KIND string: INDEX = string index, DATA text. */
#define K36_KINFO_USB_DESC     14

/* --- Additions (process accounting, for top(1): kernel/proc/acct.c, docs/process.md). --- */
/* "key value" lines: user_ms, system_ms, idle_ms (CPU time since boot, by timer-tick
 * sampling), uptime_ms, hz (ticks per second), "load_x100 L1 L5 L15" (load averages times
 * 100), tasks, running, sleeping, zombie, kthreads (process counts, idle task excluded) */
#define K36_KINFO_CPUSTAT      15
/* PID STATE UTIME_MS STIME_MS CUTIME_MS CSTIME_MS RSS_KB VSZ_KB KTHREAD NAME: one line per
 * process. STATE R runnable/running, S interruptible sleep, D uninterruptible sleep,
 * I a kernel thread in an uninterruptible sleep (idle, waiting for work), Z zombie; UTIME/STIME = CPU time in user mode / in the kernel; CUTIME/CSTIME = the same
 * for children it has waited for; KTHREAD 1 for kernel threads, e.g.
 * "7 R 1520 230 0 0 412 2060 0 spin" */
#define K36_KINFO_PROCSTAT     16
/* Addition (threads, kernel/proc/acct.c): PID TID STATE PRIO UTIME_MS STIME_MS NTHREADS
 * NAME, one line per thread of every user process (PID = the process, TID = the thread;
 * the main thread has TID = PID). STATE R/S/D as above, Z for a main thread that has
 * ended while other threads run; PRIO = the scheduling policy's level (as in ps);
 * NTHREADS = live threads of the process. PROCSTAT and CPUSTAT ("tasks") count processes;
 * CPUSTAT's "threads" line counts the live user threads. e.g. "31 33 R 0 1520 3 4 race" */
#define K36_KINFO_THREADS      17
/* --- Addition (tracing, kernel/lib/printk.c, docs/tracing.md). Number 20, leaving 15-19
 * for other additions. --- */
/* The kernel log (dmesg): raw text, NOT columns and no '#' header. Everything the kernel
 * printed since boot, as far as the 128 KiB ring still holds it, oldest line first; every
 * line starts with "[SECONDS.MICROSECONDS] " (time since boot), e.g.
 * "[    0.412345] ahci0: port 0: QEMU HARDDISK, 131072 sectors". */
#define K36_KINFO_KLOG         20
/* --- Addition (agent vm, round 2: kernel/mm/vmstat.c, docs/observe-vm.md, memwatch(1)).
 * Number 24, clear of 15-19 and 20-23 that other additions may take. --- */
/* "key value" lines, then a '#' header and one line per process with an address space:
 * page_size, frames_total (frames the allocator manages), frames_free, frames_user (mapped
 * by user space: reference count > 0), frames_shared (count > 1: copy-on-write or
 * MAP_SHARED), frames_pagetable (page-table pages of all user address spaces),
 * frames_kheap (the kernel heap's arena), kheap_bytes, kheap_free_bytes, rss_pages_sum,
 * processes, and since boot: faults, demand_zero, cow, stack_growth, frames_freed, invlpg.
 * "# PID RSS_PAGES PT_PAGES VMAS VSZ_KB NAME", e.g. "7 52 6 5 1188 sh" */
#define K36_KINFO_VMSTAT       24
/* --- Addition (pmap(1), kernel/mm/vmstat.c). The only kind that takes an argument: the
 * fourth system-call argument is a PID (0 = the caller; a thread's TID gives its process). ---
 * First line "pid PID rss_pages N pt_pages N brk_start HEX brk HEX name NAME", then
 * "# START END PROT KIND PRESENT SHARED" and one line per region (VMA), lowest address first:
 * START and END in hex (END exclusive), PROT three characters from "rwx" or '-', KIND image
 * (loaded from the program file by exec), heap (brk), stack (the main stack), shared
 * (MAP_SHARED) or anon (other private memory: mmap, thread stacks and their guard pages),
 * PRESENT the pages of the region that have a frame now, SHARED how many of those frames
 * are also mapped somewhere else (copy-on-write after fork, or MAP_SHARED), e.g.
 * "400000 40c000 r-x image 12 0". ESRCH if there is no such process or it has no address
 * space (kernel threads, zombies). */
#define K36_KINFO_VMAS         25
#endif
