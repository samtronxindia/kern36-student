/* K36FS - on-disk format (version 1).
 *
 * Every structure here is little-endian, packed by construction (natural alignment, explicit
 * padding) and checked with static asserts. docs/k36fs.md has the same layouts with field
 * offsets and diagrams; keep the two in sync.
 *
 * Volume layout (block = 4096 bytes):
 *
 *   0                 superblock (primary)
 *   1, 2              journal superblock, two copies written alternately
 *   3 .. J            journal log (circular)
 *   J+1 ..            allocation group 0, 1, ... (each: header, block bitmap, inode bitmap,
 *                     inode table, data blocks)
 *   N-1               backup superblock
 */
#ifndef KFS_DISK_H
#define KFS_DISK_H
#include <stdint.h>

#define KFS_FOURCC(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | \
                                ((uint32_t)(d) << 24))
#define KFS_MAGIC_SUPER   KFS_FOURCC('K', 'F', 'S', 'B')  /* superblock (primary and backup) */
#define KFS_MAGIC_AGHDR   KFS_FOURCC('K', 'F', 'A', 'G')  /* allocation group header */
#define KFS_MAGIC_BBITMAP KFS_FOURCC('K', 'F', 'B', 'B')  /* block bitmap */
#define KFS_MAGIC_IBITMAP KFS_FOURCC('K', 'F', 'I', 'B')  /* inode bitmap */
#define KFS_MAGIC_EXTENT  KFS_FOURCC('K', 'F', 'E', 'X')  /* extent tree node block */
#define KFS_MAGIC_DIRHDR  KFS_FOURCC('K', 'F', 'D', 'H')  /* directory header (logical block 0) */
#define KFS_MAGIC_DIRIDX  KFS_FOURCC('K', 'F', 'D', 'I')  /* external directory index block */
#define KFS_MAGIC_DIRLEAF KFS_FOURCC('K', 'F', 'D', 'L')  /* directory leaf (entries) */
#define KFS_MAGIC_SYMLINK KFS_FOURCC('K', 'F', 'S', 'L')  /* long symlink target block */
#define KFS_MAGIC_JSUPER  KFS_FOURCC('K', 'F', 'J', 'S')  /* journal superblock */
#define KFS_MAGIC_JDESC   KFS_FOURCC('K', 'F', 'J', 'D')  /* journal descriptor */
#define KFS_MAGIC_JREVOKE KFS_FOURCC('K', 'F', 'J', 'R')  /* journal revoke record */
#define KFS_MAGIC_JCOMMIT KFS_FOURCC('K', 'F', 'J', 'C')  /* journal commit record */

#define KFS_VERSION 1u

/* Feature flags. A kernel that does not know an INCOMPAT bit must refuse to mount; an unknown
 * RO_COMPAT bit allows read-only mounts; unknown COMPAT bits are ignored. */
#define KFS_FEAT_COMPAT_BACKUP_SB    0x1u  /* backup superblock in the last block */
#define KFS_FEAT_INCOMPAT_JOURNAL    0x1u  /* physical-block journal (always set in v1) */
#define KFS_FEAT_INCOMPAT_EXTENTS    0x2u  /* extent-mapped files (always set in v1) */
#define KFS_FEAT_INCOMPAT_HASHDIR    0x4u  /* extendible-hash directories (always set in v1) */
#define KFS_FEAT_INCOMPAT_INLINE_SYM 0x8u  /* short symlinks inside the inode */
#define KFS_FEAT_RO_COMPAT_HUGE_DIR  0x1u  /* reserved: directories beyond global depth 15 */
#define KFS_FEAT_COMPAT_SUPP    (KFS_FEAT_COMPAT_BACKUP_SB)
#define KFS_FEAT_INCOMPAT_SUPP  (KFS_FEAT_INCOMPAT_JOURNAL | KFS_FEAT_INCOMPAT_EXTENTS | \
                                 KFS_FEAT_INCOMPAT_HASHDIR | KFS_FEAT_INCOMPAT_INLINE_SYM)
#define KFS_FEAT_RO_COMPAT_SUPP 0u

/* Common 32-byte header at the start of every self-describing metadata block. The checksum
 * is CRC32C over the whole 4096-byte block with the csum field taken as zero, seeded with the
 * CRC32C of the volume UUID. blocknr and owner are inside the checksummed area, so a block
 * written to the wrong place, or a block of another file, fails verification. */
struct kfs_bhdr {
    uint32_t magic;
    uint32_t csum;
    uint64_t blocknr;  /* where this block lives */
    uint64_t owner;    /* inode number, AG index, or journal sequence; 0 if global */
    uint64_t seq;      /* journal sequence of the transaction that last wrote it (debug aid) */
};
_Static_assert(sizeof(struct kfs_bhdr) == 32, "bhdr size");

#define KFS_SB_STATE_CLEAN   1u   /* unmounted cleanly */
#define KFS_SB_STATE_MOUNTED 2u   /* mounted read-write (or crashed while mounted) */

/* Superblock: block 0, backup copy in the last block. Only the first 512 bytes are used; the
 * rest of the block is zero and covered by the checksum. Journalled like other metadata
 * (it holds the orphan list head). */
struct kfs_dsuper {
    struct kfs_bhdr h;          /* 0x000 */
    uint32_t version;           /* 0x020 KFS_VERSION */
    uint32_t block_size;        /* 0x024 4096 */
    uint64_t block_count;       /* 0x028 blocks in the volume, including the backup SB */
    uint32_t feat_compat;       /* 0x030 */
    uint32_t feat_ro_compat;    /* 0x034 */
    uint32_t feat_incompat;     /* 0x038 */
    uint32_t state;             /* 0x03C KFS_SB_STATE_* */
    uint8_t  uuid[16];          /* 0x040 */
    char     label[32];         /* 0x050 NUL-padded */
    uint64_t journal_start;     /* 0x070 block of the journal superblock */
    uint32_t journal_blocks;    /* 0x078 including the journal superblock */
    uint32_t ag_count;          /* 0x07C */
    uint64_t ag_start;          /* 0x080 first block of AG 0 */
    uint32_t ag_blocks;         /* 0x088 blocks per AG (the last AG may be shorter) */
    uint32_t inodes_per_ag;     /* 0x08C multiple of 16, <= KFS_BITMAP_BITS */
    uint32_t last_ag_blocks;    /* 0x090 size of the last AG */
    uint32_t itable_blocks;     /* 0x094 inode table blocks per AG */
    uint64_t inode_count;       /* 0x098 ag_count * inodes_per_ag */
    uint64_t free_blocks;       /* 0x0A0 summary, exact when state == CLEAN */
    uint64_t free_inodes;       /* 0x0A8 summary, exact when state == CLEAN */
    uint64_t orphan_head;       /* 0x0B0 first inode on the orphan list, 0 = empty */
    uint64_t hash_seed;         /* 0x0B8 seed of the directory name hash */
    uint64_t mkfs_time_ns;      /* 0x0C0 */
    uint64_t mount_time_ns;     /* 0x0C8 */
    uint64_t write_time_ns;     /* 0x0D0 */
    uint32_t mount_count;       /* 0x0D8 */
    uint32_t reserved0;         /* 0x0DC */
    uint64_t backup_sb_block;   /* 0x0E0 */
    uint64_t root_ino;          /* 0x0E8 always 1 */
    uint8_t  reserved[0x200 - 0xF0];
};
_Static_assert(sizeof(struct kfs_dsuper) == 512, "superblock size");

/* Bitmaps carry a header too, so one bitmap block covers 4064 * 8 = 32512 blocks/inodes. */
#define KFS_BITMAP_BYTES (4096u - 32u)
#define KFS_BITMAP_BITS  (KFS_BITMAP_BYTES * 8u)   /* 32512 */
#define KFS_BITMAP_WORDS (KFS_BITMAP_BYTES / 8u)   /* 508 */
#define KFS_AG_META_BLOCKS 3u                      /* header + block bitmap + inode bitmap */

/* Allocation group header: first block of each AG. */
struct kfs_dag {
    struct kfs_bhdr h;          /* 0x00, owner = AG index */
    uint32_t ag_index;          /* 0x20 */
    uint32_t ag_blocks;         /* 0x24 blocks in this AG */
    uint32_t free_blocks;       /* 0x28 */
    uint32_t free_inodes;       /* 0x2C */
    uint32_t used_dirs;         /* 0x30 */
    uint32_t itable_blocks;     /* 0x34 */
    uint64_t block_bitmap;      /* 0x38 absolute block numbers */
    uint64_t inode_bitmap;      /* 0x40 */
    uint64_t inode_table;       /* 0x48 */
    uint64_t first_data;        /* 0x50 */
    uint8_t  reserved[0x80 - 0x58];
};
_Static_assert(sizeof(struct kfs_dag) == 128, "ag header size");

/* ----- Inodes ----- */
#define KFS_INODE_SIZE 256u
#define KFS_INODES_PER_BLOCK (4096u / KFS_INODE_SIZE)   /* 16 */
#define KFS_IFL_INLINE   0x0001u  /* data[] holds the symlink target, not an extent root */
#define KFS_IFL_ORPHAN   0x0002u  /* on the orphan list */
#define KFS_IFL_KNOWN    (KFS_IFL_INLINE | KFS_IFL_ORPHAN)

struct kfs_dinode {
    uint16_t mode;              /* 0x00 type + permissions */
    uint16_t iflags;            /* 0x02 KFS_IFL_* */
    uint32_t nlink;             /* 0x04 */
    uint32_t uid;               /* 0x08 */
    uint32_t gid;               /* 0x0C */
    uint64_t size;              /* 0x10 bytes */
    uint64_t blocks;            /* 0x18 blocks allocated: data + extent nodes */
    uint64_t atime_ns;          /* 0x20 */
    uint64_t mtime_ns;          /* 0x28 */
    uint64_t ctime_ns;          /* 0x30 */
    uint64_t crtime_ns;         /* 0x38 */
    uint64_t ino;               /* 0x40 own number (misplacement check) */
    uint32_t generation;        /* 0x48 bumped each time the slot is reused */
    uint32_t csum;              /* 0x4C CRC32C(seed, ino, inode with csum = 0) */
    uint64_t orphan_next;       /* 0x50 next inode on the orphan list */
    uint64_t parent;            /* 0x58 directories: parent directory ("..") */
    uint64_t version;           /* 0x60 change counter */
    uint8_t  reserved[0x80 - 0x68];
    uint8_t  data[128];         /* 0x80 extent root or inline symlink target */
};
_Static_assert(sizeof(struct kfs_dinode) == KFS_INODE_SIZE, "inode size");
#define KFS_INLINE_MAX 128u     /* longest symlink stored inline */

/* ----- Extent tree ----- */
#define KFS_XMAGIC 0xE7E7u
struct kfs_xhdr {
    uint16_t magic;             /* KFS_XMAGIC */
    uint16_t count;             /* entries in use */
    uint16_t max;               /* capacity: 7 in the inode, 253 in a block */
    uint16_t depth;             /* 0 = leaf (entries are extents), >0 = index */
    uint32_t reserved0;
    uint32_t reserved1;
};
_Static_assert(sizeof(struct kfs_xhdr) == 16, "xhdr size");

#define KFS_XLEN_UNWRITTEN 0x80000000u   /* reserved: preallocated, reads as zero */
#define KFS_XLEN_MAX       0x7FFFFFFFu
struct kfs_xent {                /* leaf entry */
    uint32_t lblk;               /* first logical block */
    uint32_t len;                /* number of blocks (bit 31 reserved) */
    uint64_t pblk;               /* first physical block */
};
struct kfs_xidx {                /* index entry */
    uint32_t lblk;               /* smallest logical block in the subtree (entry 0: any) */
    uint32_t reserved;
    uint64_t child;              /* block of the child node */
};
_Static_assert(sizeof(struct kfs_xent) == 16 && sizeof(struct kfs_xidx) == 16, "xent size");
#define KFS_XROOT_MAX  7u        /* (128 - 16) / 16 */
#define KFS_XNODE_MAX  253u      /* (4096 - 32 - 16) / 16 */
#define KFS_XMAXDEPTH  5u
/* Logical block numbers are 32-bit: files up to 2^32 blocks = 16 TiB. */
#define KFS_MAX_LBLK   0xFFFFFFFFull
#define KFS_MAX_FILE_SIZE ((KFS_MAX_LBLK + 1) * 4096ull)

/* ----- Directories (extendible hashing) -----
 * Logical block 0: header with the global depth and (up to depth 9) the index inline.
 * Logical blocks 1..nleaves: leaves. Index blocks for depth > 9 live in a sparse region
 * starting at logical block KFS_DIR_INDEX_BASE. A name's 62-bit hash selects index slot
 * hash >> (62 - global_depth), which names the leaf. */
#define KFS_HASH_BITS 62u
#define KFS_DIR_INLINE_DEPTH 9u
#define KFS_DIR_INLINE_SLOTS (1u << KFS_DIR_INLINE_DEPTH)   /* 512 */
#define KFS_DIR_MAX_DEPTH 15u
#define KFS_DIR_INDEX_BASE 0x40000000u
#define KFS_DIR_IDX_PER_BLOCK 1016u                          /* (4096 - 32) / 4 */
#define KFS_DIR_MAX_LEAVES (1u << KFS_DIR_MAX_DEPTH)

struct kfs_ddirhdr {
    struct kfs_bhdr h;           /* 0x00, owner = directory inode */
    uint32_t global_depth;       /* 0x20 */
    uint32_t nleaves;            /* 0x24 leaves are logical blocks 1..nleaves */
    uint64_t nentries;           /* 0x28 entries, excluding "." and ".." */
    uint8_t  reserved[0x40 - 0x30];
    uint32_t index[KFS_DIR_INLINE_SLOTS];  /* 0x40 used while global_depth <= 9 */
};
_Static_assert(sizeof(struct kfs_ddirhdr) == 0x40 + 4 * 512, "dir header size");

struct kfs_ddirleaf {
    struct kfs_bhdr h;           /* 0x00, owner = directory inode */
    uint32_t local_depth;        /* 0x20 */
    uint32_t prefix;             /* 0x24 hash >> (62 - local_depth) of every entry here */
    uint16_t count;              /* 0x28 entries */
    uint16_t used;               /* 0x2A bytes of the entry area in use (entries are packed) */
    uint32_t reserved;           /* 0x2C */
    /* 0x30: entries */
};
_Static_assert(sizeof(struct kfs_ddirleaf) == 0x30, "dir leaf size");
#define KFS_DIRLEAF_SPACE (4096u - 0x30u)

struct kfs_ddirent {
    uint64_t ino;                /* 0x00 */
    uint64_t hash;               /* 0x08 62-bit name hash */
    uint8_t  name_len;           /* 0x10 */
    uint8_t  ftype;              /* 0x11 KFS_FT_* */
    uint16_t rec_len;            /* 0x12 multiple of 8 = (20 + name_len) rounded up */
    char     name[];             /* 0x14 not NUL-terminated */
};
_Static_assert(__builtin_offsetof(struct kfs_ddirent, name) == 20, "dirent layout");
#define KFS_FT_REG 1u
#define KFS_FT_DIR 2u
#define KFS_FT_LNK 3u
#define KFS_DIRENT_RECLEN(n) ((uint16_t)((20u + (unsigned)(n) + 7u) & ~7u))

/* ----- Journal -----
 * The journal superblock is rewritten in place at every checkpoint. A torn write of a single
 * copy would make the volume unmountable, so it has two slots (journal_start and
 * journal_start + 1); generation g is written to slot g & 1 and mount uses the valid copy
 * with the highest generation. */
#define KFS_JSB_COPIES 2u
struct kfs_djsuper {
    struct kfs_bhdr h;           /* 0x00 */
    uint32_t version;            /* 0x20 */
    uint32_t log_len;            /* 0x24 blocks in the circular log */
    uint64_t log_first;          /* 0x28 absolute block of log position 0 */
    uint64_t tail_seq;           /* 0x30 sequence expected at the tail */
    uint64_t tail_pos;           /* 0x38 log position of the oldest live transaction */
    uint64_t generation;         /* 0x40 bumped on every write; copy (generation & 1) is used */
    uint8_t  reserved[0x80 - 0x48];
};
_Static_assert(sizeof(struct kfs_djsuper) == 128, "jsb size");

struct kfs_djtag {               /* one entry of a descriptor block */
    uint64_t target;             /* home location of the following image block */
    uint32_t csum;               /* CRC32C of the image, seeded with (seed, seq, target) */
    uint32_t flags;              /* reserved, 0 */
};
_Static_assert(sizeof(struct kfs_djtag) == 16, "jtag size");

struct kfs_djdesc {
    struct kfs_bhdr h;           /* owner = transaction sequence */
    uint32_t count;              /* 0x20 tags in this block; the images follow it */
    uint32_t reserved0;
    uint64_t reserved1;
    struct kfs_djtag tags[];     /* 0x30 */
};
#define KFS_JDESC_TAGS ((4096u - 0x30u) / 16u)   /* 253 */

struct kfs_djrevoke {
    struct kfs_bhdr h;           /* owner = transaction sequence */
    uint32_t count;              /* 0x20 */
    uint32_t reserved0;
    uint64_t reserved1;
    uint64_t blocks[];           /* 0x30 */
};
#define KFS_JREVOKE_MAX ((4096u - 0x30u) / 8u)   /* 506 */

struct kfs_djcommit {
    struct kfs_bhdr h;           /* owner = transaction sequence */
    uint32_t nblocks;            /* 0x20 blocks of this transaction before the commit block */
    uint32_t txn_crc;            /* 0x24 CRC32C over those blocks, in log order */
    uint64_t commit_time_ns;     /* 0x28 */
    uint64_t first_pos;          /* 0x30 log position of the first block */
    uint8_t  reserved[0x80 - 0x38];
};
_Static_assert(sizeof(struct kfs_djcommit) == 128, "commit size");
#endif
