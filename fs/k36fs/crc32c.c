/* K36FS - CRC32C (Castagnoli) checksums and the directory name hash.
 *
 * CRC32C, reflected polynomial 0x82F63B78, the same CRC that iSCSI, ext4 and btrfs use. Done
 * in software with "slicing by 4" tables (4 KiB of tables, built at first use) so the library
 * needs no SSE4.2 and works with -mgeneral-regs-only. Convention: kfs_crc32c(crc, ...) takes
 * and returns the *raw* register value; callers start from ~0 and never invert at the end
 * (a stored checksum is simply the register after the data). Seeds chain naturally:
 * seed = crc32c(~0, uuid) and every metadata checksum continues from that seed. */
#include "kfs_internal.h"

#ifndef KFS_KERNEL
int kfs_log_quiet;
#endif

static uint32_t crc_tab[4][256];
static int crc_ready;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
        crc_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++) {
        crc_tab[1][i] = (crc_tab[0][i] >> 8) ^ crc_tab[0][crc_tab[0][i] & 0xFF];
        crc_tab[2][i] = (crc_tab[1][i] >> 8) ^ crc_tab[0][crc_tab[1][i] & 0xFF];
        crc_tab[3][i] = (crc_tab[2][i] >> 8) ^ crc_tab[0][crc_tab[2][i] & 0xFF];
    }
    crc_ready = 1;
}

uint32_t kfs_crc32c(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = data;
    if (!crc_ready) crc_init();
    while (len && ((uintptr_t)p & 3)) { crc = (crc >> 8) ^ crc_tab[0][(crc ^ *p++) & 0xFF]; len--; }
    while (len >= 4) {
        uint32_t w;
        memcpy(&w, p, 4);   /* little-endian load */
        crc ^= w;
        crc = crc_tab[3][crc & 0xFF] ^ crc_tab[2][(crc >> 8) & 0xFF] ^
              crc_tab[1][(crc >> 16) & 0xFF] ^ crc_tab[0][crc >> 24];
        p += 4; len -= 4;
    }
    while (len--) crc = (crc >> 8) ^ crc_tab[0][(crc ^ *p++) & 0xFF];
    return crc;
}

uint32_t kfs_block_csum(uint32_t seed, const void *block) {
    static const uint8_t zero4[4];
    const uint8_t *b = block;
    uint32_t c = kfs_crc32c(seed, b, 4);          /* magic */
    c = kfs_crc32c(c, zero4, 4);                  /* csum field as zero */
    return kfs_crc32c(c, b + 8, KFS_BS - 8);
}

uint32_t kfs_inode_csum(uint32_t seed, uint64_t ino, const struct kfs_dinode *di) {
    static const uint8_t zero4[4];
    const uint8_t *b = (const uint8_t *)di;
    uint32_t c = kfs_crc32c(seed, &ino, 8);       /* the slot's own number */
    c = kfs_crc32c(c, b, offsetof(struct kfs_dinode, csum));
    c = kfs_crc32c(c, zero4, 4);
    return kfs_crc32c(c, b + offsetof(struct kfs_dinode, csum) + 4,
                      KFS_INODE_SIZE - offsetof(struct kfs_dinode, csum) - 4);
}

/* Directory name hash: FNV-1a over the bytes, started from a per-volume seed, then the
 * splitmix64 finaliser for good bit dispersion in the high bits (extendible hashing indexes
 * by the top bits). 62 bits are kept so readdir cookies (hash + 3) stay positive in int64
 * and never collide with the reserved cookies 0, 1, 2. Not cryptographic: an attacker who
 * knows the seed can build colliding names, which costs only directory capacity. */
uint64_t kfs_name_hash(uint64_t seed, const char *name, size_t len) {
    uint64_t h = 0xcbf29ce484222325ull ^ seed;
    for (size_t i = 0; i < len; i++) { h ^= (uint8_t)name[i]; h *= 0x100000001b3ull; }
    h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27; h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return h >> 2;
}
