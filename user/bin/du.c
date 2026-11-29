/* du - estimate file space usage.   du [-s] [-h] [-a] [-c] [-k] [PATH...]
 * Sizes are allocated blocks (st_blocks), in KiB by default or human-readable with -h.
 * A file with several hard links is counted once. -s prints only each argument's total,
 * -a also lists files, -c adds a grand total. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <err.h>
#include <sys/stat.h>
#include "util.h"

static int summary, human, all, total_line;
static int status;

/* inodes already counted (for hard links), as a simple growing array */
static struct seen { dev_t dev; ino_t ino; } *seen;
static size_t nseen, capseen;

static int already(const struct stat *st) {
    if (st->st_nlink < 2 || S_ISDIR(st->st_mode)) return 0;
    for (size_t i = 0; i < nseen; i++)
        if (seen[i].ino == st->st_ino && seen[i].dev == st->st_dev) return 1;
    if (nseen == capseen) { capseen = capseen ? capseen * 2 : 64; seen = xrealloc(seen, capseen * sizeof *seen); }
    seen[nseen].dev = st->st_dev;
    seen[nseen].ino = st->st_ino;
    nseen++;
    return 0;
}

static void show(unsigned long long blocks, const char *path) {
    if (human) {
        char b[32];
        human_size(blocks * 512, b, sizeof b);
        printf("%s\t%s\n", b, path);
    } else {
        printf("%llu\t%s\n", (blocks + 1) / 2, path);
    }
}

static unsigned long long walk(const char *path, int depth) {
    struct stat st;
    if (lstat(path, &st) < 0) { warn("cannot access '%s'", path); status = 1; return 0; }
    if (already(&st)) return 0;
    unsigned long long total = (unsigned long long)st.st_blocks;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) { warn("cannot read directory '%s'", path); status = 1; }
        else {
            struct dirent *e;
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char *p = path_join(path, e->d_name);
                total += walk(p, depth + 1);
                free(p);
            }
            closedir(d);
        }
        if (!summary || depth == 0) show(total, path);
    } else if ((all && !summary) || depth == 0) {
        show(total, path);
    }
    return total;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "shackx")) != -1) {
        switch (c) {
        case 's': summary = 1; break;
        case 'h': human = 1; break;
        case 'a': all = 1; break;
        case 'c': total_line = 1; break;
        case 'k': human = 0; break;
        case 'x': break;
        default: fprintf(stderr, "usage: du [-shack] [PATH...]\n"); return 1;
        }
    }
    unsigned long long grand = 0;
    if (optind >= argc) grand = walk(".", 0);
    for (int i = optind; i < argc; i++) grand += walk(argv[i], 0);
    if (total_line) show(grand, "total");
    return status;
}
