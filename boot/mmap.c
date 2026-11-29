/* mmap.c - turn the final UEFI memory map into the boot_info map.
 *
 * Runs AFTER ExitBootServices, so it is pure computation on pre-allocated buffers.
 * Strategy: "paint" ranges into the output in increasing priority; each paint first cuts
 * the range out of every existing entry (splitting as needed) and then adds itself, so
 * later paints win. Order: usable RAM, then every other firmware type, then our own
 * overlays (bootloader allocations, kernel image, framebuffer). Finally sort by base and
 * merge touching entries of the same type. Each paint adds at most 2 slots, which is how
 * main.c sizes the output array.
 */
#include "loader.h"

uint32_t efi_type_to_boot(uint32_t t, uint64_t attr) {
    switch (t) {
    case EfiLoaderCode:
    case EfiLoaderData:          /* our own allocations are re-marked by the overlays */
    case EfiBootServicesCode:
    case EfiBootServicesData:
    case EfiConventionalMemory:
        /* "Specific purpose" memory (UEFI 2.8+, e.g. HBM/CXL) is not general RAM. */
        return (attr & EFI_MEMORY_SP) ? BOOT_MEM_RESERVED : BOOT_MEM_USABLE;
    case EfiRuntimeServicesCode:
    case EfiRuntimeServicesData: return BOOT_MEM_EFI_RUNTIME;
    case EfiUnusableMemory:      return BOOT_MEM_BAD;
    case EfiACPIReclaimMemory:   return BOOT_MEM_ACPI_RECLAIM;
    case EfiACPIMemoryNVS:       return BOOT_MEM_ACPI_NVS;
    case EfiMemoryMappedIO:
    case EfiMemoryMappedIOPortSpace: return BOOT_MEM_MMIO;
    case EfiReservedMemoryType:
    case EfiPalCode:
    case EfiPersistentMemory:    /* would need a pmem driver */
    case EfiUnacceptedMemoryType: /* must be accepted (TDX/SEV-SNP) before use */
    default:                     return BOOT_MEM_RESERVED; /* incl. OEM/OS-defined types */
    }
}

static void paint(struct boot_mmap_entry *a, uint64_t *n, uint64_t cap, uint64_t base,
                  uint64_t end, uint32_t type) {
    if (end <= base) return;
    uint64_t cnt = *n;
    for (uint64_t i = 0; i < cnt; i++) {
        uint64_t eb = a[i].base, ee = a[i].base + a[i].length;
        if (a[i].length == 0 || ee <= base || eb >= end) continue;
        if (eb < base && ee > end) {           /* range strictly inside: split in two */
            a[i].length = base - eb;
            if (*n < cap) {
                a[*n].base = end; a[*n].length = ee - end;
                a[*n].type = a[i].type; a[*n].reserved = 0;
                (*n)++;
            }
        } else if (eb < base) {                /* overlaps our start */
            a[i].length = base - eb;
        } else if (ee > end) {                 /* overlaps our end */
            a[i].base = end; a[i].length = ee - end;
        } else {                               /* fully covered */
            a[i].length = 0;
        }
    }
    if (*n < cap) {
        a[*n].base = base; a[*n].length = end - base; a[*n].type = type; a[*n].reserved = 0;
        (*n)++;
    }
}

uint64_t mmap_convert(const uint8_t *efi_map, UINTN map_size, UINTN desc_size,
                      const struct overlay *ov, uint32_t n_ov,
                      struct boot_mmap_entry *out, uint64_t cap) {
    uint64_t n = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (UINTN off = 0; off + desc_size <= map_size; off += desc_size) {
            const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)(efi_map + off);
            uint32_t t = efi_type_to_boot(d->type, d->attribute);
            if ((pass == 0) != (t == BOOT_MEM_USABLE)) continue;
            if (d->number_of_pages == 0 || d->number_of_pages > (UINT64_MAX >> 12)) continue;
            uint64_t b = d->physical_start, e = b + d->number_of_pages * EFI_PAGE_SIZE;
            if (e < b) continue; /* wraps: corrupt descriptor */
            if (t == BOOT_MEM_USABLE) { b = ALIGN_UP(b, PAGE_SIZE); e = ALIGN_DOWN(e, PAGE_SIZE); }
            else { b = ALIGN_DOWN(b, PAGE_SIZE); e = ALIGN_UP(e, PAGE_SIZE); }
            paint(out, &n, cap, b, e, t);
        }
    }
    for (uint32_t i = 0; i < n_ov; i++)
        paint(out, &n, cap, ALIGN_DOWN(ov[i].base, PAGE_SIZE),
              ALIGN_UP(ov[i].base + ov[i].length, PAGE_SIZE), ov[i].type);

    /* Compact away emptied slots. */
    uint64_t m = 0;
    for (uint64_t i = 0; i < n; i++)
        if (out[i].length) out[m++] = out[i];
    /* Insertion sort by base (a few hundred entries at most; no allocator here). */
    for (uint64_t i = 1; i < m; i++) {
        struct boot_mmap_entry x = out[i];
        uint64_t j = i;
        while (j > 0 && out[j - 1].base > x.base) { out[j] = out[j - 1]; j--; }
        out[j] = x;
    }
    /* Merge touching same-type neighbours. */
    uint64_t r = 0;
    for (uint64_t i = 0; i < m; i++) {
        if (r && out[r - 1].type == out[i].type &&
            out[r - 1].base + out[r - 1].length == out[i].base)
            out[r - 1].length += out[i].length;
        else
            out[r++] = out[i];
    }
    return r;
}
