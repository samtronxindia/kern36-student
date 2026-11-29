/* k36fs-debug - inspect and modify K36FS images from the host.
 *
 *   k36fs-debug IMAGE[@off:size] super            superblock, journal superblocks, AGs
 *   k36fs-debug IMAGE journal                     committed transactions in the log
 *   k36fs-debug IMAGE ls [PATH] | tree [PATH]     list a directory / a whole tree
 *   k36fs-debug IMAGE stat PATH | extents PATH    inode details / extent map
 *   k36fs-debug IMAGE cat PATH                    file contents to stdout
 *   k36fs-debug IMAGE get PATH HOSTFILE           extract a file
 *   k36fs-debug IMAGE put HOSTFILE PATH           insert (create or replace) a file
 *   k36fs-debug IMAGE mkdir PATH | rm PATH | rmdir PATH | mv OLD NEW
 *   k36fs-debug IMAGE symlink TARGET PATH | truncate PATH SIZE
 * Read-only commands mount read-only (a dirty journal is replayed in memory only). */
#include "imgdev.h"
#include "kfs_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct kfs_fs *fs;

static int die(const char *what, int e) {
    fprintf(stderr, "k36fs-debug: %s: %s\n", what, kfs_strerror(e));
    return 1;
}

/* Resolve an absolute or root-relative path (no symlink following). With parent != NULL,
 * stop at the last component: *parent = its directory, *leaf = its name. */
static int resolve(const char *path, kfs_ino_t *out, kfs_ino_t *parent, const char **leaf) {
    static char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    kfs_ino_t cur = KFS_ROOT_INO;
    char *save = NULL, *tok = strtok_r(buf, "/", &save);
    while (tok) {
        char *next = strtok_r(NULL, "/", &save);
        if (!next && parent) { *parent = cur; *leaf = path + (tok - buf); return 0; }
        int e = kfs_lookup(fs, cur, tok, &cur);
        if (e < 0) return e;
        tok = next;
    }
    if (parent) return KFS_EINVAL;
    *out = cur;
    return 0;
}

static char typechar(uint32_t mode) {
    switch (mode & KFS_S_IFMT) { case KFS_S_IFDIR: return 'd'; case KFS_S_IFLNK: return 'l'; default: return '-'; }
}

static void perms(uint32_t m, char *s) {
    const char *x = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) s[i] = (m & (0400u >> i)) ? x[i] : '-';
    s[9] = 0;
}

static int list(kfs_ino_t dir, const char *prefix, int recurse) {
    uint64_t cookie = 0;
    struct kfs_dirent de;
    int r;
    while ((r = kfs_readdir(fs, dir, &cookie, &de)) == 1) {
        if (recurse && (!strcmp(de.name, ".") || !strcmp(de.name, ".."))) continue;
        struct kfs_stat st;
        if ((r = kfs_stat(fs, de.ino, &st)) < 0) return die(de.name, r);
        char p[10], tgt[4100] = "";
        perms(st.mode, p);
        if ((st.mode & KFS_S_IFMT) == KFS_S_IFLNK) {
            char t[4001];
            if (kfs_readlink(fs, de.ino, t, sizeof t) >= 0) snprintf(tgt, sizeof tgt, " -> %s", t);
        }
        printf("%c%s %3u %8llu %6llu %s%s%s\n", typechar(st.mode), p, st.nlink, (unsigned long long)st.size,
               (unsigned long long)de.ino, prefix, de.name, tgt);
        if (recurse && (st.mode & KFS_S_IFMT) == KFS_S_IFDIR) {
            char np[4096];
            snprintf(np, sizeof np, "%s%s/", prefix, de.name);
            if (list(de.ino, np, 1)) return 1;
        }
    }
    return r < 0 ? die("readdir", r) : 0;
}

static int xprint(void *ctx, uint64_t lblk, uint64_t pblk, uint32_t len) {
    (void)ctx;
    printf("  logical %10llu..%-10llu -> physical %llu..%llu (%u blocks)\n", (unsigned long long)lblk,
           (unsigned long long)(lblk + len - 1), (unsigned long long)pblk, (unsigned long long)(pblk + len - 1), len);
    return 0;
}
static int nprint(void *ctx, uint64_t blk, uint32_t depth) {
    (void)ctx;
    printf("  tree node at block %llu (depth %u)\n", (unsigned long long)blk, depth);
    return 0;
}

static int cmd_super(struct kfs_blockdev *bd) {
    uint8_t *b = malloc(4096);
    if (bd->read(bd->ctx, 0, 1, b) < 0) return 1;
    struct kfs_dsuper *s = (struct kfs_dsuper *)b;
    printf("superblock (block 0): magic %08x version %u csum %08x\n", s->h.magic, s->version, s->h.csum);
    printf("  label '%.32s' uuid ", s->label);
    for (int i = 0; i < 16; i++) printf("%02x%s", s->uuid[i], i == 3 || i == 5 || i == 7 || i == 9 ? "-" : "");
    printf("\n  blocks %llu, AGs %u x %u (last %u), inodes/AG %u (%u table blocks), inodes %llu\n",
           (unsigned long long)s->block_count, s->ag_count, s->ag_blocks, s->last_ag_blocks,
           s->inodes_per_ag, s->itable_blocks, (unsigned long long)s->inode_count);
    printf("  journal at %llu, %u blocks; first AG at %llu; backup SB at %llu\n",
           (unsigned long long)s->journal_start, s->journal_blocks, (unsigned long long)s->ag_start,
           (unsigned long long)s->backup_sb_block);
    printf("  features compat %x ro_compat %x incompat %x; state %s; mounts %u\n", s->feat_compat,
           s->feat_ro_compat, s->feat_incompat, s->state == KFS_SB_STATE_CLEAN ? "clean" : "mounted/dirty",
           s->mount_count);
    printf("  free blocks %llu, free inodes %llu (as of last unmount); orphan head %llu\n",
           (unsigned long long)s->free_blocks, (unsigned long long)s->free_inodes,
           (unsigned long long)s->orphan_head);
    for (int k = 0; k < 2; k++) {
        if (bd->read(bd->ctx, s->journal_start + (uint64_t)k, 1, b + 0) < 0) break;
        struct kfs_djsuper *j = (struct kfs_djsuper *)b;
        printf("journal superblock copy %d: magic %08x generation %llu tail seq %llu tail pos %llu log %u blocks at %llu\n",
               k, j->h.magic, (unsigned long long)j->generation, (unsigned long long)j->tail_seq,
               (unsigned long long)j->tail_pos, j->log_len, (unsigned long long)j->log_first);
        if (bd->read(bd->ctx, 0, 1, b) < 0) break;   /* restore superblock image */
    }
    free(b);
    if (fs) {
        for (uint32_t ag = 0; ag < fs->ag_count; ag++)
            printf("AG %u: base %llu, %u blocks, %u free blocks, %u free inodes, %u dirs\n", ag,
                   (unsigned long long)kfs_ag_base(fs, ag), kfs_ag_size(fs, ag), fs->ag_free_blocks[ag],
                   fs->ag_free_inodes[ag], fs->ag_dirs[ag]);
    }
    return 0;
}

static int cmd_journal(void) {
    struct kfs_jscan_txn *t = NULL;
    uint32_t n = 0, end;
    uint64_t eseq;
    char why[128];
    /* The read-only mount replayed in memory but left the on-disk tail alone: rescan it. */
    int r = kfs_journal_scan(fs, &t, &n, &end, &eseq, why, sizeof why);
    if (r < 0) return die("journal scan", r);
    printf("journal: %u blocks of log at %llu, tail position %u, tail sequence %llu\n", fs->j.log_len,
           (unsigned long long)fs->j.log_first, fs->j.tail, (unsigned long long)fs->j.tail_seq);
    for (uint32_t i = 0; i < n; i++)
        printf("  transaction %llu: log positions %u.., %u blocks incl. commit\n", (unsigned long long)t[i].seq,
               t[i].pos, t[i].nblocks);
    printf("  %u committed transaction(s) awaiting checkpoint; scan stopped: %s\n", n, why);
    free(t);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: k36fs-debug IMAGE[@off:size] super|journal|ls|tree|stat|extents|cat|get|put|"
                        "mkdir|rm|rmdir|mv|symlink|truncate ...\n");
        return 2;
    }
    const char *cmd = argv[2];
    int rw = !strcmp(cmd, "put") || !strcmp(cmd, "mkdir") || !strcmp(cmd, "rm") || !strcmp(cmd, "rmdir") ||
             !strcmp(cmd, "mv") || !strcmp(cmd, "symlink") || !strcmp(cmd, "truncate");
    struct imgdev d;
    kfs_log_quiet = 0;
    if (imgdev_open(&d, argv[1], !rw) < 0) return 1;
    int e = kfs_mount(&d.bd, rw ? 0 : KFS_MOUNT_RDONLY, &fs);
    if (e < 0) {
        if (!strcmp(cmd, "super")) { fs = NULL; return cmd_super(&d.bd); }
        return die("mount", e);
    }
    kfs_set_clock(fs, host_now_ns);
    int r = 0;
    kfs_ino_t ino, dir;
    const char *leaf;
    const char *a1 = argc > 3 ? argv[3] : "/", *a2 = argc > 4 ? argv[4] : NULL;
    if (!strcmp(cmd, "super")) r = cmd_super(&d.bd);
    else if (!strcmp(cmd, "journal")) r = cmd_journal();
    else if (!strcmp(cmd, "ls") || !strcmp(cmd, "tree")) {
        if ((e = resolve(a1, &ino, 0, 0)) < 0) r = die(a1, e);
        else r = list(ino, !strcmp(cmd, "tree") ? "/" : "", !strcmp(cmd, "tree"));
    } else if (!strcmp(cmd, "stat") || !strcmp(cmd, "extents")) {
        struct kfs_stat st;
        struct kfs_iref ir;
        if ((e = resolve(a1, &ino, 0, 0)) < 0 || (e = kfs_stat(fs, ino, &st)) < 0) r = die(a1, e);
        else if ((e = kfs_iget(fs, ino, &ir)) < 0) r = die(a1, e);
        else {
            printf("inode %llu: mode %o nlink %u uid %u gid %u size %llu blocks %llu generation %u flags %x\n",
                   (unsigned long long)ino, st.mode, st.nlink, st.uid, st.gid, (unsigned long long)st.size,
                   (unsigned long long)st.blocks, ir.di->generation, ir.di->iflags);
            printf("  atime %llu mtime %llu ctime %llu crtime %llu (ns)\n", (unsigned long long)st.atime_ns,
                   (unsigned long long)st.mtime_ns, (unsigned long long)st.ctime_ns, (unsigned long long)st.crtime_ns);
            if ((st.mode & KFS_S_IFMT) == KFS_S_IFDIR) printf("  parent %llu\n", (unsigned long long)ir.di->parent);
            if (!strcmp(cmd, "extents")) {
                printf("  extent tree depth %u\n", ((struct kfs_xhdr *)ir.di->data)->depth);
                if ((e = kfs_xwalk(fs, &ir, xprint, nprint, 0)) < 0) r = die("extent walk", e);
            }
            kfs_iput(fs, &ir);
        }
    } else if (!strcmp(cmd, "cat") || (!strcmp(cmd, "get") && a2)) {
        FILE *out = !strcmp(cmd, "cat") ? stdout : fopen(a2, "wb");
        struct kfs_stat st;
        if (!out) { perror(a2); r = 1; }
        else if ((e = resolve(a1, &ino, 0, 0)) < 0 || (e = kfs_stat(fs, ino, &st)) < 0) r = die(a1, e);
        else {
            static char buf[1 << 20];
            for (uint64_t off = 0; off < st.size;) {
                int64_t n = kfs_read(fs, ino, off, buf, sizeof buf);
                if (n <= 0) { r = die("read", n < 0 ? (int)n : KFS_EIO); break; }
                fwrite(buf, 1, (size_t)n, out);
                off += (uint64_t)n;
            }
        }
        if (out && out != stdout) fclose(out);
    } else if (!strcmp(cmd, "put") && a2) {
        int fd = open(a1, O_RDONLY);
        if (fd < 0) { perror(a1); r = 1; }
        else if ((e = resolve(a2, 0, &dir, &leaf)) < 0) r = die(a2, e);
        else {
            if (kfs_lookup(fs, dir, leaf, &ino) < 0 && (e = kfs_create(fs, dir, leaf, 0644, &ino)) < 0) r = die(a2, e);
            else if ((e = kfs_truncate(fs, ino, 0)) < 0) r = die(a2, e);
            else {
                static char buf[1 << 20];
                ssize_t n;
                uint64_t off = 0;
                while ((n = read(fd, buf, sizeof buf)) > 0) {
                    int64_t w = kfs_write(fs, ino, off, buf, (size_t)n);
                    if (w != n) { r = die("write", w < 0 ? (int)w : KFS_ENOSPC); break; }
                    off += (uint64_t)n;
                }
            }
            close(fd);
        }
    } else if ((!strcmp(cmd, "mkdir") || !strcmp(cmd, "rm") || !strcmp(cmd, "rmdir")) && argc > 3) {
        if ((e = resolve(a1, 0, &dir, &leaf)) < 0) r = die(a1, e);
        else {
            if (!strcmp(cmd, "mkdir")) e = kfs_mkdir(fs, dir, leaf, 0755, 0);
            else if (!strcmp(cmd, "rm")) e = kfs_unlink(fs, dir, leaf);
            else e = kfs_rmdir(fs, dir, leaf);
            if (e < 0) r = die(a1, e);
        }
    } else if (!strcmp(cmd, "mv") && a2) {
        kfs_ino_t d2;
        const char *l2;
        char p1[4096];
        snprintf(p1, sizeof p1, "%s", a1);
        if ((e = resolve(p1, 0, &dir, &leaf)) < 0 || (e = resolve(a2, 0, &d2, &l2)) < 0 ||
            (e = kfs_rename(fs, dir, leaf, d2, l2)) < 0)
            r = die("mv", e);
    } else if (!strcmp(cmd, "symlink") && a2) {
        if ((e = resolve(a2, 0, &dir, &leaf)) < 0 || (e = kfs_symlink(fs, dir, leaf, a1, 0)) < 0) r = die(a2, e);
    } else if (!strcmp(cmd, "truncate") && a2) {
        if ((e = resolve(a1, &ino, 0, 0)) < 0 || (e = kfs_truncate(fs, ino, strtoull(a2, 0, 0))) < 0) r = die(a1, e);
    } else {
        fprintf(stderr, "k36fs-debug: unknown command or missing arguments: %s\n", cmd);
        r = 2;
    }
    if ((e = kfs_unmount(fs)) < 0 && !r) r = die("unmount", e);
    imgdev_close(&d);
    return r;
}
