/* k36fs-jdump - show the journal of a K36FS image in human-readable form (lab 7).
 *
 *   k36fs-jdump IMAGE          both journal superblocks, then every log position from the
 *                              tail of the newer one, all the way round the circular log
 *   k36fs-jdump -a IMAGE       ... including empty / unrecognised positions
 *
 * Each record is decoded as it is, with its own sequence number (owner), and checked on its
 * own: is its header checksum right, is it stored at the position it claims, do the image
 * checksums in a descriptor match the images that follow it. Deciding which transactions
 * are COMMITTED is your job (lab7_scan); at the end the tool prints what the reference
 * recovery decides for this image, so you can compare. The image is never modified. */
#include "kfs_internal.h"
#include "memdev.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *img;
static uint64_t nblk;
static uint32_t seed;

static uint8_t *block(uint64_t b) { return img + b * KFS_BS; }

static const char *mname(uint32_t m) {
    switch (m) {
    case KFS_MAGIC_JDESC: return "DESCRIPTOR";
    case KFS_MAGIC_JREVOKE: return "REVOKE";
    case KFS_MAGIC_JCOMMIT: return "COMMIT";
    case KFS_MAGIC_JSUPER: return "JSUPER";
    }
    return NULL;
}

static uint32_t image_csum(uint64_t seq, uint64_t target, const void *im) {
    uint32_t c = kfs_crc32c(seed, &seq, 8);
    c = kfs_crc32c(c, &target, 8);
    return kfs_crc32c(c, im, KFS_BS);
}

int main(int argc, char **argv) {
    int all = 0, i = 1;
    if (argc > 1 && !strcmp(argv[1], "-a")) { all = 1; i = 2; }
    if (i + 1 != argc) { fprintf(stderr, "usage: k36fs-jdump [-a] IMAGE\n"); return 2; }
    FILE *f = fopen(argv[i], "rb");
    if (!f) { perror(argv[i]); return 1; }
    fseek(f, 0, SEEK_END);
    nblk = (uint64_t)ftell(f) / KFS_BS;
    fseek(f, 0, SEEK_SET);
    img = malloc(nblk * KFS_BS);
    if (!img || fread(img, KFS_BS, nblk, f) != nblk) { fprintf(stderr, "cannot read %s\n", argv[i]); return 1; }
    fclose(f);
    const struct kfs_dsuper *s = (const struct kfs_dsuper *)block(0);
    seed = kfs_crc32c(~0u, s->uuid, 16);
    if (s->h.magic != KFS_MAGIC_SUPER) { fprintf(stderr, "%s: no K36FS superblock\n", argv[i]); return 1; }
    uint64_t jsb = s->journal_start, first = jsb + KFS_JSB_COPIES;
    uint32_t len = s->journal_blocks - KFS_JSB_COPIES;
    printf("volume: %llu blocks, journal superblocks at %llu and %llu, log = blocks %llu..%llu "
           "(positions 0..%u), filesystem from block %llu\n\n", (unsigned long long)s->block_count,
           (unsigned long long)jsb, (unsigned long long)jsb + 1, (unsigned long long)first,
           (unsigned long long)(first + len - 1), len - 1, (unsigned long long)s->ag_start);
    uint32_t tail = 0;
    uint64_t best_gen = 0;
    for (int k = 0; k < 2; k++) {
        const struct kfs_djsuper *js = (const struct kfs_djsuper *)block(jsb + (uint64_t)k);
        int ok = js->h.magic == KFS_MAGIC_JSUPER && js->h.blocknr == jsb + (uint64_t)k &&
                 js->h.csum == kfs_block_csum(seed, js) && (js->generation & 1) == (uint64_t)k;
        printf("jsb copy %d (block %llu): %s generation %llu, tail_pos %llu, tail_seq %llu\n", k,
               (unsigned long long)(jsb + (uint64_t)k), ok ? "valid,  " : "INVALID,", (unsigned long long)js->generation,
               (unsigned long long)js->tail_pos, (unsigned long long)js->tail_seq);
        if (ok && js->generation >= best_gen && js->tail_pos < len) { best_gen = js->generation; tail = (uint32_t)js->tail_pos; }
    }
    printf("\nlog, from position %u (the tail of the newer valid copy):\n", tail);
    printf("  pos  block  record      seq  header  details\n");
    uint32_t pos = tail;
    for (uint32_t n = 0; n < len; n++, pos = pos + 1 == len ? 0 : pos + 1) {
        const uint8_t *b = block(first + pos);
        const struct kfs_bhdr *h = (const struct kfs_bhdr *)b;
        const char *name = mname(h->magic);
        if (!name || h->magic == KFS_MAGIC_JSUPER) {
            if (all) printf("  %3u  %5llu  (no record: an image block or unused)\n", pos, (unsigned long long)(first + pos));
            continue;
        }
        int csum_ok = h->csum == kfs_block_csum(seed, b), where_ok = h->blocknr == first + pos;
        printf("  %3u  %5llu  %-10s %4llu  %-6s ", pos, (unsigned long long)(first + pos), name,
               (unsigned long long)h->owner, csum_ok && where_ok ? "ok" : !csum_ok ? "BADSUM" : "MOVED");
        if (h->magic == KFS_MAGIC_JDESC) {
            const struct kfs_djdesc *dsc = (const struct kfs_djdesc *)b;
            uint32_t cnt = dsc->count <= KFS_JDESC_TAGS ? dsc->count : 0;
            printf("%u image(s) follow:", dsc->count);
            uint32_t p = pos;
            for (uint32_t t = 0; t < cnt; t++) {
                p = p + 1 == len ? 0 : p + 1;
                int good = image_csum(h->owner, dsc->tags[t].target, block(first + p)) == dsc->tags[t].csum;
                if (t < 12 || !good) printf(" %llu%s", (unsigned long long)dsc->tags[t].target, good ? "" : "(BAD IMAGE)");
                else if (t == 12) printf(" ...");
            }
            printf("\n");
        } else if (h->magic == KFS_MAGIC_JREVOKE) {
            const struct kfs_djrevoke *rv = (const struct kfs_djrevoke *)b;
            printf("revokes %u block(s):", rv->count);
            for (uint32_t t = 0; t < rv->count && t < KFS_JREVOKE_MAX && t < 16; t++) printf(" %llu", (unsigned long long)rv->blocks[t]);
            printf(rv->count > 16 ? " ...\n" : "\n");
        } else {
            const struct kfs_djcommit *c = (const struct kfs_djcommit *)b;
            printf("closes %u block(s) starting at position %llu, txn_crc %08x\n", c->nblocks,
                   (unsigned long long)c->first_pos, c->txn_crc);
        }
    }
    /* what the reference recovery decides (on a copy in memory) */
    struct memdev m;
    if (memdev_init_from(&m, img, nblk) == 0) {
        char why[8192];
        int r = kfs_journal_replay_only(&m.bd, why, sizeof why);
        printf("\nthe reference recovery on this image:\n%s=> %d transaction(s) replayed\n", why, r);
        memdev_free(&m);
    }
    return 0;
}
