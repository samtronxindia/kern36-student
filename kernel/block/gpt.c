/* Partition table scanning: GPT (UEFI 2.10 spec, chapter 5) behind a protective MBR, with
 * fallback to the backup header at the end of the disk, and legacy MBR (primary + extended/
 * logical partitions). Each partition found is registered as "<disk>pN": GPT entry index + 1,
 * MBR primary slots 1-4, logical partitions from 5 (the Linux numbering).
 * Partitions get block_partition_ops (offset translation in block.c). */
#include <kernel/block.h>
#include <kernel/mm.h>
#include <kernel/printk.h>
#include <kernel/storage.h>
#include <kernel/string.h>

/* ---- CRC32 (IEEE 802.3, reflected, poly 0xEDB88320) as required by UEFI 2.10 §5.3.2. */
static uint32_t crc_table[256];
static int crc_ready;

uint32_t crc32_ieee(uint32_t crc, const void *data, size_t len) {
    if (!crc_ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
        crc_ready = 1;
    }
    const uint8_t *p = data;
    crc = ~crc;
    while (len--) crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* GUIDs are stored "mixed-endian": the first three fields little-endian, the rest as bytes. */
void guid_to_string(const uint8_t g[16], char out[37]) {
    ksnprintf(out, 37, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
              g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12],
              g[13], g[14], g[15]);
}

static const struct { const char *guid, *name; } gpt_types[] = {
    { "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "EFI System" },
    { "0FC63DAF-8483-4772-8E79-3D69D8477DE4", "Linux filesystem" },
    { "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "Microsoft basic data" },
    { "4B333646-5331-4B45-8000-4B45524E3336", "K36FS" },
    { "E3C9E316-0B5C-4DB8-817D-F92DF00215AE", "Microsoft reserved" },
    { "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC", "Windows recovery" },
    { "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F", "Linux swap" },
    { "21686148-6449-6E6F-744E-656564454649", "BIOS boot" },
};

static const char *gpt_type_name(const char *guid) {
    for (size_t i = 0; i < sizeof gpt_types / sizeof gpt_types[0]; i++)
        if (strcmp(gpt_types[i].guid, guid) == 0) return gpt_types[i].name;
    return "unknown type";
}

struct __attribute__((packed)) gpt_header {
    char signature[8];          /* "EFI PART" */
    uint32_t revision;          /* 0x00010000 */
    uint32_t header_size;       /* >= 92, <= logical block size */
    uint32_t header_crc32;      /* over header_size bytes with this field zeroed */
    uint32_t reserved;
    uint64_t my_lba, alternate_lba, first_usable_lba, last_usable_lba;
    uint8_t disk_guid[16];
    uint64_t entries_lba;
    uint32_t num_entries, entry_size, entries_crc32;
};

struct __attribute__((packed)) gpt_entry {
    uint8_t type_guid[16], unique_guid[16];
    uint64_t first_lba, last_lba, attributes;
    uint16_t name[36];          /* UTF-16LE */
};

struct __attribute__((packed)) mbr_entry {
    uint8_t status, chs_first[3], type, chs_last[3];
    uint32_t lba_first, sectors;
};

#define GPT_MAX_ENTRY_BYTES (1u << 20)

static int register_partition(struct block_device *disk, int num, uint64_t start, uint64_t count,
                              const uint8_t *type_guid, const char *label) {
    struct block_device *p = kzalloc(sizeof *p);
    if (!p) return BLK_ENOMEM;
    if (ksnprintf(p->name, sizeof p->name, "%sp%d", disk->name, num) >= (int)sizeof p->name) {
        kprintf("gpt: %s: partition %d: name too long, skipped\n", disk->name, num);
        kfree(p);
        return BLK_EINVAL;
    }
    p->sector_size = disk->sector_size;
    p->sector_count = count;
    p->ops = &block_partition_ops;
    p->ctx = NULL;
    p->parent = disk;
    p->start_lba = start;
    if (type_guid) memcpy(p->part_type_guid, type_guid, 16);
    if (label) strlcpy(p->model, label, sizeof p->model); /* partitions: the GPT name */
    p->read_only = disk->read_only;
    int r = block_register(p);
    if (r) kfree(p);
    return r;
}

/* ---- GPT ---- */

/* Read and validate the header at `lba` and its entry array. On success *entries is a kmalloc'd
 * array (caller frees). `why` gets a short reason on failure. */
static int gpt_load(struct block_device *disk, uint64_t lba, struct gpt_header *out,
                    uint8_t **entries, const char **why) {
    uint32_t ss = disk->sector_size;
    *entries = NULL;
    if (lba == 0 || lba >= disk->sector_count) { *why = "header LBA outside the disk"; return -1; }
    uint8_t *sec = kmalloc(ss);
    if (!sec) { *why = "out of memory"; return -1; }
    if (block_read(disk, lba, 1, sec)) { *why = "read error"; kfree(sec); return -1; }
    struct gpt_header h;
    memcpy(&h, sec, sizeof h);
    int ok = 0;
    if (memcmp(h.signature, "EFI PART", 8) != 0) *why = "no signature";
    else if (h.header_size < 92 || h.header_size > ss) *why = "bad header size";
    else {
        uint32_t want = h.header_crc32;
        memset(sec + 16, 0, 4);
        if (crc32_ieee(0, sec, h.header_size) != want) *why = "header CRC mismatch";
        else if ((h.revision >> 16) != 1) *why = "unsupported revision";
        else if (h.my_lba != lba) *why = "MyLBA does not match its location";
        else if (h.first_usable_lba > h.last_usable_lba || h.last_usable_lba >= disk->sector_count)
            *why = "usable LBA range outside the disk";
        else if (h.entry_size < 128 || (h.entry_size & 7) || h.num_entries == 0 ||
                 (uint64_t)h.num_entries * h.entry_size > GPT_MAX_ENTRY_BYTES)
            *why = "insane partition entry array size";
        else ok = 1;
    }
    kfree(sec);
    if (!ok) return -1;

    uint64_t bytes = (uint64_t)h.num_entries * h.entry_size;
    uint32_t nsec = (uint32_t)((bytes + ss - 1) / ss);
    if (h.entries_lba < 2 || h.entries_lba > disk->sector_count ||
        nsec > disk->sector_count - h.entries_lba) {
        *why = "entry array outside the disk";
        return -1;
    }
    uint8_t *arr = kmalloc((size_t)nsec * ss);
    if (!arr) { *why = "out of memory"; return -1; }
    if (block_read(disk, h.entries_lba, nsec, arr)) { *why = "entry array read error"; kfree(arr); return -1; }
    if (crc32_ieee(0, arr, bytes) != h.entries_crc32) {
        *why = "entry array CRC mismatch";
        kfree(arr);
        return -1;
    }
    *out = h;
    *entries = arr;
    return 0;
}

static int gpt_scan(struct block_device *disk) {
    struct gpt_header h;
    uint8_t *arr;
    const char *why = "";
    uint64_t last = disk->sector_count - 1;

    int primary_ok = gpt_load(disk, 1, &h, &arr, &why) == 0;
    if (!primary_ok) {
        kprintf("gpt: %s: primary GPT header at LBA 1 invalid (%s), trying the backup at LBA %lu\n",
                disk->name, why, (unsigned long)last);
        if (gpt_load(disk, last, &h, &arr, &why) != 0) {
            kprintf("gpt: %s: backup GPT header invalid too (%s): no partitions\n", disk->name, why);
            return 0;
        }
        kprintf("gpt: %s: using the BACKUP GPT (repair the primary with a host tool, e.g. "
                "`sgdisk -e`/gdisk)\n", disk->name);
    } else {
        /* Check the backup too, only to warn: a stale/missing backup is common when an image
         * file was resized after partitioning. */
        struct gpt_header bh;
        uint8_t *barr;
        if (gpt_load(disk, h.alternate_lba, &bh, &barr, &why) == 0) kfree(barr);
        else
            kprintf("gpt: %s: warning: backup GPT at LBA %lu invalid (%s)%s\n", disk->name,
                    (unsigned long)h.alternate_lba, why,
                    h.alternate_lba != last ? "; disk size changed since partitioning?" : "");
    }

    char gs[37];
    guid_to_string(h.disk_guid, gs);
    kprintf("gpt: %s: disk GUID %s, %u entries of %u bytes, usable LBA %lu-%lu\n", disk->name, gs,
            h.num_entries, h.entry_size, (unsigned long)h.first_usable_lba,
            (unsigned long)h.last_usable_lba);

    static const uint8_t zero[16];
    int count = 0;
    for (uint32_t i = 0; i < h.num_entries; i++) {
        struct gpt_entry e;
        memcpy(&e, arr + (size_t)i * h.entry_size, sizeof e);
        if (memcmp(e.type_guid, zero, 16) == 0) continue; /* unused entry */
        guid_to_string(e.type_guid, gs);
        if (e.first_lba > e.last_lba || e.last_lba >= disk->sector_count) {
            kprintf("gpt: %s: entry %u (%s) LBA %lu-%lu is outside the disk, skipped\n", disk->name,
                    i + 1, gs, (unsigned long)e.first_lba, (unsigned long)e.last_lba);
            continue;
        }
        if (e.first_lba < h.first_usable_lba || e.last_lba > h.last_usable_lba)
            kprintf("gpt: %s: warning: entry %u lies outside the usable range\n", disk->name, i + 1);
        char label[37];
        int k = 0;
        for (; k < 36 && e.name[k]; k++)
            label[k] = (e.name[k] >= 0x20 && e.name[k] < 0x7F) ? (char)e.name[k] : '?';
        label[k] = 0;
        kprintf("gpt: %s: p%u: LBA %lu-%lu, type %s (%s), name \"%s\"\n", disk->name, i + 1,
                (unsigned long)e.first_lba, (unsigned long)e.last_lba, gs, gpt_type_name(gs), label);
        if (register_partition(disk, (int)i + 1, e.first_lba, e.last_lba - e.first_lba + 1,
                               e.type_guid, label) == 0)
            count++;
    }
    kfree(arr);
    return count;
}

/* ---- Legacy MBR ---- */

static int mbr_entry_valid(const struct block_device *disk, const struct mbr_entry *e,
                           uint64_t base) {
    if (e->status != 0x00 && e->status != 0x80) return 0;
    if (e->type == 0) return 1; /* empty slot */
    uint64_t start = base + e->lba_first;
    return e->lba_first != 0 && e->sectors != 0 && start < disk->sector_count &&
           e->sectors <= disk->sector_count - start;
}

static int is_extended(uint8_t t) { return t == 0x05 || t == 0x0F || t == 0x85; }

static int mbr_scan(struct block_device *disk, const uint8_t *sec0) {
    struct mbr_entry pe[4];
    memcpy(pe, sec0 + 446, sizeof pe);
    int any = 0;
    for (int i = 0; i < 4; i++) {
        if (!mbr_entry_valid(disk, &pe[i], 0)) {
            /* A FAT/NTFS volume boot record (superfloppy, like our boot image) also ends in
             * 55 AA; its "partition table" bytes are boot code or garbage, so not an MBR. */
            int fat = (sec0[0] == 0xEB || sec0[0] == 0xE9) &&
                      (memcmp(sec0 + 0x36, "FAT", 3) == 0 || memcmp(sec0 + 0x52, "FAT", 3) == 0);
            kprintf("block: %s: no partition table%s\n", disk->name,
                    fat ? " (FAT volume on the whole disk)" : "");
            return 0;
        }
        if (pe[i].type) any = 1;
    }
    if (!any) {
        kprintf("block: %s: MBR with no partitions\n", disk->name);
        return 0;
    }
    int count = 0;
    for (int i = 0; i < 4; i++) {
        if (!pe[i].type) continue;
        kprintf("mbr: %s: p%d: LBA %u+%u, type 0x%02x%s\n", disk->name, i + 1, pe[i].lba_first,
                pe[i].sectors, pe[i].type, pe[i].status == 0x80 ? " (active)" : "");
        if (is_extended(pe[i].type)) continue; /* container only; walked below */
        if (register_partition(disk, i + 1, pe[i].lba_first, pe[i].sectors, NULL, "") == 0) count++;
    }
    /* Extended partition: a chain of EBRs. Entry 0 of each EBR is a logical partition relative
     * to that EBR; entry 1 points at the next EBR relative to the extended partition start. */
    for (int i = 0; i < 4; i++) {
        if (!is_extended(pe[i].type)) continue;
        uint64_t ext = pe[i].lba_first, ebr = ext;
        uint8_t *buf = kmalloc(disk->sector_size);
        if (!buf) break;
        for (int n = 5; n < 5 + 64; n++) { /* bounded: no infinite loops on a cyclic chain */
            if (block_read(disk, ebr, 1, buf) || buf[510] != 0x55 || buf[511] != 0xAA) break;
            struct mbr_entry le[2];
            memcpy(le, buf + 446, sizeof le);
            if (le[0].type && mbr_entry_valid(disk, &le[0], ebr)) {
                kprintf("mbr: %s: p%d: LBA %lu+%u, type 0x%02x (logical)\n", disk->name, n,
                        (unsigned long)(ebr + le[0].lba_first), le[0].sectors, le[0].type);
                if (register_partition(disk, n, ebr + le[0].lba_first, le[0].sectors, NULL, "") == 0)
                    count++;
            }
            if (!is_extended(le[1].type) || !mbr_entry_valid(disk, &le[1], ext)) break;
            ebr = ext + le[1].lba_first;
        }
        kfree(buf);
        break; /* only one extended partition is allowed */
    }
    return count;
}

int block_scan_partitions(struct block_device *disk) {
    if (!disk || disk->parent) return 0; /* no nested partition tables */
    if (disk->sector_count < 3) return 0;
    uint8_t *sec0 = kmalloc(disk->sector_size);
    if (!sec0) return 0;
    int r = 0;
    if (block_read(disk, 0, 1, sec0)) {
        kprintf("block: %s: cannot read LBA 0, partitions not scanned\n", disk->name);
        goto out;
    }
    int has_sig = sec0[510] == 0x55 && sec0[511] == 0xAA;
    int protective = 0;
    if (has_sig) {
        for (int i = 0; i < 4; i++)
            if (sec0[446 + 16 * i + 4] == 0xEE) protective = 1;
    }
    if (protective) {
        r = gpt_scan(disk);
    } else if (has_sig) {
        r = mbr_scan(disk, sec0);
    } else {
        /* No MBR at all. UEFI requires a protective MBR, but look for a GPT anyway (cheap) so a
         * disk whose LBA 0 was wiped is still usable. */
        struct gpt_header h;
        uint8_t *arr;
        const char *why;
        if (gpt_load(disk, 1, &h, &arr, &why) == 0) {
            kfree(arr);
            kprintf("gpt: %s: warning: GPT without a protective MBR\n", disk->name);
            r = gpt_scan(disk);
        } else {
            kprintf("block: %s: no partition table\n", disk->name);
        }
    }
out:
    kfree(sec0);
    if (r) kprintf("block: %s: %d partition(s)\n", disk->name, r);
    return r;
}
