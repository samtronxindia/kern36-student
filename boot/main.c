/*
 * main.c - kern36 UEFI loader: boot flow.
 *
 *   1. disable the watchdog, sanity-check the CPU paging mode
 *   2. open the volume we were loaded from, read + validate + load \kernel.elf
 *   3. read optional \kern36.cfg (first line -> cmdline)
 *   4. pick a 32bpp GOP mode, describe the framebuffer
 *   5. find ACPI RSDP / SMBIOS in the configuration table
 *   6. size + allocate everything the kernel hand-off needs (page tables, stack,
 *      boot_info + cmdline + memory map array) BEFORE the final GetMemoryMap
 *   7. build page tables, fill boot_info
 *   8. GetMemoryMap + ExitBootServices (retry on stale map key, no allocations between)
 *   9. convert the map, set EFER.NXE/CR0.WP, switch CR3 + stack, jump to the kernel
 *
 * Every allocation is EfiLoaderData from AllocatePages and is recorded in g_allocs, so
 * the final map can mark it BOOTLOADER/KERNEL; OEM memory types are deliberately not
 * used because some firmware mishandles them.
 */
#include "loader.h"

EFI_SYSTEM_TABLE  *g_st;
EFI_BOOT_SERVICES *g_bs;
EFI_HANDLE         g_image;

#define MAX_ALLOCS   16
#define CMDLINE_MAX  1024
#define STACK_SIZE   (64 * 1024)
#define FILE_CHUNK   (1024 * 1024)
#define MAX_KERNEL_FILE (256ULL << 20)

static struct overlay g_allocs[MAX_ALLOCS];
static uint32_t g_nallocs;

static const EFI_GUID guid_loaded_image = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static const EFI_GUID guid_sfs = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
static const EFI_GUID guid_file_info = EFI_FILE_INFO_ID;
static const EFI_GUID guid_gop = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static const EFI_GUID guid_acpi20 = EFI_ACPI_20_TABLE_GUID;
static const EFI_GUID guid_acpi10 = EFI_ACPI_10_TABLE_GUID;
static const EFI_GUID guid_smbios = EFI_SMBIOS_TABLE_GUID;
static const EFI_GUID guid_smbios3 = EFI_SMBIOS3_TABLE_GUID;

uint64_t alloc_pages(uint64_t pages, uint32_t boot_type, const char *what) {
    EFI_PHYSICAL_ADDRESS addr = 0;
    if (g_nallocs >= MAX_ALLOCS) fatal(EFI_OUT_OF_RESOURCES, "too many allocations (%s)", what);
    EFI_STATUS st = g_bs->allocate_pages(AllocateAnyPages, EfiLoaderData, pages, &addr);
    if (EFI_ERROR(st))
        fatal(st, "cannot allocate %lu pages (%lu KiB) for %s", pages, pages * 4, what);
    g_allocs[g_nallocs].base = addr;
    g_allocs[g_nallocs].length = pages * PAGE_SIZE;
    g_allocs[g_nallocs].type = boot_type;
    g_nallocs++;
    return addr;
}

static void *pool_alloc(UINTN size, const char *what) {
    void *p = 0;
    EFI_STATUS st = g_bs->allocate_pool(EfiLoaderData, size, &p);
    if (EFI_ERROR(st) || !p) fatal(st, "cannot allocate %lu bytes for %s", (uint64_t)size, what);
    return p;
}

static void ascii_from_ucs2(char *dst, size_t cap, const CHAR16 *src) {
    size_t i = 0;
    if (src)
        for (; src[i] && i + 1 < cap; i++) dst[i] = src[i] < 0x7f ? (char)src[i] : '?';
    dst[i] = 0;
}

/* ------------------------------------------------------------------ files */

/* Reads a whole file from the boot volume into pool memory (one extra NUL byte appended).
 * Returns NULL only if `optional` and the file does not exist. */
static uint8_t *read_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path, const char *name,
                          uint64_t *size_out, uint64_t max_size, int optional) {
    EFI_FILE_PROTOCOL *f = 0;
    EFI_STATUS st = root->open(root, &f, path, EFI_FILE_MODE_READ, 0);
    if (st == EFI_NOT_FOUND && optional) return 0;
    if (EFI_ERROR(st)) fatal(st, "cannot open \\%s on the boot volume", name);

    UINTN isz = 0;
    st = f->get_info(f, &guid_file_info, &isz, 0);
    if (st != EFI_BUFFER_TOO_SMALL || isz < sizeof(EFI_FILE_INFO))
        fatal(st, "GetInfo(\\%s) failed", name);
    EFI_FILE_INFO *info = pool_alloc(isz, "file info");
    st = f->get_info(f, &guid_file_info, &isz, info);
    if (EFI_ERROR(st)) fatal(st, "GetInfo(\\%s) failed", name);
    if (info->attribute & EFI_FILE_DIRECTORY) fatal(EFI_LOAD_ERROR, "\\%s is a directory", name);
    uint64_t size = info->file_size;
    g_bs->free_pool(info);
    if (size > max_size) fatal(EFI_LOAD_ERROR, "\\%s is too large (%lu bytes)", name, size);

    uint8_t *buf = pool_alloc(size + 1, name);
    /* Read in chunks: some firmware FAT drivers fail or time out on very large reads. A
     * short read is legal (UEFI 13.5.4); zero bytes before the end means truncation. */
    uint64_t done = 0;
    while (done < size) {
        UINTN n = size - done > FILE_CHUNK ? FILE_CHUNK : size - done;
        st = f->read(f, &n, buf + done);
        if (EFI_ERROR(st)) fatal(st, "read error in \\%s at offset %lu", name, done);
        if (n == 0) fatal(EFI_VOLUME_CORRUPTED, "\\%s: unexpected end of file at %lu of %lu", name, done, size);
        done += n;
    }
    buf[size] = 0;
    f->close(f);
    *size_out = size;
    return buf;
}

/* ------------------------------------------------------------------ graphics */

static int mask_shift_size(uint32_t m, uint8_t *shift, uint8_t *size) {
    if (!m) return 0;
    uint8_t s = (uint8_t)__builtin_ctz(m);
    uint32_t v = m >> s;
    if (v & (v + 1)) return 0; /* not contiguous */
    *shift = s;
    *size = (uint8_t)__builtin_popcount(m);
    return 1;
}

/* Fills colour fields of fb from a mode; returns 1 if it is a 32bpp direct-colour mode. */
static int mode_fb_format(const EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi, struct boot_framebuffer *fb) {
    struct boot_framebuffer t;
    memset(&t, 0, sizeof t);
    switch (mi->pixel_format) {
    case PixelRedGreenBlueReserved8BitPerColor: /* byte0 R, byte1 G, byte2 B, byte3 X */
        t.red_shift = 0; t.green_shift = 8; t.blue_shift = 16;
        t.red_size = t.green_size = t.blue_size = 8;
        break;
    case PixelBlueGreenRedReserved8BitPerColor: /* byte0 B, byte1 G, byte2 R, byte3 X */
        t.blue_shift = 0; t.green_shift = 8; t.red_shift = 16;
        t.red_size = t.green_size = t.blue_size = 8;
        break;
    case PixelBitMask: {
        const EFI_PIXEL_BITMASK *m = &mi->pixel_information;
        if (!mask_shift_size(m->red_mask, &t.red_shift, &t.red_size) ||
            !mask_shift_size(m->green_mask, &t.green_shift, &t.green_size) ||
            !mask_shift_size(m->blue_mask, &t.blue_shift, &t.blue_size))
            return 0;
        if ((m->red_mask & m->green_mask) || (m->red_mask & m->blue_mask) ||
            (m->green_mask & m->blue_mask) || (m->reserved_mask & (m->red_mask | m->green_mask | m->blue_mask)))
            return 0;
        /* UEFI 12.9: bpp is given by the highest set bit of all four masks. */
        uint32_t all = m->red_mask | m->green_mask | m->blue_mask | m->reserved_mask;
        if (32 - __builtin_clz(all) <= 24) return 0; /* 16/24bpp: not supported */
        break;
    }
    default:
        return 0; /* PixelBltOnly: no linear framebuffer */
    }
    if (mi->horizontal_resolution == 0 || mi->vertical_resolution == 0 ||
        mi->pixels_per_scan_line < mi->horizontal_resolution)
        return 0;
    t.width = mi->horizontal_resolution;
    t.height = mi->vertical_resolution;
    t.pitch = mi->pixels_per_scan_line * 4;
    t.bpp = 32;
    *fb = t;
    return 1;
}

static EFI_GRAPHICS_OUTPUT_PROTOCOL *find_gop(void) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
    /* Prefer the GOP on the active console handle: on hybrid-graphics laptops there can be
     * several GOP instances and LocateProtocol returns an arbitrary one. */
    if (g_st->console_out_handle &&
        !EFI_ERROR(g_bs->handle_protocol(g_st->console_out_handle, &guid_gop, (void **)&gop)) &&
        gop && gop->mode && gop->mode->frame_buffer_base)
        return gop;
    gop = 0;
    if (EFI_ERROR(g_bs->locate_protocol(&guid_gop, 0, (void **)&gop)) || !gop || !gop->mode)
        return 0;
    return gop;
}

static void setup_framebuffer(struct boot_framebuffer *fb) {
    memset(fb, 0, sizeof *fb);
    EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = find_gop();
    if (!gop) { con_printf("  GOP: not available, booting without framebuffer\n"); return; }

    struct boot_framebuffer cand;
    int cur_ok = gop->mode->mode < gop->mode->max_mode && gop->mode->info &&
                 mode_fb_format(gop->mode->info, &cand);
    if (cur_ok) {
        con_printf("  GOP: keeping current mode %u (%ux%u)\n", gop->mode->mode, cand.width, cand.height);
    } else {
        /* Pick the largest 32bpp mode within 1920x1080; failing that the smallest 32bpp. */
        int64_t best = -1, small = -1;
        uint64_t best_area = 0, small_area = UINT64_MAX;
        for (uint32_t m = 0; m < gop->mode->max_mode; m++) {
            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi = 0;
            UINTN isz = 0;
            if (EFI_ERROR(gop->query_mode(gop, m, &isz, &mi)) || !mi) continue;
            if (isz >= sizeof *mi && mode_fb_format(mi, &cand)) {
                uint64_t area = (uint64_t)cand.width * cand.height;
                if (cand.width <= 1920 && cand.height <= 1080 && area > best_area) { best = m; best_area = area; }
                if (area < small_area) { small = m; small_area = area; }
            }
            g_bs->free_pool(mi);
        }
        if (best < 0) best = small;
        if (best < 0) { con_printf("  GOP: no 32bpp mode among %u modes, no framebuffer\n", gop->mode->max_mode); return; }
        con_printf("  GOP: current mode unsuitable, switching to mode %u\n", (uint32_t)best);
        EFI_STATUS st = gop->set_mode(gop, (uint32_t)best);
        if (EFI_ERROR(st)) { con_printf("  GOP: SetMode failed (%r), no framebuffer\n", st); return; }
        /* The text console may have been drawn for the old geometry; re-init it. */
        if (g_st->con_out) {
            g_st->con_out->set_mode(g_st->con_out, (UINTN)g_st->con_out->mode->mode);
            g_st->con_out->clear_screen(g_st->con_out);
        }
        if (!gop->mode->info || !mode_fb_format(gop->mode->info, &cand)) {
            con_printf("  GOP: new mode not usable, no framebuffer\n");
            return;
        }
    }
    if (!gop->mode->frame_buffer_base) { con_printf("  GOP: framebuffer base is 0, none\n"); return; }
    cand.phys_addr = gop->mode->frame_buffer_base;
    cand.size_bytes = (uint64_t)cand.pitch * cand.height;
    *fb = cand;
    con_printf("  GOP: %ux%u pitch %u at %lx (%lu KiB), R%u:%u G%u:%u B%u:%u\n", fb->width,
               fb->height, fb->pitch, fb->phys_addr, fb->size_bytes >> 10, fb->red_shift,
               fb->red_size, fb->green_shift, fb->green_size, fb->blue_shift, fb->blue_size);
}

/* ------------------------------------------------------------------ firmware tables */

static int checksum_ok(const void *p, uint64_t len) {
    uint8_t s = 0;
    for (uint64_t i = 0; i < len; i++) s += ((const uint8_t *)p)[i];
    return s == 0;
}

/* ACPI 6.5 s5.2.5.3: v1 checksum covers 20 bytes; rev>=2 adds Length/extended checksum. */
static int rsdp_ok(const uint8_t *r, int want_v2) {
    if (!r || memcmp(r, "RSD PTR ", 8) != 0 || !checksum_ok(r, 20)) return 0;
    if (!want_v2) return 1;
    uint32_t len;
    memcpy(&len, r + 20, 4);
    return r[15] >= 2 && len >= 36 && len < 4096 && checksum_ok(r, len);
}

static void find_config_tables(struct boot_info *bi) {
    uint64_t acpi1 = 0, smb2 = 0;
    for (UINTN i = 0; i < g_st->number_of_table_entries; i++) {
        const EFI_CONFIGURATION_TABLE *t = &g_st->configuration_table[i];
        uint64_t p = (uint64_t)(uintptr_t)t->vendor_table;
        if (guid_eq(&t->vendor_guid, &guid_acpi20) && rsdp_ok(t->vendor_table, 1)) bi->rsdp_phys = p;
        else if (guid_eq(&t->vendor_guid, &guid_acpi10) && rsdp_ok(t->vendor_table, 0)) acpi1 = p;
        else if (guid_eq(&t->vendor_guid, &guid_smbios3) && p && !memcmp(t->vendor_table, "_SM3_", 5)) bi->smbios_phys = p;
        else if (guid_eq(&t->vendor_guid, &guid_smbios) && p && !memcmp(t->vendor_table, "_SM_", 4)) smb2 = p;
    }
    if (!bi->rsdp_phys) bi->rsdp_phys = acpi1;
    if (!bi->smbios_phys) bi->smbios_phys = smb2;
    con_printf("  ACPI RSDP %lx (%s), SMBIOS %lx (%s)\n", bi->rsdp_phys,
               !bi->rsdp_phys ? "NOT FOUND" : bi->rsdp_phys == acpi1 ? "1.0" : "2.0+",
               bi->smbios_phys, !bi->smbios_phys ? "not found" : bi->smbios_phys == smb2 ? "2.x" : "3.x");
    if (!bi->rsdp_phys) {
        con_color(EFI_YELLOW);
        con_printf("  WARNING: no ACPI RSDP; the kernel will not find the APIC/HPET\n");
        con_color(EFI_LIGHTGRAY);
    }
}

/* ------------------------------------------------------------------ CPU state */

static inline uint64_t read_cr0(void) { uint64_t v; __asm__ volatile("mov %%cr0, %0" : "=r"(v)); return v; }
static inline uint64_t read_cr4(void) { uint64_t v; __asm__ volatile("mov %%cr4, %0" : "=r"(v)); return v; }
static inline void write_cr0(uint64_t v) { __asm__ volatile("mov %0, %%cr0" : : "r"(v) : "memory"); }
static inline uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr(uint32_t msr, uint64_t v) {
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
#define MSR_EFER 0xc0000080
#define EFER_NXE (1ULL << 11)
#define CR0_WP   (1ULL << 16)
#define CR4_LA57 (1ULL << 12)

/* Whole-word search in the command line (tokens separated by spaces). */
static int has_token(const char *cmd, const char *tok) {
    size_t tl = strlen(tok);
    for (const char *p = cmd; *p;) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == tl && memcmp(p, tok, tl) == 0) return 1;
        p = e;
    }
    return 0;
}

/* `boot.wait` on the command line: stop before ExitBootServices so the loader's output can
 * be read on a machine without a serial port (the kernel console overwrites the screen). */
static void wait_for_key(void) {
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *in = g_st->con_in;
    if (!in) return;
    con_color(EFI_YELLOW);
    con_printf("boot.wait: press any key to continue...\n");
    con_color(EFI_LIGHTGRAY);
    EFI_INPUT_KEY key;
    while (in->read_key_stroke(in, &key) == EFI_SUCCESS) { }
    while (in->read_key_stroke(in, &key) != EFI_SUCCESS) g_bs->stall(50 * 1000);
}

/* ------------------------------------------------------------------ main */

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st_) {
    g_image = image;
    g_st = st_;
    g_bs = st_->boot_services;
    EFI_STATUS st;

    /* UEFI 2.10 s3.4.1: the boot manager arms a 5-minute watchdog before starting us. A
     * fatal-error screen must not reset the machine, so turn it off. */
    g_bs->set_watchdog_timer(0, 0, 0, 0);
    con_init();
    con_color(EFI_WHITE);
    con_printf("\nkern36 UEFI loader\n");
    con_color(EFI_LIGHTGRAY);
    {
        char vendor[64];
        ascii_from_ucs2(vendor, sizeof vendor, g_st->firmware_vendor);
        con_printf("  firmware: %s rev %x, UEFI %u.%u\n", vendor, g_st->firmware_revision,
                   g_st->hdr.revision >> 16, (g_st->hdr.revision & 0xffff) / 10);
    }

    struct cpu_features cpu;
    cpu_detect(&cpu);
    con_printf("  cpu: NX %s, 1GiB pages %s, MAXPHYADDR %u\n", cpu.nx ? "yes" : "no",
               cpu.page1gb ? "yes" : "no", (uint32_t)cpu.maxphyaddr);
    /* We build 4-level tables; with LA57 on, CR3 would be a PML5 (SDM 4.5). It cannot be
     * turned off without leaving long mode, which a loader cannot safely do here. */
    if (read_cr4() & CR4_LA57)
        fatal(EFI_UNSUPPORTED, "firmware enabled 5-level paging (CR4.LA57); not supported");

    /* ---- boot volume ---- */
    EFI_LOADED_IMAGE_PROTOCOL *li = 0;
    st = g_bs->handle_protocol(image, &guid_loaded_image, (void **)&li);
    if (EFI_ERROR(st) || !li) fatal(st, "no Loaded Image protocol on our image handle");
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = 0;
    st = g_bs->handle_protocol(li->device_handle, &guid_sfs, (void **)&sfs);
    if (EFI_ERROR(st) || !sfs)
        fatal(st, "boot device has no FAT file system (Simple File System protocol)");
    EFI_FILE_PROTOCOL *root = 0;
    st = sfs->open_volume(sfs, &root);
    if (EFI_ERROR(st) || !root) fatal(st, "cannot open the boot volume");
    con_printf("  loader at %lx (%lu KiB)\n", (uint64_t)(uintptr_t)li->image_base, li->image_size >> 10);

    /* ---- kernel ---- */
    uint64_t ksize = 0;
    uint8_t *kfile = read_file(root, L"\\kernel.elf", "kernel.elf", &ksize, MAX_KERNEL_FILE, 0);
    con_printf("  read \\kernel.elf: %lu bytes\n", ksize);
    struct kernel_image k;
    elf_load(kfile, ksize, &k);
    g_bs->free_pool(kfile);
    con_printf("  kernel: entry %lx, %lu KiB at phys %lx\n", k.entry, k.size >> 10, k.phys_base);

    /* ---- command line ---- */
    char cmdline[CMDLINE_MAX];
    cmdline[0] = 0;
    {
        uint64_t csize = 0;
        uint8_t *cfg = read_file(root, L"\\kern36.cfg", "kern36.cfg", &csize, 1 << 20, 1);
        if (cfg) {
            uint8_t *p = cfg;
            if (csize >= 3 && p[0] == 0xef && p[1] == 0xbb && p[2] == 0xbf) p += 3; /* UTF-8 BOM */
            size_t n = 0;
            while (*p && *p != '\n' && *p != '\r' && n + 1 < sizeof cmdline) {
                cmdline[n++] = (*p == '\t') ? ' ' : (char)*p;
                p++;
            }
            cmdline[n] = 0;
            g_bs->free_pool(cfg);
        }
        con_printf("  cmdline: \"%s\"%s\n", cmdline, cfg ? "" : " (no \\kern36.cfg)");
    }
    root->close(root);

    /* ---- graphics, firmware tables ---- */
    struct boot_framebuffer fb;
    setup_framebuffer(&fb);
    struct boot_info tmp_bi;
    memset(&tmp_bi, 0, sizeof tmp_bi);
    find_config_tables(&tmp_bi);

    /* ---- size everything from a preliminary memory map ---- */
    UINTN map_size = 0, map_key = 0, desc_size = 0;
    uint32_t desc_ver = 0;
    st = g_bs->get_memory_map(&map_size, 0, &map_key, &desc_size, &desc_ver);
    if (st != EFI_BUFFER_TOO_SMALL) fatal(st, "GetMemoryMap size query failed");
    if (desc_size < sizeof(EFI_MEMORY_DESCRIPTOR) || desc_size > 4096)
        fatal(EFI_UNSUPPORTED, "bad memory descriptor size %lu", (uint64_t)desc_size);
    /* Slack: our own allocations below (and the pool for this buffer) add descriptors. */
    UINTN map_buf_size = map_size + 64 * desc_size;
    uint8_t *map_buf = pool_alloc(map_buf_size, "memory map");
    map_size = map_buf_size;
    st = g_bs->get_memory_map(&map_size, (EFI_MEMORY_DESCRIPTOR *)map_buf, &map_key, &desc_size, &desc_ver);
    if (EFI_ERROR(st)) fatal(st, "GetMemoryMap failed");
    if (desc_ver != EFI_MEMORY_DESCRIPTOR_VERSION)
        con_printf("  note: memory descriptor version %u (expected 1)\n", desc_ver);

    uint64_t top = 0, usable = 0;
    for (UINTN off = 0; off + desc_size <= map_size; off += desc_size) {
        const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)(map_buf + off);
        uint64_t end = d->physical_start + d->number_of_pages * EFI_PAGE_SIZE;
        if (end > top) top = end;
        if (efi_type_to_boot(d->type, d->attribute) == BOOT_MEM_USABLE)
            usable += d->number_of_pages * EFI_PAGE_SIZE;
    }
    con_printf("  memory map: %lu descriptors (%lu bytes each), %lu MiB usable, top %lx\n",
               (uint64_t)(map_size / desc_size), (uint64_t)desc_size, usable >> 20, top);
    if (fb.phys_addr && fb.phys_addr + fb.size_bytes > top) top = fb.phys_addr + fb.size_bytes;
    if (top < (4ULL << 30)) top = 4ULL << 30;
    /* HHDM occupies PML4 slots 256.., the kernel slot 511. */
    if (top > 255ULL * (1ULL << 39)) fatal(EFI_UNSUPPORTED, "physical address space too large (%lx)", top);

    uint64_t pt_pages = paging_pages_needed(&cpu, top, &k);
    uint64_t pt_pool = alloc_pages(pt_pages, BOOT_MEM_BOOTLOADER, "page tables");
    uint64_t stack = alloc_pages(STACK_SIZE / PAGE_SIZE, BOOT_MEM_BOOTLOADER, "kernel stack");

    uint64_t mmap_cap = 2 * (map_buf_size / desc_size + MAX_ALLOCS + 1) + 16;
    uint64_t handoff_bytes = ALIGN_UP(sizeof(struct boot_info), 64) + CMDLINE_MAX +
                             mmap_cap * sizeof(struct boot_mmap_entry);
    uint64_t handoff = alloc_pages(PAGES(handoff_bytes), BOOT_MEM_BOOTLOADER, "boot_info");
    memset((void *)(uintptr_t)handoff, 0, PAGES(handoff_bytes) * PAGE_SIZE);
    struct boot_info *bi = (struct boot_info *)(uintptr_t)handoff;
    char *bi_cmdline = (char *)(uintptr_t)(handoff + ALIGN_UP(sizeof(struct boot_info), 64));
    struct boot_mmap_entry *bi_mmap = (struct boot_mmap_entry *)(uintptr_t)(handoff +
                                      ALIGN_UP(sizeof(struct boot_info), 64) + CMDLINE_MAX);

    /* ---- page tables ---- */
    uint64_t cr3 = paging_build(&cpu, top, &k, pt_pool, pt_pages);

    /* ---- boot_info (everything but the memory map) ---- */
    bi->magic = BOOTINFO_MAGIC;
    bi->version = BOOTINFO_VERSION;
    bi->flags = 0;
    bi->hhdm_offset = HHDM_OFFSET;
    bi->kernel_phys_base = k.phys_base;
    bi->kernel_virt_base = k.virt_base;
    bi->kernel_size = k.size;
    bi->rsdp_phys = tmp_bi.rsdp_phys;
    bi->smbios_phys = tmp_bi.smbios_phys;
    bi->efi_system_table_phys = (uint64_t)(uintptr_t)g_st;
    bi->fb = fb;
    memcpy(bi_cmdline, cmdline, strlen(cmdline) + 1);
    bi->cmdline = (const char *)(uintptr_t)(HHDM_OFFSET + (uint64_t)(uintptr_t)bi_cmdline);
    bi->mmap = (struct boot_mmap_entry *)(uintptr_t)(HHDM_OFFSET + (uint64_t)(uintptr_t)bi_mmap);

    struct overlay ov[MAX_ALLOCS + 1];
    uint32_t n_ov = 0;
    for (uint32_t i = 0; i < g_nallocs; i++) ov[n_ov++] = g_allocs[i];
    if (fb.phys_addr) {
        ov[n_ov].base = fb.phys_addr;
        ov[n_ov].length = fb.size_bytes;
        ov[n_ov].type = BOOT_MEM_FRAMEBUFFER;
        n_ov++;
    }
    uint64_t stack_top_virt = HHDM_OFFSET + stack + STACK_SIZE;
    uint64_t bi_virt = HHDM_OFFSET + handoff;

    if (has_token(cmdline, "boot.wait")) wait_for_key();
    con_color(EFI_LIGHTGREEN);
    con_printf("Exiting boot services and starting the kernel...\n");
    con_color(EFI_LIGHTGRAY);

    /* ---- ExitBootServices ----
     * The map key must come from the GetMemoryMap call immediately preceding EBS; any
     * firmware activity (timer callbacks, our printing) may change the map and EBS then
     * returns EFI_INVALID_PARAMETER. Retry with a fresh map. Nothing may allocate in
     * between, and after a failed EBS only memory services may be used (UEFI 2.10
     * s7.4.6), so no ConOut output inside this loop. */
    int exited = 0;
    for (int attempt = 0; attempt < 16 && !exited; attempt++) {
        map_size = map_buf_size;
        st = g_bs->get_memory_map(&map_size, (EFI_MEMORY_DESCRIPTOR *)map_buf, &map_key,
                                  &desc_size, &desc_ver);
        if (EFI_ERROR(st)) {
            if (attempt == 0) fatal(st, "final GetMemoryMap failed (buffer %lu bytes)", (uint64_t)map_buf_size);
            break;
        }
        st = g_bs->exit_boot_services(image, map_key);
        if (!EFI_ERROR(st)) exited = 1;
    }
    if (!exited) {
        /* Boot services are in an undefined, possibly half-torn-down state. Try to say so
         * on COM1 (if any) and halt; the user has to power-cycle. */
        early_serial_init();
        early_serial_puts("kern36-boot: ExitBootServices failed, halting\n");
        for (;;) __asm__ volatile("cli; hlt");
    }

    /* ======== no firmware boot services from here on ======== */
    __asm__ volatile("cli");
    early_serial_init();

    bi->mmap_count = mmap_convert(map_buf, map_size, desc_size, ov, n_ov, bi_mmap, mmap_cap);

    if (cpu.nx) wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_NXE);
    write_cr0(read_cr0() | CR0_WP);

    early_serial_puts("kern36-boot: boot services exited, jumping to kernel entry ");
    early_serial_hex(k.entry);
    early_serial_puts("\n");
    boot_jump_to_kernel(cr3, stack_top_virt, k.entry, bi_virt);
}
