#include "model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char stale_marker[16] = { '!', 'S', 'T', 'A', 'L', 'E', '-', 'M', 'A', 'R', 'K', 'E', 'R', '-', '#', '!' };

static struct blob *blob_new(uint64_t len) {
    struct blob *b = calloc(1, sizeof(*b) + len + 1);
    b->ref = 1;
    b->len = len;
    return b;
}
static void blob_put(struct blob *b) { if (b && --b->ref == 0) free(b); }

void mstate_init(struct mstate *s, kfs_ino_t root_fsino) {
    memset(s, 0, sizeof(*s));
    s->f[1].type = KFS_FT_DIR;
    s->f[1].nlink = 2;
    s->f[1].parent = 1;
    s->f[1].fsino = root_fsino;
    s->f[1].perm = 0755;
}

void mstate_copy(struct mstate *dst, const struct mstate *src) {
    memcpy(dst->f, src->f, sizeof dst->f);
    for (int i = 0; i < M_MAXI; i++) if (dst->f[i].b) dst->f[i].b->ref++;
    dst->nd = src->nd;
    dst->capd = src->nd ? src->nd : 1;
    dst->d = malloc(sizeof(struct mdent) * dst->capd);
    if (src->nd) memcpy(dst->d, src->d, sizeof(struct mdent) * src->nd);
}

void mstate_free(struct mstate *s) {
    for (int i = 0; i < M_MAXI; i++) blob_put(s->f[i].b);
    free(s->d);
    memset(s, 0, sizeof(*s));
}

static const char *kname[] = { "create", "mkdir", "symlink", "link", "unlink", "rmdir", "rename",
                               "write", "truncate", "sync", "remount", "chown", "chmod", "utimes" };

const char *mop_str(const struct mop *op, char *buf, size_t cap) {
    switch (op->kind) {
    case OP_WRITE: snprintf(buf, cap, "write(m%u, off %llu, len %llu)", op->ino, (unsigned long long)op->off,
                            (unsigned long long)op->len); break;
    case OP_TRUNC: snprintf(buf, cap, "truncate(m%u, %llu)", op->ino, (unsigned long long)op->size); break;
    case OP_RENAME: snprintf(buf, cap, "rename(m%u/%s -> m%u/%s)", op->dir, op->name, op->dir2, op->name2); break;
    case OP_LINK: snprintf(buf, cap, "link(m%u/%s -> m%u)", op->dir, op->name, op->ino); break;
    case OP_SYNC: case OP_REMOUNT: snprintf(buf, cap, "%s", kname[op->kind]); break;
    case OP_CHOWN: snprintf(buf, cap, "chown(m%u, %d, %d)", op->ino, (int)op->uid, (int)op->gid); break;
    case OP_CHMOD: snprintf(buf, cap, "chmod(m%u, %o)", op->ino, op->perm); break;
    case OP_UTIMES: snprintf(buf, cap, "utimes(m%u, %llx, %llx)", op->ino, (unsigned long long)op->atime,
                             (unsigned long long)op->mtime); break;
    default: snprintf(buf, cap, "%s(m%u/%s)", kname[op->kind], op->dir, op->name); break;
    }
    return buf;
}

/* ---------------------------------------------------------------- model helpers */

static int find(const struct mstate *s, uint32_t dir, const char *name) {
    for (uint32_t i = 0; i < s->nd; i++)
        if (s->d[i].dir == dir && !strcmp(s->d[i].name, name)) return (int)i;
    return -1;
}

static void add_dent(struct mstate *s, uint32_t dir, const char *name, uint32_t ino) {
    if (s->nd == s->capd) {
        s->capd = s->capd ? s->capd * 2 : 64;
        s->d = realloc(s->d, sizeof(struct mdent) * s->capd);
    }
    s->d[s->nd].dir = dir;
    s->d[s->nd].ino = ino;
    snprintf(s->d[s->nd].name, M_NAMELEN, "%s", name);
    s->nd++;
}

static void del_dent(struct mstate *s, int i) { s->d[i] = s->d[--s->nd]; }

static int nentries(const struct mstate *s, uint32_t dir) {
    int n = 0;
    for (uint32_t i = 0; i < s->nd; i++) if (s->d[i].dir == dir) n++;
    return n;
}

static uint32_t alloc_ino(struct mstate *s) {
    for (uint32_t i = 2; i < M_MAXI; i++) if (!s->f[i].type) return i;
    return 0;
}

static void release(struct mstate *s, uint32_t ino) {
    blob_put(s->f[ino].b);
    memset(&s->f[ino], 0, sizeof s->f[ino]);
}

static int is_ancestor(const struct mstate *s, uint32_t anc, uint32_t ino) {
    for (int g = 0; g < M_MAXI; g++) {
        if (ino == anc) return 1;
        if (ino == 1) return 0;
        ino = s->f[ino].parent;
    }
    return 0;
}

/* Drop one link of ino (already unlinked from parent dir pdir). */
static void drop_link(struct mstate *s, uint32_t ino, uint32_t pdir) {
    if (s->f[ino].type == KFS_FT_DIR) {
        s->f[pdir].nlink--;
        release(s, ino);
    } else if (--s->f[ino].nlink == 0) {
        release(s, ino);
    }
}

static void pick_name(uint64_t *rng, char *out) {
    uint64_t r = rng_below(rng, 100);
    if (r < 4) {  /* a long name now and then: bigger directory entries */
        int n = 40 + (int)rng_below(rng, 30);
        for (int i = 0; i < n; i++) out[i] = (char)('a' + rng_below(rng, 26));
        out[n] = 0;
    } else {
        snprintf(out, M_NAMELEN, "n%u", (unsigned)rng_below(rng, 14));
    }
}

static uint32_t pick_type(const struct mstate *s, uint64_t *rng, uint8_t type) {
    uint32_t cand[M_MAXI], n = 0;
    for (uint32_t i = 1; i < M_MAXI; i++) if (s->f[i].type == type) cand[n++] = i;
    return n ? cand[rng_below(rng, n)] : 0;
}

/* Pick an existing entry (dir, name) so unlink/rename usually hit something. */
static int pick_entry(const struct mstate *s, uint64_t *rng, uint32_t *dir, char *name) {
    if (!s->nd) return 0;
    const struct mdent *d = &s->d[rng_below(rng, s->nd)];
    *dir = d->dir;
    snprintf(name, M_NAMELEN, "%s", d->name);
    return 1;
}

void model_gen(const struct mstate *s, uint64_t *rng, struct mop *op, int allow_remount) {
    memset(op, 0, sizeof(*op));
    op->id = rng_next(rng) | 1;
    uint64_t r = rng_below(rng, 100);
    uint32_t ndir = 0, nfile = 0;
    for (uint32_t i = 1; i < M_MAXI; i++) {
        if (s->f[i].type == KFS_FT_DIR) ndir++;
        else if (s->f[i].type == KFS_FT_REG) nfile++;
    }
    op->dir = pick_type(s, rng, KFS_FT_DIR);
    pick_name(rng, op->name);
    if (rng_below(rng, 100) < 8) {
        /* milestone 4: ownership, mode and time changes on any kind of inode */
        uint64_t q = rng_below(rng, 3);
        uint8_t t = q == 0 ? KFS_FT_REG : q == 1 ? KFS_FT_DIR : KFS_FT_LNK;
        op->ino = pick_type(s, rng, t);
        if (!op->ino) op->ino = pick_type(s, rng, KFS_FT_DIR);
        q = rng_below(rng, 3);
        if (q == 0) {
            op->kind = OP_CHOWN;
            op->uid = rng_below(rng, 4) == 0 ? KFS_ID_KEEP : (uint32_t)rng_below(rng, 70000);
            op->gid = rng_below(rng, 4) == 0 ? KFS_ID_KEEP : (uint32_t)rng_below(rng, 70000);
        } else if (q == 1) {
            op->kind = OP_CHMOD;
            op->perm = (uint32_t)rng_below(rng, 010000);
        } else {
            op->kind = OP_UTIMES;
            op->atime = rng_below(rng, 5) == 0 ? KFS_TIME_KEEP : rng_next(rng) >> 2;
            op->mtime = rng_below(rng, 5) == 0 ? KFS_TIME_KEEP : rng_next(rng) >> 2;
        }
        return;
    }
    if (r < 14 || (nfile == 0 && r < 50)) op->kind = OP_CREATE;
    else if (r < 22) op->kind = ndir < 40 ? OP_MKDIR : OP_CREATE;
    else if (r < 25) op->kind = OP_SYMLINK;
    else if (r < 29) op->kind = OP_LINK;
    else if (r < 38) op->kind = OP_UNLINK;
    else if (r < 43) op->kind = OP_RMDIR;
    else if (r < 53) op->kind = OP_RENAME;
    else if (r < 80) op->kind = OP_WRITE;
    else if (r < 90) op->kind = OP_TRUNC;
    else if (r < 97 || !allow_remount) op->kind = OP_SYNC;
    else op->kind = OP_REMOUNT;
    switch (op->kind) {
    case OP_UNLINK: case OP_RMDIR:
        if (rng_below(rng, 10) < 8) pick_entry(s, rng, &op->dir, op->name);
        break;
    case OP_RENAME:
        if (rng_below(rng, 10) < 9) pick_entry(s, rng, &op->dir, op->name);
        op->dir2 = pick_type(s, rng, KFS_FT_DIR);
        if (rng_below(rng, 4) != 0 || !pick_entry(s, rng, &op->dir2, op->name2)) pick_name(rng, op->name2);
        break;
    case OP_LINK:
        op->ino = pick_type(s, rng, KFS_FT_REG);
        if (!op->ino) op->kind = OP_CREATE;
        break;
    case OP_WRITE: case OP_TRUNC: {
        op->ino = pick_type(s, rng, KFS_FT_REG);
        if (!op->ino) { op->kind = OP_CREATE; break; }
        uint64_t cur = s->f[op->ino].b ? s->f[op->ino].b->len : 0;
        uint64_t q = rng_below(rng, 10);
        if (op->kind == OP_WRITE) {
            if (q < 4) op->off = cur;                                  /* append */
            else if (q < 7) op->off = rng_below(rng, cur + 1);         /* overwrite / extend */
            else op->off = cur + rng_below(rng, 40000);                /* leave a hole */
            op->len = 1 + rng_below(rng, rng_below(rng, 4) == 0 ? 60000 : 6000);
            if (op->off + op->len > M_MAXFILE) {
                op->off = rng_below(rng, M_MAXFILE / 2);
                op->len = 1 + rng_below(rng, 4000);
            }
        } else {
            op->size = q < 5 ? rng_below(rng, cur + 1) : rng_below(rng, cur + 20000);
            if (op->size > M_MAXFILE) op->size = M_MAXFILE / 2;
        }
        break;
    }
    default:
        break;
    }
}

/* Any operation may change the times of the inodes it touches: stop comparing them. */
static void untime(struct mstate *s, const struct mop *op) {
    int i;
    if (op->ino < M_MAXI && op->kind != OP_UTIMES) s->f[op->ino].tset = 0;
    s->f[op->dir].tset = 0;
    s->f[op->dir2].tset = 0;
    if ((i = find(s, op->dir, op->name)) >= 0) s->f[s->d[i].ino].tset = 0;
    if ((i = find(s, op->dir2, op->name2)) >= 0) s->f[s->d[i].ino].tset = 0;
}

int model_apply(struct mstate *s, struct mop *op) {
    int i, j;
    uint32_t ino;
    if (op->kind != OP_SYNC && op->kind != OP_REMOUNT) untime(s, op);
    switch (op->kind) {
    case OP_CHOWN: case OP_CHMOD: case OP_UTIMES: {
        struct mfile *f = &s->f[op->ino];
        if (!f->type) return KFS_ENOENT;
        if (op->kind == OP_CHOWN) {
            if (op->uid != KFS_ID_KEEP) f->uid = op->uid;
            if (op->gid != KFS_ID_KEEP) f->gid = op->gid;
        } else if (op->kind == OP_CHMOD) {
            f->perm = op->perm & 07777;
        } else {
            if (!f->tset) {  /* the other time is unknown: only compare once both are set */
                f->atime = op->atime;
                f->mtime = op->mtime;
                f->tset = op->atime != KFS_TIME_KEEP && op->mtime != KFS_TIME_KEEP;
            } else {
                if (op->atime != KFS_TIME_KEEP) f->atime = op->atime;
                if (op->mtime != KFS_TIME_KEEP) f->mtime = op->mtime;
            }
        }
        return 0;
    }
    case OP_CREATE: case OP_MKDIR: case OP_SYMLINK:
        if (find(s, op->dir, op->name) >= 0) return KFS_EEXIST;
        ino = alloc_ino(s);
        if (!ino) return KFS_ENOSPC;   /* model full: the generator avoids this */
        op->new_ino = ino;
        s->f[ino].type = op->kind == OP_CREATE ? KFS_FT_REG : op->kind == OP_MKDIR ? KFS_FT_DIR : KFS_FT_LNK;
        s->f[ino].nlink = op->kind == OP_MKDIR ? 2 : 1;
        s->f[ino].fsino = 0;
        s->f[ino].uid = op_uid(op->id);
        s->f[ino].gid = op_gid(op->id);
        s->f[ino].perm = op->kind == OP_CREATE ? 0644 : op->kind == OP_MKDIR ? 0755 : 0777;
        s->f[ino].tset = 0;
        if (op->kind == OP_MKDIR) {
            s->f[ino].parent = op->dir;
            s->f[op->dir].nlink++;
        } else if (op->kind == OP_SYMLINK) {
            /* target text derived from the op id, sometimes longer than the inline limit */
            int n = (op->id % 5 == 0) ? 150 + (int)(op->id % 500) : 1 + (int)(op->id % 60);
            s->f[ino].b = blob_new((uint64_t)n);
            for (int k = 0; k < n; k++) s->f[ino].b->data[k] = (uint8_t)('a' + (op->id >> (k % 50)) % 26);
        }
        add_dent(s, op->dir, op->name, ino);
        return 0;
    case OP_LINK:
        if (!s->f[op->ino].type) return KFS_ENOENT;
        if (s->f[op->ino].type == KFS_FT_DIR) return KFS_EPERM;
        if (find(s, op->dir, op->name) >= 0) return KFS_EEXIST;
        add_dent(s, op->dir, op->name, op->ino);
        s->f[op->ino].nlink++;
        return 0;
    case OP_UNLINK: case OP_RMDIR:
        if ((i = find(s, op->dir, op->name)) < 0) return KFS_ENOENT;
        ino = s->d[i].ino;
        if (op->kind == OP_UNLINK && s->f[ino].type == KFS_FT_DIR) return KFS_EISDIR;
        if (op->kind == OP_RMDIR && s->f[ino].type != KFS_FT_DIR) return KFS_ENOTDIR;
        if (op->kind == OP_RMDIR && nentries(s, ino)) return KFS_ENOTEMPTY;
        del_dent(s, i);
        drop_link(s, ino, op->dir);
        return 0;
    case OP_RENAME: {
        if ((i = find(s, op->dir, op->name)) < 0) return KFS_ENOENT;
        uint32_t src = s->d[i].ino;
        j = find(s, op->dir2, op->name2);
        if (j >= 0 && s->d[j].ino == src) return 0;
        int sdir = s->f[src].type == KFS_FT_DIR;
        if (sdir && op->dir != op->dir2 && is_ancestor(s, src, op->dir2)) return KFS_EINVAL;
        if (j >= 0) {
            uint32_t dst = s->d[j].ino;
            int ddir = s->f[dst].type == KFS_FT_DIR;
            if (sdir && !ddir) return KFS_ENOTDIR;
            if (!sdir && ddir) return KFS_EISDIR;
            if (sdir && nentries(s, dst)) return KFS_ENOTEMPTY;
            s->d[j].ino = src;
            drop_link(s, dst, op->dir2);
            i = find(s, op->dir, op->name);   /* index may have moved */
        } else {
            add_dent(s, op->dir2, op->name2, src);
        }
        del_dent(s, i);
        if (sdir && op->dir != op->dir2) {
            s->f[src].parent = op->dir2;
            s->f[op->dir].nlink--;
            s->f[op->dir2].nlink++;
        }
        return 0;
    }
    case OP_WRITE: {
        struct mfile *f = &s->f[op->ino];
        if (f->type != KFS_FT_REG) return KFS_ENOENT;
        uint64_t old = f->b ? f->b->len : 0, nl = op->off + op->len > old ? op->off + op->len : old;
        struct blob *nb = blob_new(nl);
        if (old) memcpy(nb->data, f->b->data, old);
        for (uint64_t k = 0; k < op->len; k++) nb->data[op->off + k] = pattern_byte(op->id, op->off + k);
        blob_put(f->b);
        f->b = nb;
        return 0;
    }
    case OP_TRUNC: {
        struct mfile *f = &s->f[op->ino];
        if (f->type != KFS_FT_REG) return KFS_ENOENT;
        uint64_t old = f->b ? f->b->len : 0;
        struct blob *nb = blob_new(op->size);
        if (old) memcpy(nb->data, f->b->data, old < op->size ? old : op->size);
        blob_put(f->b);
        f->b = nb;
        return 0;
    }
    default:
        return 0;
    }
}

int fs_apply(struct kfs_fs *fs, const struct mstate *b, const struct mop *op, kfs_ino_t *new_fsino) {
    kfs_ino_t d = b->f[op->dir].fsino, d2 = b->f[op->dir2].fsino, out = 0;
    int r = 0;
    if (op->kind == OP_CREATE || op->kind == OP_MKDIR || op->kind == OP_SYMLINK)
        kfs_set_creds(fs, op_uid(op->id), op_gid(op->id));
    switch (op->kind) {
    case OP_CHOWN: r = kfs_chown(fs, b->f[op->ino].fsino, op->uid, op->gid); break;
    case OP_CHMOD: r = kfs_chmod(fs, b->f[op->ino].fsino, op->perm); break;
    case OP_UTIMES: r = kfs_utimens(fs, b->f[op->ino].fsino, op->atime, op->mtime); break;
    case OP_CREATE: r = kfs_create(fs, d, op->name, 0644, &out); break;
    case OP_MKDIR: r = kfs_mkdir(fs, d, op->name, 0755, &out); break;
    case OP_SYMLINK: {
        char t[700];
        int n = (op->id % 5 == 0) ? 150 + (int)(op->id % 500) : 1 + (int)(op->id % 60);
        for (int k = 0; k < n; k++) t[k] = (char)('a' + (op->id >> (k % 50)) % 26);
        t[n] = 0;
        r = kfs_symlink(fs, d, op->name, t, &out);
        break;
    }
    case OP_LINK: r = kfs_link(fs, d, op->name, b->f[op->ino].fsino); break;
    case OP_UNLINK: r = kfs_unlink(fs, d, op->name); break;
    case OP_RMDIR: r = kfs_rmdir(fs, d, op->name); break;
    case OP_RENAME: r = kfs_rename(fs, d, op->name, d2, op->name2); break;
    case OP_WRITE: {
        uint8_t *buf = malloc(op->len);
        for (uint64_t k = 0; k < op->len; k++) buf[k] = pattern_byte(op->id, op->off + k);
        int64_t w = kfs_write(fs, b->f[op->ino].fsino, op->off, buf, op->len);
        free(buf);
        r = w < 0 ? (int)w : (uint64_t)w == op->len ? 0 : KFS_ENOSPC;
        break;
    }
    case OP_TRUNC: r = kfs_truncate(fs, b->f[op->ino].fsino, op->size); break;
    case OP_SYNC: r = kfs_sync(fs); break;
    default: break;
    }
    if (new_fsino) *new_fsino = out;
    return r;
}

/* ---------------------------------------------------------------- comparison */

struct ent {
    char *path;
    uint8_t type;
    uint32_t nlink;
    uint64_t size, ino;     /* fs inode number (0 in a model entry = unknown) */
    uint32_t mino;          /* model inode (model entries only) */
    uint32_t uid, gid, perm;
    uint64_t atime, mtime;
};

static int ent_cmp(const void *a, const void *b) {
    return strcmp(((const struct ent *)a)->path, ((const struct ent *)b)->path);
}

static void push(struct ent **v, size_t *n, size_t *cap, struct ent e) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *v = realloc(*v, sizeof(struct ent) * *cap); }
    (*v)[(*n)++] = e;
}

static void free_ents(struct ent *v, size_t n) {
    for (size_t i = 0; i < n; i++) free(v[i].path);
    free(v);
}

static char *joinp(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    char *p = malloc(la + lb + 2);
    memcpy(p, a, la);
    p[la] = '/';
    memcpy(p + la + 1, b, lb + 1);
    return p;
}

static int collect_fs(struct kfs_fs *fs, struct ent **v, size_t *n, char *why, size_t cap) {
    size_t vc = 0;
    struct { kfs_ino_t ino; char *path; } *q = malloc(sizeof(*q) * 64);
    size_t qn = 0, qc = 64;
    q[qn].ino = KFS_ROOT_INO;
    q[qn++].path = strdup("");
    int r = 0;
    for (size_t qi = 0; qi < qn && r == 0; qi++) {
        uint64_t cookie = 0;
        struct kfs_dirent de;
        int k;
        while ((k = kfs_readdir(fs, q[qi].ino, &cookie, &de)) == 1) {
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            struct kfs_stat st;
            if ((r = kfs_stat(fs, de.ino, &st)) < 0) { snprintf(why, cap, "stat %s: %s", de.name, kfs_strerror(r)); break; }
            struct ent e = { joinp(q[qi].path, de.name), 0, st.nlink, st.size, de.ino, 0,
                             st.uid, st.gid, st.mode & 07777, st.atime_ns, st.mtime_ns };
            uint32_t t = st.mode & KFS_S_IFMT;
            e.type = t == KFS_S_IFDIR ? KFS_FT_DIR : t == KFS_S_IFLNK ? KFS_FT_LNK : KFS_FT_REG;
            if ((de.mode & KFS_S_IFMT) != t) { snprintf(why, cap, "%s: dirent type differs from inode", e.path); r = -1; free(e.path); break; }
            push(v, n, &vc, e);
            if (e.type == KFS_FT_DIR) {
                if (qn == qc) { qc *= 2; q = realloc(q, sizeof(*q) * qc); }
                q[qn].ino = de.ino;
                q[qn++].path = strdup(e.path);
            }
        }
        if (k < 0 && r == 0) { snprintf(why, cap, "readdir: %s", kfs_strerror(k)); r = k; }
    }
    for (size_t i = 0; i < qn; i++) free(q[i].path);
    free(q);
    return r;
}

static void collect_model(const struct mstate *s, struct ent **v, size_t *n) {
    size_t vc = 0;
    uint32_t *qi = malloc(sizeof(uint32_t) * M_MAXI);
    char **qp = malloc(sizeof(char *) * M_MAXI);
    size_t qn = 0;
    qi[qn] = 1; qp[qn++] = strdup("");
    for (size_t k = 0; k < qn; k++) {
        for (uint32_t i = 0; i < s->nd; i++) {
            if (s->d[i].dir != qi[k]) continue;
            const struct mfile *f = &s->f[s->d[i].ino];
            struct ent e = { joinp(qp[k], s->d[i].name), f->type, f->nlink, f->b ? f->b->len : 0, f->fsino, s->d[i].ino,
                             f->uid, f->gid, f->perm, f->atime, f->mtime };
            push(v, n, &vc, e);
            if (f->type == KFS_FT_DIR && qn < M_MAXI) { qi[qn] = s->d[i].ino; qp[qn++] = strdup(e.path); }
        }
    }
    for (size_t k = 0; k < qn; k++) free(qp[k]);
    free(qi);
    free(qp);
}

/* May byte value v at offset o of model inode mino come from a later operation? */
static int later_ok(const struct mop *later, size_t nlater, uint32_t mino, uint64_t o, uint8_t v) {
    for (size_t j = 0; j < nlater; j++) {
        const struct mop *op = &later[j];
        if (op->ino != mino) continue;
        if (op->kind == OP_WRITE && o >= op->off && o < op->off + op->len && pattern_byte(op->id, o) == v) return 1;
        /* shrinking then regrowing zeroes the tail of the end-of-file block in place */
        if (op->kind == OP_TRUNC && v == 0 && o >= (op->size & ~4095ull)) return 1;
    }
    return 0;
}

int model_compare(struct kfs_fs *fs, const struct mstate *s, const struct mop *later, size_t nlater,
                  char *why, size_t cap) {
    struct ent *a = NULL, *b = NULL;
    size_t na = 0, nb = 0;
    int r = collect_fs(fs, &a, &na, why, cap);
    if (r < 0) { free_ents(a, na); return -1; }
    collect_model(s, &b, &nb);
    if (na) qsort(a, na, sizeof *a, ent_cmp);
    if (nb) qsort(b, nb, sizeof *b, ent_cmp);
    r = 0;
    size_t i;
    for (i = 0; i < na && i < nb && r == 0; i++) {
        const struct ent *x = &a[i], *y = &b[i];
        if (strcmp(x->path, y->path)) { snprintf(why, cap, "name mismatch: fs '%s' model '%s'", x->path, y->path); r = -1; break; }
        if (x->type != y->type) { snprintf(why, cap, "%s: type %u, model %u", x->path, x->type, y->type); r = -1; break; }
        if (x->nlink != y->nlink) { snprintf(why, cap, "%s: nlink %u, model %u", x->path, x->nlink, y->nlink); r = -1; break; }
        if (y->ino && x->ino != y->ino) { snprintf(why, cap, "%s: inode %llu, model says %llu", x->path,
                                                   (unsigned long long)x->ino, (unsigned long long)y->ino); r = -1; break; }
        if (x->uid != y->uid || x->gid != y->gid) {
            snprintf(why, cap, "%s: owner %u:%u, model %u:%u", x->path, x->uid, x->gid, y->uid, y->gid); r = -1; break;
        }
        if (x->perm != y->perm) { snprintf(why, cap, "%s: mode %o, model %o", x->path, x->perm, y->perm); r = -1; break; }
        if (s->f[y->mino].tset) {
            int touched = 0;
            for (size_t j = 0; j < nlater; j++) if (later[j].ino == y->mino) touched = 1;
            if (!touched && (x->atime != y->atime || x->mtime != y->mtime)) {
                snprintf(why, cap, "%s: times %llx/%llx, model %llx/%llx", x->path, (unsigned long long)x->atime,
                         (unsigned long long)x->mtime, (unsigned long long)y->atime, (unsigned long long)y->mtime);
                r = -1; break;
            }
        }
        if (x->type == KFS_FT_DIR) continue;
        if (x->size != y->size) { snprintf(why, cap, "%s: size %llu, model %llu", x->path,
                                           (unsigned long long)x->size, (unsigned long long)y->size); r = -1; break; }
        const struct blob *bl = s->f[y->mino].b;
        if (x->type == KFS_FT_LNK) {
            char t[4100];
            int n = kfs_readlink(fs, x->ino, t, sizeof t);
            if (n < 0 || (uint64_t)n != bl->len || memcmp(t, bl->data, bl->len)) {
                snprintf(why, cap, "%s: symlink target differs (%d)", x->path, n);
                r = -1;
            }
            continue;
        }
        if (!y->size) continue;
        uint8_t *buf = malloc(y->size);
        int64_t got = kfs_read(fs, x->ino, 0, buf, y->size);
        if (got != (int64_t)y->size) {
            snprintf(why, cap, "%s: read returned %lld of %llu", x->path, (long long)got, (unsigned long long)y->size);
            r = -1;
        } else {
            for (uint64_t o = 0; o < y->size; o++) {
                if (buf[o] == bl->data[o]) continue;
                if (later_ok(later, nlater, y->mino, o, buf[o])) continue;
                snprintf(why, cap, "%s: byte %llu is %02x, model %02x%s", x->path, (unsigned long long)o, buf[o],
                         bl->data[o], memcmp(buf + (o & ~15ull), stale_marker, 16) == 0 ? " (STALE MARKER DATA)" : "");
                r = -1;
                break;
            }
            for (uint64_t o = 0; r == 0 && o + 16 <= y->size; o += 16)
                if (!memcmp(buf + o, stale_marker, 16)) {
                    snprintf(why, cap, "%s: stale disk contents exposed at %llu", x->path, (unsigned long long)o);
                    r = -1;
                }
        }
        free(buf);
    }
    if (r == 0 && na != nb) {
        snprintf(why, cap, "entry count %zu, model %zu (first extra: %s)", na, nb,
                 na > nb ? a[nb].path : b[na].path);
        r = -1;
    }
    free_ents(a, na);
    free_ents(b, nb);
    return r;
}
