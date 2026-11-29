/* pkgcore.h - shared declarations of kern36's package system.
 *
 * The same source files build two ways:
 *   - user/pkg/Makefile: against kern36's own C library -> /bin/pkg (static, also runs on
 *     the Linux build host because the system call ABI is Linux's);
 *   - tools/pkg/Makefile: against the host C library (optionally with sanitizers) -> the
 *     host tools k36pkg-build, k36pkg-repo, k36pkg-inspect and the unit tests.
 * Nothing here may use an API that only one of the two libraries has.
 *
 * Module map (one .c per area):
 *   util.c     memory, strings, lists, files, paths, hex, error reporting
 *   version.c  version strings and their order, dependency expressions
 *   control.c  "Key: value" stanzas (control files, the index, the database)
 *   archive.c  the .k36pkg archive format (reader and writer)
 *   sign.c     key files, signature files (Ed25519 over the index)
 *   index.c    the repository index (parse, write)
 *   solver.c   dependency resolution
 *   db.c       the installed-package database
 *   fetch.c    repository transports (file:, http:) and http.c the HTTP/1.1 client
 *   txn.c      transactions: plan, journal, stage, commit, recover
 *   pkg.c      the command line
 * docs/packages.md describes the formats and algorithms. */
#ifndef K36_PKGCORE_H
#define K36_PKGCORE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define PKG_TOOL_VERSION "1.0"
#define PKG_ARCH "x86_64"
#define PKG_PATH_MAX 1024

/* ---- util.c ------------------------------------------------------------------------- */
extern const char *pkg_progname;
extern int pkg_verbose;
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pkg_err(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* "prog: msg\n" to stderr */
void pkg_warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  /* "prog: warning: msg" */
void pkg_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  /* only with -v */
__attribute__((noreturn)) void pkg_die(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

struct strlist { char **v; size_t n, cap; };
void sl_add(struct strlist *l, const char *s);        /* copies s */
void sl_add_owned(struct strlist *l, char *s);        /* takes ownership */
int sl_has(const struct strlist *l, const char *s);
void sl_sort(struct strlist *l);
void sl_free(struct strlist *l);

/* Growable byte buffer. */
struct buf { char *p; size_t n, cap; };
void buf_add(struct buf *b, const void *data, size_t n);
void buf_puts(struct buf *b, const char *s);
void buf_printf(struct buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *buf_cstr(struct buf *b);                        /* NUL-terminates, returns b->p */
void buf_free(struct buf *b);

void hex_encode(char *out, const uint8_t *in, size_t n);   /* out: 2n+1 */
int hex_decode(uint8_t *out, size_t n, const char *in);     /* exactly 2n hex digits; 0/-1 */
char *str_trim(char *s);                                    /* in place, returns s */
int str_starts(const char *s, const char *prefix);
int str_ends(const char *s, const char *suffix);
int parse_u64(const char *s, uint64_t *out);                /* decimal, whole string */

/* Files. All return 0 or -1 with errno set (and print nothing). */
int read_file(const char *path, char **data, size_t *len);  /* adds a NUL after the data */
int write_all(int fd, const void *p, size_t n);
int read_full(int fd, void *p, size_t n);                   /* -1, or bytes read (< n at EOF) */
/* Write data to path atomically: path.tmp, fsync, rename, fsync the directory. */
int write_file_atomic(const char *path, const void *data, size_t len, mode_t mode);
int fsync_dir_of(const char *path);
int mkdir_p(const char *path, mode_t mode);
int rm_rf(const char *path);
int copy_file(const char *from, const char *to, mode_t mode); /* to is created/truncated, fsynced */
int sha256_file(const char *path, uint8_t out[32], uint64_t *size);
/* Path helpers. A package path is absolute and normalised: "/a/b", no "//", ".", "..",
 * no trailing slash (except "/" itself, which is never a package path). */
int path_is_clean(const char *p);
char *path_join(const char *a, const char *b);              /* a + "/" + b without "//" */
char *path_dirname(const char *p);                           /* "/a/b" -> "/a", "/a" -> "/" */
const char *path_basename(const char *p);
/* Escape a string for a space-separated record line (\\, \s for space, \n, \t). */
char *esc_field(const char *s);
char *unesc_field(const char *s);
const char *human_size(uint64_t bytes, char buf[32]);

/* ---- version.c ------------------------------------------------------------------------ */
/* VERSION = [EPOCH:]UPSTREAM[-REVISION]. See version.c and docs/packages.md for the order. */
int ver_valid(const char *v);
int ver_cmp(const char *a, const char *b);                  /* <0, 0, >0 */

enum relop { REL_ANY = 0, REL_LT, REL_LE, REL_EQ, REL_GE, REL_GT };
const char *relop_str(enum relop op);
int relop_holds(const char *have, enum relop op, const char *want);
struct dep_atom { char *name; enum relop op; char *ver; };
struct dep { struct dep_atom *alt; size_t nalt; };          /* a | b | c */
struct deplist { struct dep *d; size_t n; };
/* "a (>= 1.0), b | c (<< 2)". allow_alt=0 refuses '|' (Conflicts, Provides). 0 or -1 with
 * a message in err. */
int deplist_parse(const char *s, int allow_alt, struct deplist *out, char *err, size_t errlen);
void deplist_free(struct deplist *l);
char *dep_atom_str(const struct dep_atom *a);
char *dep_str(const struct dep *d);
int pkg_name_valid(const char *n);                           /* [a-z0-9][a-z0-9+.-]* */

/* ---- control.c ------------------------------------------------------------------------- */
struct field { char *key, *val; };
struct stanza { struct field *f; size_t n, cap; };
const char *st_get(const struct stanza *s, const char *key); /* case-insensitive key */
void st_set(struct stanza *s, const char *key, const char *val);
void st_del(struct stanza *s, const char *key);
void st_free(struct stanza *s);
void st_write(const struct stanza *s, struct buf *out);      /* "Key: value\n" ...; multi-line kept */
/* Parse text into stanzas separated by blank lines. Continuation lines start with a space
 * or tab; a continuation line "." stands for an empty line. Returns the count or -1 (with
 * line number in *errline). */
int stanzas_parse(const char *text, struct stanza **out, size_t *count, int *errline);
void stanzas_free(struct stanza *s, size_t n);

/* ---- package metadata ------------------------------------------------------------------- */
enum { FT_FILE = 'f', FT_DIR = 'd', FT_LINK = 'l' };
struct fentry {
    char type;                 /* FT_FILE, FT_DIR, FT_LINK */
    uint32_t mode;             /* permission bits only (07777) */
    uint32_t uid, gid;
    uint64_t size;
    uint8_t sha256[32];        /* regular files */
    char *path;                /* absolute, clean */
    char *target;              /* symlinks */
    int conffile;
};
void fentry_free(struct fentry *e);

struct pkginfo {
    struct stanza ctl;         /* every field, as read */
    const char *name, *version, *arch, *description; /* point into ctl */
    struct deplist depends, conflicts, provides;
    struct strlist conffiles, backups;
    uint64_t installed_size;   /* bytes */
    /* from a repository index */
    char *filename;            /* relative to the repository base */
    uint64_t size;
    uint8_t sha256[32];
    int source;                /* index into the source table, -1 if none */
    /* from the database */
    struct fentry *files;
    size_t nfiles;
    int manual;                /* installed on request (1) or as a dependency (0) */
    int unconfigured;          /* postinst still has to run */
};
/* Fill name/version/... from p->ctl and check them. 0, or -1 with a message in err. */
int pkginfo_from_ctl(struct pkginfo *p, char *err, size_t errlen);
void pkginfo_free(struct pkginfo *p);

/* ---- archive.c -------------------------------------------------------------------------- */
#define K36PKG_MAGIC "K36PKG\r\n"
#define K36PKG_VERSION 1
struct pkg_reader {
    int fd;
    uint64_t total, off;
    uint32_t nentries, done;
    char *control;             /* NUL-terminated control text */
    char *postinst, *prerm;    /* script texts if present (read while iterating) */
    void *sha;                 /* running SHA-256 of the whole file (struct sha256 *) */
    uint64_t data_left;        /* unread data of the current entry */
    void *esha;                /* SHA-256 of the current entry's data */
    uint8_t want[32];
    char err[200];
};
/* Open and check the header; reads the control text. 0 or -1 (r->err). */
int pkgr_open(struct pkg_reader *r, const char *path);
/* Next entry: 1 with *e filled (caller frees with fentry_free), 0 at the end (trailer
 * checked), -1 on error. Scripts are absorbed into r->postinst / r->prerm. Data of a regular
 * file must be consumed with pkgr_read before the next call (or is skipped and checked). */
int pkgr_next(struct pkg_reader *r, struct fentry *e);
/* Read up to n bytes of the current file's data; 0 at its end, where the SHA-256 is
 * compared (-1 on mismatch). */
ssize_t pkgr_read(struct pkg_reader *r, void *buf, size_t n);
void pkgr_close(struct pkg_reader *r);
/* Read a whole package: control + entries (+ verifies everything). */
int pkg_read_all(const char *path, struct pkginfo *info, char **postinst, char **prerm,
                 char *err, size_t errlen);

/* Writer: entries must be added in sorted path order, directories before their contents. */
struct pkg_writer { int fd; void *sha; uint32_t n, nexpect; char err[200]; };
int pkgw_create(struct pkg_writer *w, const char *path, const char *control, uint32_t nentries);
int pkgw_add(struct pkg_writer *w, const struct fentry *e, const char *datafile, const void *data);
int pkgw_script(struct pkg_writer *w, const char *name, const char *text);
int pkgw_finish(struct pkg_writer *w);

/* ---- sign.c ----------------------------------------------------------------------------- */
struct pubkey { uint8_t key[32]; char id[17]; char *comment; char *file; };
#ifdef __APPLE__
/* Host tools on macOS: its C library has no explicit_bzero. The volatile pointer keeps the
 * compiler from removing the wipe. */
static inline void explicit_bzero(void *p, size_t n) {
    volatile unsigned char *v = p;
    while (n--) *v++ = 0;
}
#endif
int key_generate(uint8_t seed[32]);                          /* getrandom */
int key_read_public(const char *path, struct pubkey *k, char *err, size_t errlen);
int key_read_secret(const char *path, uint8_t seed[32], char *err, size_t errlen);
int key_write_pair(const char *secpath, const char *pubpath, const uint8_t seed[32],
                   const char *comment);
void key_id(const uint8_t pub[32], char out[17]);
char *key_public_line(const uint8_t pub[32], const char *comment);
/* The signature file for data, and its check against a set of keys. sig_verify returns the
 * index of the key that verified it, -1 with err otherwise. */
char *sig_make(const void *data, size_t len, const uint8_t seed[32]);
int sig_verify(const void *data, size_t len, const char *sigtext, const struct pubkey *keys,
               size_t nkeys, char *err, size_t errlen);

/* ---- index.c ----------------------------------------------------------------------------- */
struct index {
    struct stanza hdr;
    uint64_t serial, date, valid_until;  /* valid_until 0: none */
    struct pkginfo *pkgs;
    size_t n;
};
int index_parse(const char *text, struct index *ix, int source, char *err, size_t errlen);
void index_free(struct index *ix);

/* ---- db.c -------------------------------------------------------------------------------- */
struct db { struct pkginfo *pkgs; size_t n; };
extern const char *pkg_root;                  /* "" or the --root directory */
char *rp(const char *path);                   /* root-prefixed path, malloc'd */
#define PKG_DB_DIR "/var/lib/pkg"
#define PKG_DB_FILE "/var/lib/pkg/status"
#define PKG_JOURNAL "/var/lib/pkg/journal"
#define PKG_LOCK "/var/lib/pkg/lock"
#define PKG_LISTS "/var/lib/pkg/lists"
#define PKG_SCRIPTS "/var/lib/pkg/scripts"
#define PKG_CACHE "/var/cache/pkg/archives"
#define PKG_ETC "/etc/pkg"
int db_load(struct db *d, char *err, size_t errlen);
int db_parse(const char *text, struct db *d, char *err, size_t errlen);
void db_serialize(const struct db *d, struct buf *out);
void db_free(struct db *d);
struct pkginfo *db_find(const struct db *d, const char *name);
/* The package owning path (non-directory entries first), or NULL. */
struct pkginfo *db_owner(const struct db *d, const char *path, const struct fentry **ent);
void db_sort(struct db *d);
void pkginfo_copy(struct pkginfo *dst, const struct pkginfo *src);   /* deep copy */
char *fentry_line(const struct fentry *e);
int fentry_parse_line(const char *line, struct fentry *e);

/* ---- solver.c ----------------------------------------------------------------------------- */
enum { ACT_KEEP, ACT_INSTALL, ACT_UPGRADE, ACT_DOWNGRADE, ACT_REINSTALL, ACT_REMOVE };
struct action {
    int act;
    const char *name;
    const struct pkginfo *from;       /* installed version (NULL for new installs) */
    const struct pkginfo *to;         /* candidate (NULL for removals) */
    int manual;
};
struct solver_req {
    struct strlist install;           /* names, "name=version" picks an exact version */
    struct strlist remove;
    int upgrade_all;
    int reinstall;
};
struct plan { struct action *a; size_t n; };
/* available: every package of every index (in source order). 0, or -1 with the reason(s)
 * printed to err (a buffer). */
int solve(const struct db *installed, const struct pkginfo *avail, size_t navail,
          const struct solver_req *req, struct plan *out, struct buf *err);
void plan_free(struct plan *p);
int dep_satisfied_by(const struct dep_atom *a, const struct pkginfo *p);

/* ---- fetch.c ------------------------------------------------------------------------------ */
struct source {
    char *url;                 /* as written */
    char *id;                  /* file-name-safe identifier */
    int trusted;               /* [trusted=yes] */
    char *key;                 /* [key=NAME]: only /etc/pkg/keys/NAME.pub */
    char *auth;                /* [auth=NAME]: HTTP Basic credentials in /etc/pkg/auth/NAME */
    char *cred;                /* "user:password" once read from that file (pkg.c) */
    char *origin;              /* file it came from, for messages */
    int line;
};
/* Fetch URL + "/" + rel into dest (written as dest.part, renamed on success). maxsize 0 =
 * no limit. cred: "user:password" for HTTP Basic authentication, or NULL. 0 or -1 with err. */
int fetch_file(const char *base, const char *rel, const char *dest, uint64_t maxsize,
               const char *cred, char *err, size_t errlen);
/* GET url into fd. cred ("user:password" or NULL) is sent as "Authorization: Basic ..."
 * only to the host and port of url itself, never after a redirect to another host or port. */
int http_get(const char *url, int fd, uint64_t maxsize, const char *cred, char *err, size_t errlen);
/* RFC 4648 base64 of n bytes (malloc'd, NUL-terminated). */
char *base64_encode(const void *data, size_t n);
int http_supported(void);

/* ---- txn.c -------------------------------------------------------------------------------- */
extern volatile int pkg_interrupted;          /* set by SIGINT/SIGTERM/SIGHUP handlers */
struct txn_opts { int run_scripts; };
/* Carry out a plan: archives[i] is the verified cached package for plan->a[i] (NULL when
 * the action needs none). Updates *db to the new state. 0 ok, -1 failed (rolled back or,
 * after the commit point, completed). */
int txn_execute(struct db *db, const struct plan *plan, char *const *archives, const struct txn_opts *o);
/* Finish or undo an interrupted transaction. 0 nothing to do, 1 recovered, -1 error. */
int txn_recover(void);
/* Run postinst scripts still pending (Status: unconfigured). */
int txn_configure_pending(struct db *db, const struct txn_opts *o);
int txn_write_db(const struct db *db);
/* Test hook: PKG_CRASH=point[:N] makes pkg _exit(99) the N-th time it passes `point`. */
void crash_point(const char *point);
const char *backup_name(const char *spec, char **path);   /* "a=b" or "a" -> path, backup */
#endif
