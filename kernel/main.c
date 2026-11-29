/* kmain: boot sequence. Owned by the skeleton/integrator. Each init function is
 * implemented by the subsystem named in its header; kernel/stubs.c provides weak
 * fallbacks so the kernel links while subsystems are still being written. */
#include <bootinfo.h>
#include <kernel/acpi.h>
#include <kernel/block.h>
#include <kernel/console.h>
#include <kernel/file.h>
#include <kernel/io.h>
#include <kernel/irq.h>
#include <kernel/keyboard.h>
#include <kernel/mm.h>
#include <kernel/net.h>
#include <kernel/pci.h>
#include <kernel/printk.h>
#include <kernel/proc.h>
#include <kernel/serial.h>
#include <kernel/shell.h>
#include <kernel/timer.h>
#include <kernel/usb.h>
#include <kernel/vfs.h>

uint64_t hhdm_offset = HHDM_OFFSET;

static const char *mem_type_name(uint32_t t) {
    static const char *n[] = { "?", "usable", "reserved", "acpi-reclaim", "acpi-nvs", "bad",
                               "bootloader", "kernel", "framebuffer", "efi-runtime", "mmio" };
    return t < sizeof n / sizeof n[0] ? n[t] : "?";
}

void kmain(struct boot_info *bi) {
    if (!bi || bi->magic != BOOTINFO_MAGIC || bi->version != BOOTINFO_VERSION)
        panic("bad boot_info %p (magic %lx)", (void *)bi, bi ? bi->magic : 0UL);
    hhdm_offset = bi->hhdm_offset;

    serial_init();
    console_init(&bi->fb);
    kprintf("kern36 booting (x86_64)\n");
    kprintf("cmdline: \"%s\"\n", bi->cmdline ? bi->cmdline : "");
    /* font=N on the command line: text N times larger (for a projector). */
    for (const char *c = bi->cmdline ? bi->cmdline : ""; *c; c++) {
        if ((c == bi->cmdline || c[-1] == ' ') && c[0] == 'f' && c[1] == 'o' && c[2] == 'n' &&
            c[3] == 't' && c[4] == '=' && c[5] >= '1' && c[5] <= '9') {
            if (console_set_font_scale(c[5] - '0') < 0)
                kprintf("font=%c: that size does not fit this screen\n", c[5]);
            else
                kprintf("font=%c: console text drawn %c times larger\n", c[5], c[5]);
            break;
        }
    }
    kprintf("kernel: phys %lx virt %lx size %lu KiB\n", bi->kernel_phys_base,
            bi->kernel_virt_base, bi->kernel_size / 1024);
    kprintf("framebuffer: %ux%u pitch %u at phys %lx\n", bi->fb.width, bi->fb.height,
            bi->fb.pitch, bi->fb.phys_addr);
    for (uint64_t i = 0; i < bi->mmap_count; i++)
        kprintf("  mem %016lx-%016lx %s\n", bi->mmap[i].base,
                bi->mmap[i].base + bi->mmap[i].length - 1, mem_type_name(bi->mmap[i].type));

    cpu_init();
    pmm_init(bi);
    vmm_init(bi);
    heap_init();
    kprintf("memory: %lu MiB total, %lu MiB free\n", pmm_total_bytes() >> 20, pmm_free_bytes() >> 20);

    acpi_init(bi->rsdp_phys);
    apic_init();
    timer_init();
    irq_enable();

    pci_init();
    acpi_late_init(bi);    /* ACPICA: namespace, SCI, _PRT routing, EC, buttons (docs/acpi.md) */
    keyboard_init();

    block_init();
    ahci_init();
    nvme_init();
    usb_init(bi);          /* xHCI, hubs, USB keyboards and sticks (kernel/drivers/usb, docs/usb.md) */
    net_init(bi);          /* network cards, lo (kernel/net/core.c) */
    vfs_init();
    vfs_mount_root();

    io_set_boot_info(bi);  /* lets k36_kinfo report the firmware memory map */
    userspace_start(bi); /* returns only if no init program could be started */
    shell_run(bi);
}
