/* Reference model of a filesystem tree for the K36FS tests: random workload generation,
 * the expected result of each operation, and comparison of a mounted volume with a model
 * state (including the "crash allowance" for in-place data overwrites). Host-only. */
#ifndef MODEL_H
#define MODEL_H
#include <stdint.h>
#include <stddef.h>
#include "k36fs.h"
#include "kfs_disk.h"   /* KFS_FT_* */

#define M_MAXI 1024          /* model inodes */
#define M_NAMELEN 72
#define M_MAXFILE (384u << 10)

struct blob { int ref; uint64_t len; uint8_t data[]; };

struct mfile {
    uint8_t type;            /* 0 free, KFS_FT_REG/DIR/LNK */
    uint32_t nlink;
    uint32_t parent;         /* directories */
    struct blob *b;          /* file contents or symlink target */
    kfs_ino_t fsino;         /* 0 = not known yet (operation in progress) */
    uint32_t uid, gid, perm; /* owner and permission bits (milestone 4) */
    uint64_t atime, mtime;   /* explicitly set times ... */
    uint8_t tset;            /* ... valid while nothing else touched the inode */
};

struct mdent { uint32_t dir, ino; char name[M_NAMELEN]; };

struct mstate {
    struct mfile f[M_MAXI];
    struct mdent *d;
    uint32_t nd, capd;
};

enum mop_kind { OP_CREATE, OP_MKDIR, OP_SYMLINK, OP_LINK, OP_UNLINK, OP_RMDIR, OP_RENAME,
                OP_WRITE, OP_TRUNC, OP_SYNC, OP_REMOUNT,
                OP_CHOWN, OP_CHMOD, OP_UTIMES,  /* milestone 4: ownership, modes, times */
                OP__COUNT };

struct mop {
    enum mop_kind kind;
    uint32_t dir, dir2, ino;        /* model inodes */
    char name[M_NAMELEN], name2[M_NAMELEN];
    uint64_t off, len, size;
    uint64_t id;                    /* data pattern seed; owner of created inodes */
    uint32_t uid, gid, perm;        /* chown / chmod arguments (KFS_ID_KEEP allowed) */
    uint64_t atime, mtime;          /* utimes arguments (KFS_TIME_KEEP allowed) */
    uint32_t new_ino;               /* filled by model_apply for create/mkdir/symlink */
};

/* xorshift64* */
static inline uint64_t rng_next(uint64_t *s) {
    uint64_t x = *s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1Dull;
}
static inline uint64_t rng_below(uint64_t *s, uint64_t n) { return n ? rng_next(s) % n : 0; }

/* Owner the workload gives to inodes created by op id (kfs_set_creds before the create). */
static inline uint32_t op_uid(uint64_t id) { return (uint32_t)((id >> 8) % 4) * 1000u; }
static inline uint32_t op_gid(uint64_t id) { return (uint32_t)((id >> 16) % 3) * 50u; }

static inline uint8_t pattern_byte(uint64_t id, uint64_t off) {
    return (uint8_t)((id * 31u + off * 7u + (off >> 9)) ^ (id >> 3));
}

void mstate_init(struct mstate *s, kfs_ino_t root_fsino);
void mstate_copy(struct mstate *dst, const struct mstate *src);   /* dst must be clean */
void mstate_free(struct mstate *s);
const char *mop_str(const struct mop *op, char *buf, size_t cap);

/* Random operation valid enough to be interesting (may be expected to fail). */
void model_gen(const struct mstate *s, uint64_t *rng, struct mop *op, int allow_remount);
/* Apply to the model; returns the error code the filesystem must return (0 = success). */
int  model_apply(struct mstate *s, struct mop *op);
/* Execute on the filesystem; returns 0 / KFS_E*. Sets *new_fsino for creates. */
int  fs_apply(struct kfs_fs *fs, const struct mstate *before, const struct mop *op, kfs_ino_t *new_fsino);

/* Compare a mounted filesystem with model state s. Later operations (ops[0..nlater)) are
 * those that started after s; their in-place data writes may legitimately be visible
 * (ordered mode does not make overwrites atomic). Returns 0 if equal, else -1 with why. */
int  model_compare(struct kfs_fs *fs, const struct mstate *s, const struct mop *later, size_t nlater,
                   char *why, size_t cap);
/* Marker pattern written over the whole device before mkfs (stale-data detection). */
extern const char stale_marker[16];
#endif
