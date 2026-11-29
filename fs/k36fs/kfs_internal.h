/* K36FS - internal interfaces shared by the library sources (and by host tools/tests that
 * want to look inside: fsck, k36fs-debug, the crash harness). Not part of the public API. */
#ifndef KFS_INTERNAL_H
#define KFS_INTERNAL_H
#include "k36fs.h"
#include "kfs_port.h"
#include "kfs_disk.h"

#define KFS_BS 4096u

/* ---------------- CRC32C (crc32c.c) ---------------- */
uint32_t kfs_crc32c(uint32_t crc, const void *data, size_t len);
/* Checksum of a 4096-byte block whose header csum field (bytes 4..7) counts as zero. */
uint32_t kfs_block_csum(uint32_t seed, const void *block);
uint32_t kfs_inode_csum(uint32_t seed, uint64_t ino, const struct kfs_dinode *di);
uint64_t kfs_name_hash(uint64_t seed, const char *name, size_t len);

/* ---------------- intrusive doubly linked list ---------------- */
struct kfs_link { struct kfs_link *prev, *next; };
static inline void kfs_list_init(struct kfs_link *h) { h->prev = h->next = h; }
static inline int kfs_list_empty(const struct kfs_link *h) { return h->next == h; }
static inline int kfs_linked(const struct kfs_link *l) { return l->next != 0; }
static inline void kfs_list_add_tail(struct kfs_link *h, struct kfs_link *l) {
    l->prev = h->prev; l->next = h; h->prev->next = l; h->prev = l;
}
static inline void kfs_list_del(struct kfs_link *l) {
    l->prev->next = l->next; l->next->prev = l->prev; l->prev = l->next = 0;
}
#define kfs_container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))

/* ---------------- metadata block cache (cache.c) ---------------- */
enum kfs_btype {
    KFS_BT_RAW = 0,     /* no verification */
    KFS_BT_SUPER, KFS_BT_AGHDR, KFS_BT_BBITMAP, KFS_BT_IBITMAP, KFS_BT_ITABLE,
    KFS_BT_EXTENT, KFS_BT_DIRHDR, KFS_BT_DIRIDX, KFS_BT_DIRLEAF, KFS_BT_SYMLINK,
    KFS_BT_JSUPER, KFS_BT__COUNT
};
#define KFS_OWNER_ANY UINT64_MAX

#define KFS_B_VALID    0x01u  /* data holds the block contents */
#define KFS_B_VERIFIED 0x02u  /* checksum verified (or created by us); type/owner fixed */
#define KFS_B_DIRTY    0x04u  /* modified by the running transaction */
#define KFS_B_CKPT     0x08u  /* committed to the journal, home location not yet written */
#define KFS_B_REPLAY   0x10u  /* read-only mount: journal image kept in memory only */
#define KFS_B_INUNDO   0x20u  /* has an undo copy in the current handle */

struct kfs_buf {
    uint64_t blk;
    uint8_t *data;
    uint32_t flags;
    uint16_t type;        /* enum kfs_btype once verified */
    uint16_t refcnt;
    uint16_t islot_ok;    /* itable: bit i = inode slot i verified */
    uint16_t islot_mod;   /* itable: bit i = slot modified, checksum recomputed at commit */
    struct kfs_buf *hnext;            /* hash chain */
    struct kfs_link lru, txn, ckpt, undo_l;
    /* undo state saved when the current handle first touched the buffer */
    uint8_t *undo;
    uint32_t undo_flags;
    uint16_t undo_type, undo_islot_ok, undo_islot_mod;
};

struct kfs_cache {
    struct kfs_buf **hash;
    uint32_t hash_size;      /* power of two */
    uint32_t nbufs, max_bufs;
    struct kfs_link lru;     /* all buffers, least recently used first */
};

/* ---------------- journal state (journal.c) ---------------- */
struct kfs_journal {
    uint64_t jsb_blk;        /* journal superblock slot 0 (slot 1 follows) */
    uint64_t jsb_gen;        /* generation of the newest journal superblock copy */
    uint64_t log_first;      /* absolute block of log position 0 */
    uint32_t log_len;
    uint32_t head;           /* next log position to write */
    uint32_t tail;           /* oldest live position */
    uint32_t used;           /* blocks between tail and head */
    uint64_t next_seq;       /* sequence of the running transaction */
    uint64_t tail_seq;
    uint32_t max_txn;        /* cap on blocks journalled per transaction */
    /* running transaction */
    struct kfs_link txn_bufs;
    uint32_t txn_nbufs;
    uint64_t *revokes; uint32_t nrevokes, cap_revokes;
    uint32_t txn_handles;
    uint32_t commit_every;   /* commit after this many handles (0 = only when full/sync) */
    /* checkpoint list: committed buffers whose home location is stale */
    struct kfs_link ckpt_bufs;
    uint32_t nckpt;
    /* current handle */
    int in_handle;
    uint32_t h_credits, h_touched;
    uint32_t h_revokes0;
    struct kfs_link h_undo;
    /* statistics */
    uint64_t replayed_txns;
    int replayed_sb;         /* recovery replayed an image of block 0 (the superblock) */
    uint64_t commits, checkpoints;
    uint8_t *scratch;        /* 4096-byte buffer for descriptor/commit blocks */
};

/* Blocks freed by the running transaction must not be reused until it commits: a crash before
 * the commit would bring back the old owner, now pointing at someone else's data. */
struct kfs_pending { uint64_t start; uint32_t len; };

struct kfs_fs {
    struct kfs_blockdev *dev;
    unsigned mflags;
    int rdonly;
    int error;               /* sticky fatal error (I/O failure during commit/checkpoint) */
    uint8_t uuid[16];
    uint32_t csum_seed;
    uint64_t hash_seed;
    /* geometry (copied from the superblock at mount) */
    uint64_t block_count, ag_start, journal_start, inode_count, backup_sb;
    uint32_t journal_blocks, ag_count, ag_blocks, last_ag_blocks, ipg, itable_blocks;
    uint32_t version;
    /* allocator hints, kept in step with the AG headers */
    uint32_t *ag_free_blocks, *ag_free_inodes, *ag_dirs;
    uint64_t **ag_pending;   /* per AG: lazily allocated "freed in running txn" bitmap */
    struct kfs_pending *h_freed; uint32_t h_nfreed, h_cap_freed;  /* this handle (for abort) */
    uint32_t dir_rotor;
    struct kfs_cache cache;
    struct kfs_journal j;
    uint8_t *bounce;         /* 4096-byte data bounce buffer */
    uint64_t (*clock)(void);
    int dirty_mounted;       /* superblock state was MOUNTED when we found it */
    struct kfs_hold { kfs_ino_t ino; uint32_t count; } *holds;   /* kfs_inode_hold() */
    uint32_t nholds, cap_holds;
    /* Owner given to inodes created from now on (kfs_set_creds; milestone 4). */
    uint32_t cr_uid, cr_gid;
};

/* Tracing hooks (docs/observe-iosync.md). In the kernel build they call the glue
 * (kernel/fs/k36fs_glue.c) behind one flag test; on the host (mkfs, fsck, the tests, the lab
 * tools) they compile to nothing, so the library behaves identically there. The KFS_TJ_*
 * numbers are K36TR_J_* of user/include/k36_trace.h (a _Static_assert in the glue checks). */
enum { KFS_TJ_BEGIN = 1, KFS_TJ_BLOCK, KFS_TJ_REVOKE, KFS_TJ_COMMIT_START, KFS_TJ_LOG_BODY,
       KFS_TJ_COMMIT_RECORD, KFS_TJ_COMMIT_DONE, KFS_TJ_CKPT_BEGIN, KFS_TJ_CKPT_HOME,
       KFS_TJ_CKPT_END };
enum { KFS_TF_MOUNT = 1, KFS_TF_UNMOUNT, KFS_TF_SYNC };
#ifdef KFS_KERNEL
#include <kernel/trace.h>
void kfs_trace_journal(const struct kfs_blockdev *dev, int op, uint64_t seq, uint64_t a,
                       uint64_t b, uint64_t jfirst, uint32_t jlen, uint32_t nblocks,
                       uint32_t nrevokes);
void kfs_trace_fs(const struct kfs_blockdev *dev, int op, uint64_t a, uint64_t b);
#define KFS_TRACE_J(fs, op, seq, a, b, nb, nr) \
    do { if (__builtin_expect(trace_on, 0)) \
             kfs_trace_journal((fs)->dev, (op), (seq), (a), (b), (fs)->j.log_first, \
                               (fs)->j.log_len, (nb), (nr)); } while (0)
#define KFS_TRACE_F(fs, op, a, b) \
    do { if (__builtin_expect(trace_on, 0)) kfs_trace_fs((fs)->dev, (op), (a), (b)); } while (0)
#else
#define KFS_TRACE_J(fs, op, seq, a, b, nb, nr) ((void)0)
#define KFS_TRACE_F(fs, op, a, b) ((void)0)
#endif

/* cache.c */
int  kfs_cache_init(struct kfs_fs *fs, uint32_t max_bufs);
void kfs_cache_destroy(struct kfs_fs *fs);
int  kfs_bread(struct kfs_fs *fs, uint64_t blk, int type, uint64_t owner, struct kfs_buf **out);
/* Fresh metadata block (just allocated): zeroed, header filled, joined to the handle. */
int  kfs_bnew(struct kfs_fs *fs, uint64_t blk, int type, uint64_t owner, struct kfs_buf **out);
void kfs_brelse(struct kfs_fs *fs, struct kfs_buf *b);
struct kfs_buf *kfs_bpeek(struct kfs_fs *fs, uint64_t blk);   /* no I/O, no ref */
int  kfs_bforget(struct kfs_fs *fs, uint64_t blk);            /* block freed: drop contents */
int  kfs_bverify(struct kfs_fs *fs, uint64_t blk, const uint8_t *data, int type, uint64_t owner);
uint32_t kfs_btype_magic(int type);
void kfs_cache_shrink(struct kfs_fs *fs);
int  kfs_cache_pressure(struct kfs_fs *fs);
struct kfs_buf *kfs_cache_insert_replay(struct kfs_fs *fs, uint64_t blk, const void *data);

/* journal.c */
int  kfs_tx_begin(struct kfs_fs *fs, uint32_t credits);
int  kfs_tx_dirty(struct kfs_fs *fs, struct kfs_buf *b);   /* call BEFORE modifying b */
int  kfs_tx_end(struct kfs_fs *fs, int err);               /* err != 0 rolls the handle back */
int  kfs_tx_revoke(struct kfs_fs *fs, uint64_t blk);
int  kfs_commit(struct kfs_fs *fs);
int  kfs_checkpoint(struct kfs_fs *fs);
int  kfs_journal_load(struct kfs_fs *fs);                  /* read jsb + recovery */
/* lab 7 (journal_recover.c): recovery alone, optionally describing the scan into why[] */
int  kfs_journal_replay_only(struct kfs_blockdev *dev, char *why, size_t why_cap);
int  kfs_journal_load_jsb_only(struct kfs_fs *fs);
extern void (*kfs_replay_trace)(uint64_t seq, uint64_t target, uint64_t revoked_by, uint32_t pos);
int  kfs_jsb_write(struct kfs_fs *fs);                     /* journal.c: write the next jsb generation */
int  kfs_journal_reset(struct kfs_fs *fs, struct kfs_blockdev *dev, uint64_t jstart,
                       uint32_t jblocks, uint32_t seed, uint64_t first_seq); /* format */
void kfs_journal_destroy(struct kfs_fs *fs);
uint32_t kfs_handle_room(struct kfs_fs *fs);               /* credits left in this handle */
/* Recovery scan, also used by fsck/debug: walks committed transactions from the tail.
 * cb may be NULL. Returns the number of complete transactions or <0. */
struct kfs_jscan_txn { uint64_t seq; uint32_t pos, nblocks; };
int  kfs_journal_scan(struct kfs_fs *fs, struct kfs_jscan_txn **txns, uint32_t *ntxns,
                      uint32_t *end_pos, uint64_t *end_seq, char *why, size_t why_cap);

/* alloc.c */
int  kfs_ag_load(struct kfs_fs *fs);
int  kfs_balloc(struct kfs_fs *fs, uint64_t goal, uint32_t want, uint64_t *start, uint32_t *got);
int  kfs_bfree(struct kfs_fs *fs, uint64_t start, uint64_t len, int meta);
int  kfs_ialloc(struct kfs_fs *fs, kfs_ino_t parent, int is_dir, kfs_ino_t *out);
int  kfs_ifree(struct kfs_fs *fs, kfs_ino_t ino, int was_dir);
void kfs_pending_clear(struct kfs_fs *fs);   /* running txn committed */
void kfs_pending_abort(struct kfs_fs *fs);   /* handle aborted: forget its frees */
void kfs_pending_handle_done(struct kfs_fs *fs);
int  kfs_ag_of(struct kfs_fs *fs, uint64_t blk, uint32_t *ag);
uint64_t kfs_ag_base(struct kfs_fs *fs, uint32_t ag);
uint32_t kfs_ag_size(struct kfs_fs *fs, uint32_t ag);
uint64_t kfs_ag_first_data(struct kfs_fs *fs, uint32_t ag);
int  kfs_count_free(struct kfs_fs *fs, uint64_t *fblocks, uint64_t *finodes);
static inline int kfs_bit_test(const uint8_t *bm, uint32_t i) { return (bm[i >> 3] >> (i & 7)) & 1; }
static inline void kfs_bit_set(uint8_t *bm, uint32_t i) { bm[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static inline void kfs_bit_clr(uint8_t *bm, uint32_t i) { bm[i >> 3] &= (uint8_t)~(1u << (i & 7)); }

/* inode.c: inode access and the extent tree */
struct kfs_iref { kfs_ino_t ino; struct kfs_buf *b; struct kfs_dinode *di; };
int  kfs_iget(struct kfs_fs *fs, kfs_ino_t ino, struct kfs_iref *r);
void kfs_iput(struct kfs_fs *fs, struct kfs_iref *r);
int  kfs_idirty(struct kfs_fs *fs, struct kfs_iref *r);     /* before modifying r->di */
int  kfs_inode_init(struct kfs_fs *fs, kfs_ino_t ino, uint32_t mode, struct kfs_iref *r);
uint64_t kfs_now(struct kfs_fs *fs);
int  kfs_xroot_valid(const struct kfs_dinode *di);
/* Map lblk: *pblk = 0 for a hole. *run = blocks contiguous from lblk (mapped or hole). */
int  kfs_xmap(struct kfs_fs *fs, struct kfs_iref *ir, uint64_t lblk, uint64_t *pblk, uint64_t *run);
int  kfs_xinsert(struct kfs_fs *fs, struct kfs_iref *ir, uint32_t lblk, uint64_t pblk, uint32_t len);
/* Remove all mappings >= from (freeing blocks), at most budget extents. *more = 1 if not done. */
int  kfs_xtrim(struct kfs_fs *fs, struct kfs_iref *ir, uint64_t from, uint32_t budget, int *more);
/* Visit every extent (for fsck/debug): cb(ctx, lblk, pblk, len) for leaves, ncb for nodes. */
int  kfs_xwalk(struct kfs_fs *fs, struct kfs_iref *ir,
               int (*leaf_cb)(void *ctx, uint64_t lblk, uint64_t pblk, uint32_t len),
               int (*node_cb)(void *ctx, uint64_t blk, uint32_t depth), void *ctx);
/* Allocate a fresh block for logical block lblk of ir and map it (metadata or data). */
int  kfs_alloc_map(struct kfs_fs *fs, struct kfs_iref *ir, uint32_t lblk, uint32_t want,
                   uint64_t *pblk, uint32_t *got);

/* file.c */
int  kfs_orphan_add(struct kfs_fs *fs, struct kfs_iref *ir);
int  kfs_orphan_remove(struct kfs_fs *fs, struct kfs_iref *ir);
int  kfs_evict(struct kfs_fs *fs, kfs_ino_t ino);           /* nlink reached 0: free all */
int  kfs_process_orphans(struct kfs_fs *fs);
int  kfs_zero_tail(struct kfs_fs *fs, struct kfs_iref *ir, uint64_t new_size);

/* dir.c */
uint8_t kfs_mode_ftype(uint32_t mode);
int  kfs_dir_init(struct kfs_fs *fs, struct kfs_iref *dir);
int  kfs_dir_lookup(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len,
                    kfs_ino_t *ino, uint8_t *ftype);
int  kfs_dir_add(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len,
                 kfs_ino_t ino, uint8_t ftype);
int  kfs_dir_remove(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len);
int  kfs_dir_retarget(struct kfs_fs *fs, struct kfs_iref *dir, const char *name, size_t len,
                      kfs_ino_t ino, uint8_t ftype);
int  kfs_dir_nentries(struct kfs_fs *fs, struct kfs_iref *dir, uint64_t *n);
/* Smallest entry with hash >= h. Returns 1 found, 0 none. */
struct kfs_dentry_out { kfs_ino_t ino; uint64_t hash; uint8_t ftype; uint8_t name_len; char name[256]; };
int  kfs_dir_next(struct kfs_fs *fs, struct kfs_iref *dir, uint64_t h, struct kfs_dentry_out *out);
int  kfs_dir_map(struct kfs_fs *fs, struct kfs_iref *dir, uint64_t lblk, uint64_t *pblk);
int  kfs_dir_index_get(struct kfs_fs *fs, struct kfs_iref *dir, struct kfs_buf *hb,
                       uint32_t slot, uint32_t *leaf);

/* super.c */
int  kfs_sb_get(struct kfs_fs *fs, struct kfs_buf **out);
int  kfs_dev_read(struct kfs_fs *fs, uint64_t blk, uint32_t n, void *buf);
int  kfs_dev_write(struct kfs_fs *fs, uint64_t blk, uint32_t n, const void *buf);
int  kfs_dev_flush(struct kfs_fs *fs);
int  kfs_check_name(const char *name, size_t *len);
int  kfs_release_all_holds(struct kfs_fs *fs);
#define KFS_LINK_MAX 65000u
#define KFS_SYMLINK_MAX 4000u

/* Credits (journal blocks a handle may dirty). Generous upper bounds; see docs/k36fs.md. */
#define KFS_CREDITS_NS    192u   /* create/mkdir/link/unlink/rename */
#define KFS_CREDITS_DATA  96u    /* one write/truncate chunk */
#define KFS_CREDITS_MIN_JOURNAL 512u
#endif
