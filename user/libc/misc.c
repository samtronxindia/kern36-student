/* misc.c - assorted small functions. */
#include <libgen.h>
#include <string.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <errno.h>
#include <locale.h>
#include <limits.h>
#include <pwd.h>
#include <sys/utsname.h>
#include <sys/stat.h>
#include <dirent.h>
#include <k36.h>
#include "internal.h"

/* POSIX basename/dirname: may modify the argument; "/usr/lib/" -> "lib", "/usr". */
char *basename(char *p) {
    if (!p || !*p) return ".";
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
    char *s = strrchr(p, '/');
    return s && s[1] ? s + 1 : p;
}

char *dirname(char *p) {
    if (!p || !*p) return ".";
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') n--;
    while (n > 0 && p[n - 1] != '/') n--;
    if (n == 0) return ".";
    while (n > 1 && p[n - 1] == '/') n--;
    p[n] = 0;
    return p;
}

/* The host name is the kernel's nodename, unless the kernel has none ("" or "(none)"),
 * in which case /etc/hostname is used. init sets the nodename from /etc/hostname at boot. */
int gethostname(char *name, size_t len) {
    struct utsname u;
    char buf[HOST_NAME_MAX + 1] = "";
    if (uname(&u) == 0 && u.nodename[0] && strcmp(u.nodename, "(none)")) {
        strlcpy(buf, u.nodename, sizeof buf);
    } else {
        int fd = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t r = read(fd, buf, sizeof buf - 1);
            close(fd);
            buf[r > 0 ? r : 0] = 0;
            buf[strcspn(buf, "\n")] = 0;
        }
        if (!buf[0]) strcpy(buf, "localhost");
    }
    if (strlen(buf) >= len) { errno = ENAMETOOLONG; return -1; }
    strcpy(name, buf);
    return 0;
}

long sysconf(int name) {
    switch (name) {
    case _SC_PAGESIZE: return (long)__page_size;
    case _SC_CLK_TCK: return 100;
    case _SC_OPEN_MAX: return OPEN_MAX;
    case _SC_ARG_MAX: return ARG_MAX;
    }
    errno = EINVAL;
    return -1;
}

int getpagesize(void) { return (int)__page_size; }

char *setlocale(int cat, const char *locale) {
    (void)cat;
    if (!locale || !*locale || !strcmp(locale, "C") || !strcmp(locale, "POSIX")) return "C";
    return 0;
}

/* The name of the device file of the terminal on fd: the character device in /dev (or
 * /dev/pts, for a Linux host) with the same device number. On kern36: /dev/tty1 ...
 * /dev/tty4 for the virtual consoles, /dev/console for init's console descriptors,
 * /dev/tty when opened by that name. */
static int find_dev(const char *dir, dev_t rdev, char *out, size_t cap) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        struct stat st;
        if (e->d_name[0] == '.') continue;
        if ((size_t)snprintf(out, cap, "%s/%s", dir, e->d_name) >= cap) continue;
        if (lstat(out, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == rdev) found = 1;
    }
    closedir(d);
    return found;
}

char *ttyname(int fd) {
    static char name[64];
    struct stat st;
    if (!isatty(fd)) return 0;
    if (fstat(fd, &st) < 0) return 0;
    if (find_dev("/dev", st.st_rdev, name, sizeof name) ||
        find_dev("/dev/pts", st.st_rdev, name, sizeof name))
        return name;
    errno = ENODEV;
    return 0;
}

char *getlogin(void) {
    struct passwd *pw = getpwuid(geteuid());
    return pw ? pw->pw_name : 0;
}

int k36_is_kern36(void) {
    struct utsname u;
    return uname(&u) == 0 && !strcmp(u.sysname, "kern36");
}
