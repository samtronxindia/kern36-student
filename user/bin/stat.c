/* stat - show file status (GNU layout).   stat [-L] [-c FORMAT] FILE...
 * FORMAT sequences: %n name  %N quoted name (-> target)  %s size  %b blocks  %B block unit
 * %f raw mode (hex)  %a octal permissions  %A rwx permissions  %F file type  %h links
 * %i inode  %u/%U owner id/name  %g/%G group id/name  %d device  %o I/O block
 * %x/%y/%z access/modify/change time  %X/%Y/%Z the same in seconds  %% */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

static const char *type_name(mode_t m, off_t size) {
    if (S_ISREG(m)) return size ? "regular file" : "regular empty file";
    if (S_ISDIR(m)) return "directory";
    if (S_ISLNK(m)) return "symbolic link";
    if (S_ISCHR(m)) return "character special file";
    if (S_ISBLK(m)) return "block special file";
    if (S_ISFIFO(m)) return "fifo";
    if (S_ISSOCK(m)) return "socket";
    return "weird file";
}

static void fmt_time(const struct timespec *ts, char *buf, size_t cap) {
    struct tm tm;
    time_t t = ts->tv_sec;
    gmtime_r(&t, &tm);
    char d[40];
    strftime(d, sizeof d, "%Y-%m-%d %H:%M:%S", &tm);
    snprintf(buf, cap, "%s.%09ld +0000", d, ts->tv_nsec);
}

static void custom(const char *path, const struct stat *st, const char *f) {
    char buf[1100];
    for (; *f; f++) {
        if (*f == '\\' && f[1]) {
            f++;
            putchar(*f == 'n' ? '\n' : *f == 't' ? '\t' : *f);
            continue;
        }
        if (*f != '%' || !f[1]) { putchar(*f); continue; }
        f++;
        switch (*f) {
        case 'n': fputs(path, stdout); break;
        case 'N':
            printf("'%s'", path);
            if (S_ISLNK(st->st_mode)) {
                ssize_t n = readlink(path, buf, sizeof buf - 1);
                if (n >= 0) { buf[n] = 0; printf(" -> '%s'", buf); }
            }
            break;
        case 's': printf("%ld", (long)st->st_size); break;
        case 'b': printf("%ld", (long)st->st_blocks); break;
        case 'B': printf("512"); break;
        case 'f': printf("%x", st->st_mode); break;
        case 'a': printf("%o", st->st_mode & 07777); break;
        case 'A': mode_string(st->st_mode, buf); fputs(buf, stdout); break;
        case 'F': fputs(type_name(st->st_mode, st->st_size), stdout); break;
        case 'h': printf("%lu", (unsigned long)st->st_nlink); break;
        case 'i': printf("%lu", (unsigned long)st->st_ino); break;
        case 'u': printf("%u", st->st_uid); break;
        case 'U': fputs(user_name(st->st_uid), stdout); break;
        case 'g': printf("%u", st->st_gid); break;
        case 'G': fputs(group_name(st->st_gid), stdout); break;
        case 'd': printf("%lu", (unsigned long)st->st_dev); break;
        case 'o': printf("%ld", (long)st->st_blksize); break;
        case 'x': fmt_time(&st->st_atim, buf, sizeof buf); fputs(buf, stdout); break;
        case 'y': fmt_time(&st->st_mtim, buf, sizeof buf); fputs(buf, stdout); break;
        case 'z': fmt_time(&st->st_ctim, buf, sizeof buf); fputs(buf, stdout); break;
        case 'X': printf("%ld", (long)st->st_atim.tv_sec); break;
        case 'Y': printf("%ld", (long)st->st_mtim.tv_sec); break;
        case 'Z': printf("%ld", (long)st->st_ctim.tv_sec); break;
        case '%': putchar('%'); break;
        default: putchar('%'); putchar(*f); break;
        }
    }
    putchar('\n');
}

int main(int argc, char **argv) {
    int c, follow = 0;
    const char *format = 0;
    while ((c = getopt(argc, argv, "Lc:")) != -1) {
        if (c == 'L') follow = 1;
        else if (c == 'c') format = optarg;
        else { fprintf(stderr, "usage: stat [-L] [-c FORMAT] FILE...\n"); return 1; }
    }
    if (optind >= argc) { warnx("missing operand"); return 1; }
    int status = 0;
    for (int i = optind; i < argc; i++) {
        struct stat st;
        if ((follow ? stat(argv[i], &st) : lstat(argv[i], &st)) < 0) {
            warn("cannot statx '%s'", argv[i]);
            status = 1;
            continue;
        }
        if (format) { custom(argv[i], &st, format); continue; }
        char mode[11], a[64], m[64], ch[64], name[1100];
        mode_string(st.st_mode, mode);
        if (S_ISLNK(st.st_mode)) {
            char t[1024];
            ssize_t n = readlink(argv[i], t, sizeof t - 1);
            t[n > 0 ? n : 0] = 0;
            snprintf(name, sizeof name, "%s -> %s", argv[i], t);
        } else {
            snprintf(name, sizeof name, "%s", argv[i]);
        }
        fmt_time(&st.st_atim, a, sizeof a);
        fmt_time(&st.st_mtim, m, sizeof m);
        fmt_time(&st.st_ctim, ch, sizeof ch);
        printf("  File: %s\n", name);
        printf("  Size: %-15ld Blocks: %-10ld IO Block: %-6ld %s\n", (long)st.st_size, (long)st.st_blocks,
               (long)st.st_blksize, type_name(st.st_mode, st.st_size));
        char dev[32];
        snprintf(dev, sizeof dev, "%lxh/%lud", (unsigned long)st.st_dev, (unsigned long)st.st_dev);
        if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode))
            printf("Device: %-15s Inode: %-11lu Links: %-5lu Device type: %u,%u\n", dev, (unsigned long)st.st_ino,
                   (unsigned long)st.st_nlink, major(st.st_rdev), minor(st.st_rdev));
        else
            printf("Device: %-15s Inode: %-11lu Links: %lu\n", dev, (unsigned long)st.st_ino, (unsigned long)st.st_nlink);
        printf("Access: (%04o/%s)  Uid: (%5u/%8s)   Gid: (%5u/%8s)\n", st.st_mode & 07777, mode,
               st.st_uid, user_name(st.st_uid), st.st_gid, group_name(st.st_gid));
        printf("Access: %s\nModify: %s\nChange: %s\n Birth: -\n", a, m, ch);
    }
    return status;
}
