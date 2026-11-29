/* perm_test - the milestone-4 permission rules, checked one by one (run as root).
 *
 *   /tests/perm/perm_test [GROUP...]      (no argument: every group)
 *
 * The program runs as root, builds fixtures under /tmp/pt, and runs each check in a child
 * process that has become one of the test identities with setgroups/setgid/setuid:
 *     U1 = uid 1000, groups 1000 + 10 (like "student", in wheel)
 *     U2 = uid 1001, groups 1001 + 100
 *     U3 = uid 1002, group 1002 only
 *     root
 * The kernel needs no /etc/passwd entries for these: ids are just numbers to it.
 * Every check prints "PASS name" or "FAIL name: details"; the last line is
 * "PERMTEST SUMMARY pass=N fail=M". Exit status 0 only if nothing failed. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>

#define D "/tmp/pt"
static struct counts { volatile int pass, fail; } *cnt;   /* shared with the children */
static const char *self;                                   /* argv[0], for re-exec */

static void pass(const char *name) { printf("PASS %s\n", name); fflush(stdout); __sync_fetch_and_add(&cnt->pass, 1); }
static void fail(const char *name, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void fail(const char *name, const char *fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    printf("FAIL %s: %s\n", name, b);
    fflush(stdout);
    __sync_fetch_and_add(&cnt->fail, 1);
}

/* r must be -1 with errno == e (e == 0: r must be >= 0). */
static void expect(const char *name, long r, int e) {
    int err = errno;
    if (e == 0) {
        if (r >= 0) pass(name);
        else fail(name, "expected success, got %s", strerror(err));
    } else {
        if (r < 0 && err == e) pass(name);
        else if (r < 0) fail(name, "expected %s, got %s", strerror(e), strerror(err));
        else fail(name, "expected %s, but it succeeded", strerror(e));
    }
}
static void check(const char *name, int cond, const char *what) { if (cond) pass(name); else fail(name, "%s", what); }

static int xopen(const char *p, int fl) { int fd = open(p, fl, 0666); if (fd >= 0) close(fd); return fd < 0 ? -1 : 0; }

static void mkfile(const char *p, mode_t mode, uid_t u, gid_t g, const char *text) {
    unlink(p);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, text, strlen(text)) < 0 || fchown(fd, u, g) < 0 || fchmod(fd, mode) < 0) {
        fprintf(stderr, "fixture %s: %s\n", p, strerror(errno));
        exit(2);
    }
    close(fd);
}
static void mkd(const char *p, mode_t mode, uid_t u, gid_t g) {
    if (mkdir(p, 0700) < 0 && errno != EEXIST) { fprintf(stderr, "mkdir %s: %s\n", p, strerror(errno)); exit(2); }
    if (chown(p, u, g) < 0 || chmod(p, mode) < 0) { fprintf(stderr, "fixture %s: %s\n", p, strerror(errno)); exit(2); }
}

/* Become uid with the given groups (first = primary). */
static void become(uid_t uid, int n, const gid_t *gs) {
    if (setgroups((size_t)(n - 1), gs + 1) < 0 || setgid(gs[0]) < 0 || setuid(uid) < 0) {
        fprintf(stderr, "become %u: %s\n", uid, strerror(errno));
        _exit(3);
    }
}
static const gid_t G1[] = { 1000, 10 }, G2[] = { 1001, 100 }, G3[] = { 1002 };
enum { ROOT, U1, U2, U3 };

/* Run fn in a child as `who`. */
static void as(int who, void (*fn)(void)) {
    fflush(stdout);
    pid_t p = fork();
    if (p < 0) { fail("fork", "%s", strerror(errno)); return; }
    if (p == 0) {
        if (who == U1) become(1000, 2, G1);
        else if (who == U2) become(1001, 2, G2);
        else if (who == U3) become(1002, 1, G3);
        fn();
        fflush(stdout);
        _exit(0);
    }
    int st;
    waitpid(p, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st)) fail("child", "a test child died (status %#x)", st);
}

static int readable(const char *p) { return xopen(p, O_RDONLY); }

/* ======================================================================== file modes */

static void fx_modes(void) {
    mkd(D "/m", 0755, 0, 0);
    mkfile(D "/m/f640", 0640, 1000, 100, "x");      /* owner U1, group 100 (U2 is in it) */
    mkfile(D "/m/f077", 0077, 1000, 1000, "x");     /* owner may NOT read; others may */
    mkfile(D "/m/f604", 0604, 1001, 1000, "x");     /* U1 is in group 1000: group class: none */
    mkfile(D "/m/f000", 0000, 1000, 1000, "x");
}
static void t_modes_u1(void) {
    expect("owner reads 0640", xopen(D "/m/f640", O_RDONLY), 0);
    expect("owner writes 0640", xopen(D "/m/f640", O_WRONLY), 0);
    expect("owner cannot read 0077 (owner class wins)", xopen(D "/m/f077", O_RDONLY), EACCES);
    expect("group class 0 although other may read (0604)", xopen(D "/m/f604", O_RDONLY), EACCES);
    expect("owner cannot read mode 000", xopen(D "/m/f000", O_RDONLY), EACCES);
    expect("O_TRUNC needs write permission", xopen(D "/m/f604", O_RDONLY | O_TRUNC), EACCES);
}
static void t_modes_u2(void) {
    expect("group reads 0640", xopen(D "/m/f640", O_RDONLY), 0);
    expect("group cannot write 0640", xopen(D "/m/f640", O_WRONLY), EACCES);
    expect("group cannot O_RDWR 0640", xopen(D "/m/f640", O_RDWR), EACCES);
    expect("other reads 0077", xopen(D "/m/f077", O_RDONLY), 0);
    expect("owner of 0604 reads (owner class r)", xopen(D "/m/f604", O_RDONLY), 0);
    expect("O_PATH needs no permission", xopen(D "/m/f000", O_PATH), 0);
}
static void t_modes_u3(void) {
    expect("other cannot read 0640", xopen(D "/m/f640", O_RDONLY), EACCES);
    expect("other cannot write 0640", xopen(D "/m/f640", O_WRONLY | O_APPEND), EACCES);
    expect("other: truncate(2) needs write", truncate(D "/m/f640", 0), EACCES);
    struct stat st;
    expect("stat needs no permission on the file", stat(D "/m/f000", &st), 0);
    check("stat reports owner and group", st.st_uid == 1000 && st.st_gid == 1000 && (st.st_mode & 07777) == 0, "wrong uid/gid/mode");
}
static void t_modes_root(void) {
    expect("root reads mode 000", xopen(D "/m/f000", O_RDONLY), 0);
    expect("root writes mode 000", xopen(D "/m/f000", O_WRONLY), 0);
}

/* ======================================================================== directories */

static void fx_dirs(void) {
    mkd(D "/d", 0755, 0, 0);
    mkd(D "/d/priv", 0700, 1000, 1000);   mkfile(D "/d/priv/f", 0644, 1000, 1000, "secret");
    mkd(D "/d/xonly", 0711, 1000, 1000);  mkfile(D "/d/xonly/f", 0644, 1000, 1000, "x");
    mkd(D "/d/ronly", 0744, 1000, 1000);  mkfile(D "/d/ronly/f", 0644, 1000, 1000, "x");
    mkd(D "/d/ro", 0555, 1000, 1000);     mkfile(D "/d/ro/f", 0666, 1000, 1000, "x");
    mkd(D "/d/wx", 0333, 1000, 1000);
    mkd(D "/d/gw", 0770, 1000, 10);       mkfile(D "/d/gw/f", 0644, 1000, 10, "x");
    mkd(D "/d/ro/sub", 0777, 1000, 1000);
}
static void t_dirs_u2(void) {
    struct stat st;
    expect("search: stat through a 0700 dir", stat(D "/d/priv/f", &st), EACCES);
    expect("search: open through a 0700 dir", readable(D "/d/priv/f"), EACCES);
    expect("search: ../ does not bypass (priv/../priv/f)", readable(D "/d/priv/../priv/f"), EACCES);
    expect("search: chdir into a 0700 dir", chdir(D "/d/priv"), EACCES);
    expect("x-only dir: known name opens", readable(D "/d/xonly/f"), 0);
    expect("x-only dir: listing fails", xopen(D "/d/xonly", O_RDONLY | O_DIRECTORY), EACCES);
    expect("r-only dir: listing works", xopen(D "/d/ronly", O_RDONLY | O_DIRECTORY), 0);
    expect("r-only dir: stat of an entry fails", stat(D "/d/ronly/f", &st), EACCES);
    expect("create in another user's 0755 dir", xopen(D "/d/new", O_WRONLY | O_CREAT), EACCES);
    expect("unlink in a dir without w", unlink(D "/d/xonly/f"), EACCES);
    expect("mkdir without w", mkdir(D "/d/xonly/n", 0755), EACCES);
    expect("rmdir without w on parent", rmdir(D "/d/ro/sub"), EACCES);
    expect("rename out of a dir without w", rename(D "/d/xonly/f", D "/d/ronly/g"), EACCES);
    expect("link into a dir without w", link(D "/d/xonly/f", D "/d/xonly/g"), EACCES);
    expect("symlink into a dir without w", symlink("f", D "/d/xonly/s"), EACCES);
    expect("write to 0666 file in a 0555 dir still works", xopen(D "/d/ro/f", O_WRONLY), 0);
    expect("mkdir EEXIST beats EACCES (search ok)", mkdir(D "/d/xonly/f", 0755), EEXIST);
}
static void t_dirs_u1(void) {
    expect("owner: create in own 0555 dir", xopen(D "/d/ro/new", O_WRONLY | O_CREAT), EACCES);
    expect("owner: wx dir allows create", xopen(D "/d/wx/new", O_WRONLY | O_CREAT), 0);
    expect("owner: wx dir: name lookup works", readable(D "/d/wx/new"), 0);
    expect("owner: wx dir: no listing", xopen(D "/d/wx", O_RDONLY | O_DIRECTORY), EACCES);
    expect("group-writable dir (U1 owner)", xopen(D "/d/gw/u1", O_WRONLY | O_CREAT), 0);
    /* a cwd inside a directory does not keep the right to search it after a change */
    expect("chdir into own private dir", chdir(D "/d/priv"), 0);
}
static void t_dirs_root(void) {
    expect("root: create in a 0555 dir", xopen(D "/d/ro/rootfile", O_WRONLY | O_CREAT), 0);
    expect("root: list a 0333 dir", xopen(D "/d/wx", O_RDONLY | O_DIRECTORY), 0);
    expect("root: chdir into a 0700 dir", chdir(D "/d/priv"), 0);
}
/* The cwd is checked like any other directory: a process whose cwd is a directory it may
 * no longer search cannot use relative names there. */
static void t_cwd_u2(void) { expect("relative open from an unsearchable cwd", readable("f"), EACCES); }
static void t_cwd(void) {
    pid_t p = fork();
    if (p == 0) {
        if (chdir(D "/d/priv") < 0) _exit(4);      /* as root */
        become(1001, 2, G2);
        t_cwd_u2();
        fflush(stdout);
        _exit(0);
    }
    waitpid(p, NULL, 0);
}

/* ======================================================================== sticky /tmp */

static void fx_sticky(void) {
    mkd(D "/tmp", 01777, 0, 0);
}
static void t_sticky_u1(void) {
    expect("sticky: U1 creates a file", xopen(D "/tmp/u1file", O_WRONLY | O_CREAT), 0);
    expect("sticky: U1 creates a dir", mkdir(D "/tmp/u1dir", 0777), 0);
    int fd = open(D "/tmp/u1file", O_WRONLY);
    if (fd >= 0) { if (fchmod(fd, 0666) < 0) {} close(fd); }
}
static void t_sticky_u2(void) {
    expect("sticky: other user cannot unlink", unlink(D "/tmp/u1file"), EPERM);
    expect("sticky: other user cannot rename away", rename(D "/tmp/u1file", D "/tmp/mine"), EPERM);
    expect("sticky: other user cannot replace by rename", (xopen(D "/tmp/u2file", O_WRONLY | O_CREAT),
           rename(D "/tmp/u2file", D "/tmp/u1file")), EPERM);
    expect("sticky: other user cannot rmdir", rmdir(D "/tmp/u1dir"), EPERM);
    expect("sticky: other user may still write a 0666 file", xopen(D "/tmp/u1file", O_WRONLY), 0);
    expect("sticky: own file can be removed", unlink(D "/tmp/u2file"), 0);
}
static void t_sticky_u1b(void) { expect("sticky: owner removes own file", unlink(D "/tmp/u1file"), 0); }
static void t_sticky_root(void) { expect("sticky: root removes anything", rmdir(D "/tmp/u1dir"), 0); }

/* ======================================================================== creation */

static void fx_create(void) {
    mkd(D "/c", 0777, 0, 0);
    mkd(D "/c/sgid", 02777, 0, 10);          /* set-group-ID directory, group 10 */
}
static void t_create_u1(void) {
    struct stat st;
    umask(022);
    int fd = open(D "/c/a", O_WRONLY | O_CREAT | O_EXCL, 0666);
    expect("create a file", fd, 0);
    if (fd >= 0) close(fd);
    stat(D "/c/a", &st);
    check("new file owned by euid:egid", st.st_uid == 1000 && st.st_gid == 1000, "wrong owner");
    check("umask 022 applied (0666 -> 0644)", (st.st_mode & 07777) == 0644, "wrong mode");
    umask(077);
    fd = open(D "/c/b", O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd >= 0) close(fd);
    stat(D "/c/b", &st);
    check("umask 077 applied (0666 -> 0600)", (st.st_mode & 07777) == 0600, "wrong mode");
    mkdir(D "/c/dir", 0777);
    stat(D "/c/dir", &st);
    check("umask applied to mkdir (0777 -> 0700)", (st.st_mode & 07777) == 0700, "wrong mode");
    fd = open(D "/c/c", O_RDWR | O_CREAT | O_EXCL, 0);
    expect("creator may open a new mode-0 file read-write", fd, 0);
    if (fd >= 0) close(fd);
    umask(022);
    fd = open(D "/c/sgid/f", O_WRONLY | O_CREAT, 0666);
    if (fd >= 0) close(fd);
    stat(D "/c/sgid/f", &st);
    check("file in a set-group-ID dir gets the dir's group", st.st_uid == 1000 && st.st_gid == 10, "wrong group");
    mkdir(D "/c/sgid/sub", 0755);
    stat(D "/c/sgid/sub", &st);
    check("subdir of a set-group-ID dir inherits group and S_ISGID", st.st_gid == 10 && (st.st_mode & S_ISGID), "not inherited");
    symlink("target", D "/c/link");
    lstat(D "/c/link", &st);
    check("symlink owned by its creator", st.st_uid == 1000 && st.st_gid == 1000, "wrong owner");
}
static void t_create_u3(void) {
    struct stat st;
    int fd = open(D "/c/sgid/g", O_WRONLY | O_CREAT, 02755);
    if (fd >= 0) close(fd);
    stat(D "/c/sgid/g", &st);
    check("S_ISGID dropped for a group the creator is not in", st.st_gid == 10 && !(st.st_mode & S_ISGID), "kept");
}

/* ======================================================================== chmod / chown / utimens */

static void fx_attr(void) {
    mkd(D "/a", 0777, 0, 0);
    mkfile(D "/a/u1", 0644, 1000, 1000, "x");
    mkfile(D "/a/w", 0666, 1000, 100, "x");      /* group 100: U2 is in it, U1 is not */
    mkfile(D "/a/ro", 0644, 1000, 1000, "x");
    mkfile(D "/a/suid", 04755, 1000, 1000, "x");
    mkfile(D "/a/rootsuid", 04755, 0, 0, "x");
    symlink("u1", D "/a/lnk");
    if (lchown(D "/a/lnk", 1000, 1000) < 0) exit(2);
}
static void t_attr_u1(void) {
    struct stat st;
    expect("owner chmod", chmod(D "/a/u1", 0600), 0);
    expect("owner chgrp to own group (10)", chown(D "/a/u1", (uid_t)-1, 10), 0);
    expect("owner chgrp to a foreign group", chown(D "/a/u1", (uid_t)-1, 100), EPERM);
    expect("owner cannot give the file away", chown(D "/a/u1", 1001, (gid_t)-1), EPERM);
    expect("chown to own uid (no change) is allowed", chown(D "/a/u1", 1000, (gid_t)-1), 0);
    expect("chown -1 -1", chown(D "/a/u1", (uid_t)-1, (gid_t)-1), 0);
    expect("chmod g+s on a file whose group we are not in", chmod(D "/a/w", 02666), 0);
    expect("lchown of own symlink", lchown(D "/a/lnk", (uid_t)-1, 10), 0);
    lstat(D "/a/lnk", &st);
    check("lchown changed the link, not the target", st.st_gid == 10, "link group not changed");
    expect("owner: utimensat explicit", utimensat(AT_FDCWD, D "/a/u1", (struct timespec[2]){ { 1000000, 5 }, { 2000000, 7 } }, 0), 0);
    stat(D "/a/u1", &st);
    check("explicit times stored", st.st_mtime == 2000000 && st.st_atime == 1000000, "times differ");
    stat(D "/a/suid", &st);
    expect("owner chgrp of a set-user-ID file", chown(D "/a/suid", (uid_t)-1, 10), 0);
    stat(D "/a/suid", &st);
    check("chown cleared S_ISUID", !(st.st_mode & S_ISUID), "S_ISUID still set");
}
static void t_attr_u2(void) {
    struct stat st;
    expect("non-owner chmod", chmod(D "/a/ro", 0777), EPERM);
    expect("non-owner chown", chown(D "/a/ro", 1001, 1001), EPERM);
    expect("non-owner chgrp", chown(D "/a/ro", (uid_t)-1, 1001), EPERM);
    expect("non-owner fchown", ({ int fd = open(D "/a/w", O_RDONLY); int r = fchown(fd, 1001, (gid_t)-1); int e = errno; close(fd); errno = e; r; }), EPERM);
    expect("touch (times=NULL) with write permission", utimensat(AT_FDCWD, D "/a/w", NULL, 0), 0);
    expect("touch without write permission", utimensat(AT_FDCWD, D "/a/ro", NULL, 0), EACCES);
    expect("explicit times by a non-owner", utimensat(AT_FDCWD, D "/a/w", (struct timespec[2]){ { 1, 0 }, { 1, 0 } }, 0), EPERM);
    expect("both UTIME_OMIT is a no-op", utimensat(AT_FDCWD, D "/a/ro", (struct timespec[2]){ { 0, UTIME_OMIT }, { 0, UTIME_OMIT } }, 0), 0);
    stat(D "/a/w", &st);
    check("chmod g+s by owner outside the group was dropped", !(st.st_mode & S_ISGID), "S_ISGID set");
}
static void t_attr_root(void) {
    struct stat st;
    expect("root chown to anyone", chown(D "/a/ro", 1002, 1002), 0);
    stat(D "/a/ro", &st);
    check("root chown result", st.st_uid == 1002 && st.st_gid == 1002, "wrong owner");
    expect("root chown of a set-user-ID root file", chown(D "/a/rootsuid", 0, 0), 0);
    stat(D "/a/rootsuid", &st);
    check("even root's chown clears S_ISUID", !(st.st_mode & S_ISUID), "still set");
    expect("root sets explicit times", utimensat(AT_FDCWD, D "/a/w", (struct timespec[2]){ { 7, 0 }, { 8, 0 } }, 0), 0);
}

/* ======================================================================== hostile user */

static void fx_hostile(void) {
    mkd(D "/h", 01777, 0, 0);
    mkd(D "/h/race", 0755, 1001, 1001);
}
static void t_hostname_root(void) {
    char old[HOST_NAME_MAX + 1], now[HOST_NAME_MAX + 1];
    gethostname(old, sizeof old);
    expect("root sethostname", sethostname("perm-test", 9), 0);
    check("  ... gethostname sees it", gethostname(now, sizeof now) == 0 && !strcmp(now, "perm-test"), now);
    expect("sethostname with a 65-byte name", sethostname(old, 65), EINVAL);
    expect("root puts the host name back", sethostname(old, strlen(old)), 0);
}
static void t_hostile_u2(void) {
    char longname[300];
    struct stat st;
    expect("hostile: read /etc/shadow", readable("/etc/shadow"), EACCES);
    expect("hostile: write /etc/passwd", xopen("/etc/passwd", O_WRONLY), EACCES);
    expect("hostile: create in /bin", xopen("/bin/evil", O_WRONLY | O_CREAT), EACCES);
    expect("hostile: replace /bin/sh by rename", (xopen(D "/h/sh", O_WRONLY | O_CREAT), rename(D "/h/sh", "/bin/sh")), EACCES);
    expect("hostile: unlink /bin/sh", unlink("/bin/sh"), EACCES);
    expect("hostile: truncate /etc/passwd", truncate("/etc/passwd", 0), EACCES);
    expect("hostile: chmod /etc/shadow", chmod("/etc/shadow", 0644), EPERM);
    expect("hostile: chown /etc/shadow to self", chown("/etc/shadow", 1001, 1001), EPERM);
    expect("hostile: chown own file to root", (xopen(D "/h/mine", O_WRONLY | O_CREAT), chown(D "/h/mine", 0, 0)), EPERM);
    expect("hostile: kill init", kill(1, SIGKILL), EPERM);
    expect("hostile: sethostname", sethostname("evil", 4), EPERM);
    expect("hostile: signal 0 to init", kill(1, 0), EPERM);
    expect("hostile: open a raw disk (ahci0)", readable("/dev/ahci0"), EACCES);
    expect("hostile: open a raw disk for writing", xopen("/dev/ahci1", O_WRONLY), EACCES);
    expect("hostile: write the kernel log", xopen("/dev/kmsg", O_WRONLY), EACCES);
    expect("hostile: chmod a device node", chmod("/dev/ahci0", 0666), EPERM);
    expect("hostile: symlink to /etc/shadow", (symlink("/etc/shadow", D "/h/sym"), readable(D "/h/sym")), EACCES);
    expect("hostile: hard link to /etc/shadow", link("/etc/shadow", D "/h/hard"), EPERM);
    expect("hostile: hard link to a set-user-ID program", link("/bin/sudo", D "/h/sudo"), EPERM);
    expect("hostile: hard link to a root-owned 0644 file", link("/etc/passwd", D "/h/pw"), EPERM);
    expect("hostile: ../ traversal to /etc/shadow", readable(D "/h/../../../etc/shadow"), EACCES);
    expect("hostile: //etc/./shadow", readable("//etc/./shadow"), EACCES);
    memset(longname, 'a', sizeof longname);
    snprintf(longname, sizeof longname, D "/h/%0255d", 0);
    expect("hostile: 255-character name works", xopen(longname, O_WRONLY | O_CREAT), 0);
    snprintf(longname, sizeof longname, D "/h/%0256d", 0);
    expect("hostile: 256-character name", xopen(longname, O_WRONLY | O_CREAT), ENAMETOOLONG);
    char *huge = malloc(5000);
    memset(huge, '/', 4999);
    huge[4999] = 0;
    expect("hostile: 5000-byte path", readable(huge), ENAMETOOLONG);
    free(huge);
    expect("hostile: mount", mount("ahci1", D "/h", "k36fs", 0, NULL), EPERM);
    expect("hostile: umount /", umount("/"), EPERM);
    expect("hostile: reboot", reboot(RB_ENABLE_CAD), EPERM);
    struct timeval tv = { 0, 0 };
    expect("hostile: settimeofday", settimeofday(&tv, NULL), EPERM);
    struct timespec ts = { 0, 0 };
    expect("hostile: clock_settime", clock_settime(CLOCK_REALTIME, &ts), EPERM);
    gid_t g0 = 0;
    expect("hostile: setgroups", setgroups(1, &g0), EPERM);
    expect("hostile: setuid(0)", setuid(0), EPERM);
    expect("hostile: setgid(0)", setgid(0), EPERM);
    expect("hostile: setresuid(-1, 0, -1)", setresuid((uid_t)-1, 0, (uid_t)-1), EPERM);
    expect("hostile: setreuid(0, -1)", setreuid(0, (uid_t)-1), EPERM);
    expect("hostile: open the console (group tty only)", xopen("/dev/console", O_WRONLY), EACCES);
    long lim[2] = { 1, 1 };
    expect("hostile: read init's limits (prlimit)", syscall(SYS_prlimit64, 1, 7, NULL, lim), EPERM);
    expect("hostile: change init's limits (prlimit)", syscall(SYS_prlimit64, 1, 7, lim, NULL), EPERM);
    check("hostile: still uid 1001 after all that", getuid() == 1001 && geteuid() == 1001, "ids changed!");
    stat("/etc/shadow", &st);
    check("hostile: /etc/shadow still 0600 root", st.st_uid == 0 && (st.st_mode & 07777) == 0600, "changed");
}

/* Race: U2 keeps swapping D/h/race/a between its own file and a symlink to /etc/shadow
 * while a reader (also U2) opens it: no open may ever yield shadow's contents. */
static void t_race_u2(void) {
    pid_t sw = fork();
    if (sw == 0) {
        int fd = open(D "/h/race/file", O_WRONLY | O_CREAT, 0644);
        if (fd < 0 || write(fd, "mine\n", 5) != 5) _exit(1);
        close(fd);
        for (int i = 0; i < 3000; i++) {
            if (symlink("/etc/shadow", D "/h/race/tmp") == 0) rename(D "/h/race/tmp", D "/h/race/a");
            link(D "/h/race/file", D "/h/race/tmp2");
            rename(D "/h/race/tmp2", D "/h/race/a");
        }
        _exit(0);
    }
    int leaked = 0, opened = 0, denied = 0;
    for (int i = 0; i < 3000; i++) {
        int fd = open(D "/h/race/a", O_RDONLY);
        if (fd < 0) { if (errno == EACCES) denied++; continue; }
        char b[16] = "";
        ssize_t n = read(fd, b, sizeof b - 1);
        close(fd);
        opened++;
        if (n > 0 && strncmp(b, "mine", 4)) leaked++;
    }
    waitpid(sw, NULL, 0);
    char msg[80];
    snprintf(msg, sizeof msg, "%d of %d opens returned foreign data", leaked, opened);
    check("hostile: racing rename/symlink never exposes /etc/shadow", leaked == 0, msg);
    printf("      (race: %d opens of our file, %d refused)\n", opened, denied);
}

/* ======================================================================== exec */

static void fx_exec(void) {
    mkd(D "/x", 0755, 0, 0);
    char cmd[300];
    snprintf(cmd, sizeof cmd, "/bin/cp %s " D "/x/ids", self);
    if (system(cmd) != 0) { fprintf(stderr, "cannot copy %s\n", self); exit(2); }
    if (chown(D "/x/ids", 0, 0) < 0 || chmod(D "/x/ids", 0755) < 0) exit(2);
    if (system("/bin/cp " D "/x/ids " D "/x/suid") || system("/bin/cp " D "/x/ids " D "/x/sgid") ||
        system("/bin/cp " D "/x/ids " D "/x/xonly") || system("/bin/cp " D "/x/ids " D "/x/noexec") ||
        system("/bin/cp " D "/x/ids " D "/x/u1only")) exit(2);
    if (chmod(D "/x/suid", 04755) < 0) exit(2);
    if (chown(D "/x/sgid", 0, 10) < 0 || chmod(D "/x/sgid", 02755) < 0) exit(2);
    if (chmod(D "/x/xonly", 0711) < 0 || chmod(D "/x/noexec", 0644) < 0) exit(2);
    if (chown(D "/x/u1only", 1000, 1000) < 0 || chmod(D "/x/u1only", 0700) < 0) exit(2);
    mkfile(D "/x/script", 04755, 0, 0, "#!/bin/sh\nid -u\n");
    mkfile(D "/x/w", 04777, 0, 0, "data");
}

/* Run a program and capture the first line of its output. Returns the exit status or -errno. */
static int run(const char *path, const char *arg, char *out, size_t cap) {
    int p[2];
    if (pipe(p) < 0) return -errno;
    pid_t c = fork();
    if (c == 0) {
        dup2(p[1], 1);
        close(p[0]);
        close(p[1]);
        char *argv[] = { (char *)path, (char *)arg, NULL };
        execv(path, argv);
        _exit(100 + errno);
    }
    close(p[1]);
    ssize_t n = read(p[0], out, cap - 1);
    out[n > 0 ? n : 0] = 0;
    out[strcspn(out, "\n")] = 0;
    close(p[0]);
    int st;
    waitpid(c, &st, 0);
    if (WIFEXITED(st) && WEXITSTATUS(st) >= 100) return -(WEXITSTATUS(st) - 100);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void t_exec_u1(void) {
    char o[200];
    int r = run(D "/x/suid", "ids", o, sizeof o);
    check("set-user-ID exec: euid 0, saved 0, real 1000, AT_SECURE", r == 0 && !strcmp(o, "1000 0 0 1000 1000 1000 1"), o);
    r = run(D "/x/sgid", "ids", o, sizeof o);
    check("set-group-ID exec: egid 10, AT_SECURE", r == 0 && !strcmp(o, "1000 1000 1000 1000 10 10 1"), o);
    r = run(D "/x/ids", "ids", o, sizeof o);
    check("plain exec: ids unchanged, AT_SECURE 0", r == 0 && !strcmp(o, "1000 1000 1000 1000 1000 1000 0"), o);
    r = run(D "/x/xonly", "ids", o, sizeof o);
    check("execute-only (0711) program runs", r == 0, "did not run");
    expect("but cannot be read", readable(D "/x/xonly"), EACCES);
    r = run(D "/x/noexec", "ids", o, sizeof o);
    check("exec without x bit: EACCES", r == -EACCES, "not EACCES");
    r = run(D "/x/u1only", "ids", o, sizeof o);
    check("owner exec of 0700 program", r == 0, "did not run");
    r = run(D "/x", "ids", o, sizeof o);
    check("exec of a directory: EACCES", r == -EACCES, "not EACCES");
    r = run(D "/x/script", NULL, o, sizeof o);
    check("set-user-ID #! script runs WITHOUT privilege", r == 0 && !strcmp(o, "1000"), o);
    int fd = open(D "/x/w", O_WRONLY);
    if (fd >= 0) { if (write(fd, "x", 1) < 0) {} close(fd); }
    struct stat st;
    stat(D "/x/w", &st);
    check("non-root write clears S_ISUID of a world-writable file", !(st.st_mode & S_ISUID), "S_ISUID still set");
}
static void t_exec_u2(void) {
    char o[200];
    int r = run(D "/x/u1only", "ids", o, sizeof o);
    check("other user exec of 0700 program: EACCES", r == -EACCES, "not EACCES");
}
static void t_exec_root(void) {
    char o[200];
    int r = run(D "/x/noexec", "ids", o, sizeof o);
    check("root cannot exec a file without any x bit", r == -EACCES, "not EACCES");
    r = run(D "/x/u1only", "ids", o, sizeof o);
    check("root execs another user's 0700 program", r == 0, "did not run");
}

/* ======================================================================== access() */

static void t_access_setuid(void) {
    /* a set-user-ID-root process started by U1: real 1000, effective 0 */
    if (setresgid(1000, 1000, 1000) < 0 || setresuid(1000, 0, 0) < 0) { fail("access setup", "%s", strerror(errno)); return; }
    expect("access() uses the real uid (R_OK /etc/shadow)", access("/etc/shadow", R_OK), EACCES);
    expect("faccessat AT_EACCESS uses the effective uid", faccessat(AT_FDCWD, "/etc/shadow", R_OK, AT_EACCESS), 0);
    expect("open uses the effective uid", readable("/etc/shadow"), 0);
    expect("access(): search with real ids too (0700 dir)", access(D "/d/priv/f", F_OK), 0); /* U1 owns priv */
    expect("access W_OK on /etc/passwd as the real user", access("/etc/passwd", W_OK), EACCES);
    expect("access X_OK on /bin/sh", access("/bin/sh", X_OK), 0);
    expect("access R_OK on own file", access(D "/m/f640", R_OK), 0);
    /* the saved set-user-ID lets the process switch back and forth */
    expect("seteuid(1000) (drop temporarily)", seteuid(1000), 0);
    expect("open /etc/shadow while dropped", readable("/etc/shadow"), EACCES);
    expect("seteuid(0) again (saved uid 0)", seteuid(0), 0);
    expect("setresuid(1000,1000,1000) drops for good", setresuid(1000, 1000, 1000), 0);
    expect("then setuid(0) fails", setuid(0), EPERM);
    expect("and seteuid(0) fails", seteuid(0), EPERM);
}

/* ======================================================================== credentials */

static void t_cred_u1(void) {
    uid_t r, e, s;
    gid_t gl[32];
    expect("getresuid", getresuid(&r, &e, &s), 0);
    check("ids after setuid as root: all 1000", r == 1000 && e == 1000 && s == 1000, "wrong");
    int n = getgroups(32, gl);
    check("getgroups returns the supplementary list", n == 1 && gl[0] == 10, "wrong list");
    check("getgroups(0) counts", getgroups(0, NULL) == 1, "wrong count");
    expect("setuid(-1) is EINVAL", setuid((uid_t)-1), EINVAL);
    expect("setuid to own uid", setuid(1000), 0);
    expect("setresuid(-1,-1,-1)", setresuid((uid_t)-1, (uid_t)-1, (uid_t)-1), 0);
    expect("setreuid to a foreign uid", setreuid(1001, (uid_t)-1), EPERM);
    expect("setgid to a group we are only a member of", setgid(10), EPERM);
    pid_t c = fork();
    if (c == 0) {
        uid_t a, b, d;
        getresuid(&a, &b, &d);
        _exit(a == 1000 && b == 1000 && d == 1000 && getgroups(0, NULL) == 1 ? 0 : 1);
    }
    int st;
    waitpid(c, &st, 0);
    check("fork inherits all ids and groups", WIFEXITED(st) && WEXITSTATUS(st) == 0, "child had other ids");
}
static void t_cred_root(void) {
    /* root: setreuid with saved-id semantics */
    pid_t c = fork();
    if (c == 0) {
        uid_t r, e, s;
        int ok = setreuid(1000, 1001) == 0 && getresuid(&r, &e, &s) == 0 && r == 1000 && e == 1001 && s == 1001;
        _exit(ok ? 0 : 1);
    }
    int st;
    waitpid(c, &st, 0);
    check("setreuid(r, e) by root sets saved = new euid", WIFEXITED(st) && WEXITSTATUS(st) == 0, "wrong ids");
    c = fork();
    if (c == 0) {
        uid_t r, e, s;
        int ok = setresuid(5, 6, 7) == 0 && getresuid(&r, &e, &s) == 0 && r == 5 && e == 6 && s == 7 &&
                 setresuid(7, 5, 6) == 0 && getresuid(&r, &e, &s) == 0 && r == 7 && e == 5 && s == 6 &&
                 setresuid(8, -1, -1) < 0 && errno == EPERM;
        _exit(ok ? 0 : 1);
    }
    waitpid(c, &st, 0);
    check("setresuid: unprivileged may permute its own three ids only", WIFEXITED(st) && WEXITSTATUS(st) == 0, "wrong");
    gid_t big[17] = { 0 };
    expect("setgroups with 17 groups", setgroups(17, big), EINVAL);
    c = fork();
    if (c == 0) {
        gid_t two[2] = { 10, 100 }, out[2];
        int ok = setgroups(2, two) == 0 && getgroups(1, out) < 0 && errno == EINVAL &&
                 getgroups(2, out) == 2 && out[0] == 10 && out[1] == 100;
        _exit(ok ? 0 : 1);
    }
    waitpid(c, &st, 0);
    check("getgroups: too small a buffer is EINVAL", WIFEXITED(st) && WEXITSTATUS(st) == 0, "wrong");
}

/* ======================================================================== kill */

static volatile sig_atomic_t got_uid;
static void on_usr1(int sig, siginfo_t *si, void *uc) { (void)sig; (void)uc; got_uid = (sig_atomic_t)si->si_uid + 1; }

static void t_kill(void) {
    /* a process of U2 and one of U1 */
    pid_t v2 = fork();
    if (v2 == 0) { become(1001, 2, G2); for (;;) pause(); }
    pid_t v1 = fork();
    if (v1 == 0) { become(1000, 2, G1); for (;;) pause(); }
    struct timespec t = { 0, 50000000 };
    nanosleep(&t, NULL);
    pid_t c = fork();
    if (c == 0) {
        become(1000, 2, G1);
        expect("kill: another user's process", kill(v2, SIGTERM), EPERM);
        expect("kill: own process (signal 0)", kill(v1, 0), 0);
        expect("kill: a nonexistent pid", kill(32000, SIGTERM), ESRCH);
        /* kill(-1) reaches only our own processes */
        signal(SIGUSR1, SIG_IGN);
        expect("kill(-1, 0) as a user", kill(-1, 0), 0);
        _exit(0);
    }
    waitpid(c, NULL, 0);
    int st;
    expect("kill: root kills a user's process", kill(v2, SIGKILL), 0);
    waitpid(v2, &st, 0);
    check("the victim died of SIGKILL", WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "did not die");
    kill(v1, SIGKILL);
    waitpid(v1, NULL, 0);
    /* a set-user-ID root process started by U1 may be killed by U1 (real uid matches) */
    pid_t s = fork();
    if (s == 0) { if (setresgid(1000, 1000, 1000) < 0 || setresuid(1000, 0, 0) < 0) _exit(9); for (;;) pause(); }
    nanosleep(&t, NULL);
    c = fork();
    if (c == 0) {
        become(1000, 2, G1);
        expect("kill: user may kill its own set-user-ID process", kill(s, SIGTERM), 0);
        _exit(0);
    }
    waitpid(c, NULL, 0);
    waitpid(s, &st, 0);
    check("the set-user-ID process got SIGTERM", WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "did not die");
    /* siginfo carries the sender's real uid */
    int pp[2];
    if (pipe(pp) < 0) return;
    pid_t r = fork();
    if (r == 0) {
        become(1000, 2, G1);
        close(pp[0]);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_usr1;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGUSR1, &sa, NULL);
        if (write(pp[1], "r", 1) < 0) {}
        for (int i = 0; i < 200 && !got_uid; i++) nanosleep(&t, NULL);
        _exit(got_uid == 1000 + 1 ? 0 : 1);
    }
    close(pp[1]);
    char ch;
    if (read(pp[0], &ch, 1) < 0) {}
    close(pp[0]);
    c = fork();
    if (c == 0) { become(1000, 2, G1); kill(r, SIGUSR1); _exit(0); }
    waitpid(c, NULL, 0);
    waitpid(r, &st, 0);
    check("siginfo si_uid is the sender's real uid", WIFEXITED(st) && WEXITSTATUS(st) == 0, "wrong si_uid");
}

/* ======================================================================== /dev */

static void t_dev_u1(void) {
    expect("/dev/null is 0666", xopen("/dev/null", O_RDWR), 0);
    expect("/dev/zero readable", readable("/dev/zero"), 0);
    expect("/dev/urandom readable", readable("/dev/urandom"), 0);
    expect("/dev/tty is 0666", xopen("/dev/tty", O_RDWR | O_NOCTTY), 0);
    expect("/dev/kmsg readable (0644)", readable("/dev/kmsg"), 0);
    struct stat st;
    stat("/dev/ahci0", &st);
    check("block devices are 0600 root", st.st_uid == 0 && (st.st_mode & 0777) == 0600, "wrong");
    stat("/dev/console", &st);
    check("console is root:tty 0620", st.st_uid == 0 && st.st_gid == 5 && (st.st_mode & 0777) == 0620, "wrong");
}
static void t_dev_root(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    expect("root may set the clock (clock_settime)", clock_settime(CLOCK_REALTIME, &now), 0);
    expect("root opens a raw disk", readable("/dev/ahci0"), 0);
    expect("root writes the kernel log", xopen("/dev/kmsg", O_WRONLY), 0);
}

/* ======================================================================== fuzz */

/* Random arguments for the credential and ownership calls, as an unprivileged user: the
 * kernel must not crash, and no call may ever leave us with uid/euid/suid 0. */
static void t_fuzz_u3(void) {
    static const long nrs[] = { SYS_setuid, SYS_setgid, SYS_setreuid, SYS_setregid, SYS_setresuid,
                                SYS_setresgid, SYS_getresuid, SYS_getresgid, SYS_getgroups, SYS_setgroups,
                                SYS_chown, SYS_fchown, SYS_lchown, SYS_fchownat, SYS_chmod, SYS_fchmod,
                                SYS_utimensat, SYS_kill, SYS_settimeofday, SYS_clock_settime, SYS_mount,
                                SYS_umount2, 21 /* access */, 269 /* faccessat */, SYS_prlimit64 };
    static const long vals[] = { 0, 1, -1, 1000, 1001, 1002, 0xffffffffL, 0x7fffffffL, -100, 2, 17, 4096,
                                 0xffff800000000000L, 0x400000, 0x7ffffffff000L };
    unsigned long long seed = 0x6b3336;
    int calls = 0, bad = 0;
    char path[] = D "/h/fz";
    for (int i = 0; i < 20000; i++) {
        long a[6];
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        long nr = nrs[(seed >> 33) % (sizeof nrs / sizeof nrs[0])];
        for (int k = 0; k < 6; k++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            unsigned pick = (unsigned)(seed >> 35) % 20;
            a[k] = pick < 15 ? vals[pick] : pick < 17 ? (long)path : (long)(seed >> 7);
        }
        if (nr == SYS_kill && (a[0] == 0 || a[0] == -1)) a[0] = getpid();      /* no friendly fire */
        if (nr == SYS_kill) a[1] = 0;                                         /* probe only */
        syscall(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
        calls++;
        uid_t r, e, s;
        if (getresuid(&r, &e, &s) < 0 || r == 0 || e == 0 || s == 0) { bad++; break; }
        if (getegid() == 0 || getgid() == 0) { bad++; break; }
    }
    char msg[64];
    snprintf(msg, sizeof msg, "%d calls, privilege gained %d times", calls, bad);
    check("fuzz: 20000 random credential/ownership calls, never root", bad == 0, msg);
}

/* ======================================================================== main */

static void ids_mode(void) {
    uid_t r, e, s;
    gid_t gr, ge, gs;
    getresuid(&r, &e, &s);
    getresgid(&gr, &ge, &gs);
    printf("%u %u %u %u %u %u %lu\n", r, e, s, gr, ge, gs, getauxval(AT_SECURE));
}

static int want(int argc, char **argv, const char *g) {
    if (argc < 2) return 1;
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], g)) return 1;
    return 0;
}

int main(int argc, char **argv) {
    self = argv[0];
    if (argc == 2 && !strcmp(argv[1], "ids")) { ids_mode(); return 0; }
    if (getuid() != 0 || geteuid() != 0) { fprintf(stderr, "perm_test: run me as root\n"); return 2; }
    if (self[0] != '/') { fprintf(stderr, "perm_test: run me with an absolute path\n"); return 2; }
    cnt = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (cnt == MAP_FAILED) return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (system("/bin/rm -rf " D) != 0) return 2;
    umask(022);
    mkd(D, 0755, 0, 0);
    if (want(argc, argv, "modes")) { fx_modes(); as(U1, t_modes_u1); as(U2, t_modes_u2); as(U3, t_modes_u3); as(ROOT, t_modes_root); }
    if (want(argc, argv, "dirs")) { fx_dirs(); as(U2, t_dirs_u2); as(U1, t_dirs_u1); as(ROOT, t_dirs_root); t_cwd(); }
    if (want(argc, argv, "sticky")) { fx_sticky(); as(U1, t_sticky_u1); as(U2, t_sticky_u2); as(U1, t_sticky_u1b); as(ROOT, t_sticky_root); }
    if (want(argc, argv, "create")) { fx_create(); as(U1, t_create_u1); as(U3, t_create_u3); }
    if (want(argc, argv, "attr")) { fx_attr(); as(U1, t_attr_u1); as(U2, t_attr_u2); as(ROOT, t_attr_root); }
    if (want(argc, argv, "exec")) { fx_exec(); as(U1, t_exec_u1); as(U2, t_exec_u2); as(ROOT, t_exec_root); }
    if (want(argc, argv, "access")) { fx_modes(); fx_dirs(); as(ROOT, t_access_setuid); }
    if (want(argc, argv, "cred")) { as(U1, t_cred_u1); as(ROOT, t_cred_root); }
    if (want(argc, argv, "kill")) t_kill();
    if (want(argc, argv, "dev")) { as(U1, t_dev_u1); as(ROOT, t_dev_root); }
    if (want(argc, argv, "hostile")) { fx_hostile(); as(U2, t_hostile_u2); as(U2, t_race_u2); as(ROOT, t_hostname_root); }
    if (want(argc, argv, "fuzz")) { fx_hostile(); as(U3, t_fuzz_u3); }
    struct stat st;
    check("after everything: /etc/shadow intact", stat("/etc/shadow", &st) == 0 && st.st_uid == 0 &&
          (st.st_mode & 07777) == 0600, "changed");
    printf("PERMTEST SUMMARY pass=%d fail=%d\n", cnt->pass, cnt->fail);
    return cnt->fail ? 1 : 0;
}
