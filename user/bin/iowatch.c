/* iowatch - watch the disk while a program runs.
 *
 *   iowatch [-v] [-j] [-q] [-d SECONDS] CMD [ARG...]     run CMD and watch it (and children)
 *   iowatch [-v] [-j] [-q] [-d SECONDS] -p PID           a running process of yours
 *   sudo iowatch [-v] [-j] [-q] [-d SECONDS] -a [CMD...] every disk request of the system
 *
 * One line per disk request, when the disk has answered:
 *   [   5.120450] cat(14)      read   4 KiB at sector 2048 of ahci0p2: 85 us  (sequential)
 *   [   5.120712] cat(14)      read   4 KiB at sector 9016 of ahci0p2: 1.2 ms (jump of 6960 sectors)
 * "sequential" means the request starts where the previous one ended; a jump is what makes
 * a spinning disk slow (OSTEP chapter 37: seek and rotation). Writes also say which
 * process asked, flushes (cache barriers) are shown as such. A summary follows: requests,
 * sectors, time, and how many of them were sequential.
 *
 * -j adds the journal (OSTEP chapter 42, crash consistency): every K36FS transaction from
 * the first changed block to the checkpoint, with each disk request tagged [journal] or
 * [home]: the data goes to the journal first, then the commit record, and only then to its
 * home location. -q prints only the summary. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <k36_trace.h>
#include "watch.h"
#include "tracefmt_iosync.h"

#define KR(a, b) ((~0ULL >> (63 - (b))) & ~((1ULL << (a)) - 1))   /* kinds a to b */
static int verbose, quiet, journal;

struct devstate {
    char name[16];
    uint64_t next_lba;       /* where the previous request ended (sector) */
    int seen;
    uint64_t jfirst_bytes, jlen_bytes;   /* the journal area in bytes on this device, if known */
    int jknown;
};
#define MAXDEV 8
static struct devstate devs[MAXDEV];
static int ndevs;

static unsigned long nreq[4], nsect[4], nseq, nrandom;
static uint64_t total_ns[4], longest[4];
static unsigned long journal_writes, home_writes;

struct pidname { int pid; char comm[16]; };
static struct pidname pids[256];
static int npids;
static const char *pid_name(int pid) {
    for (int i = 0; i < npids; i++) if (pids[i].pid == pid) return pids[i].comm;
    return NULL;
}

static struct devstate *dev_of(const char *name) {
    for (int i = 0; i < ndevs; i++) if (!strcmp(devs[i].name, name)) return &devs[i];
    if (ndevs == MAXDEV) return &devs[MAXDEV - 1];
    struct devstate *d = &devs[ndevs++];
    memset(d, 0, sizeof *d);
    snprintf(d->name, sizeof d->name, "%s", name);
    return d;
}

static void stamp(uint64_t ns) {
    watch_printf("[%5lu.%06lu] ", (unsigned long)(ns / 1000000000), (unsigned long)(ns / 1000 % 1000000));
}

/* Where on the disk a write lands: "journal" or "home", once the journal's place is known. */
static const char *area(struct devstate *d, const struct k36_trace_event *e) {
    if (!d->jknown) return NULL;
    uint64_t off = e->u.blk.lba * e->u.blk.sector_bytes;
    return off >= d->jfirst_bytes && off < d->jfirst_bytes + d->jlen_bytes ? "journal" : "home";
}

static void on_blk_done(const struct k36_trace_event *e) {
    int op = e->u.blk.op;
    struct devstate *d = dev_of(e->u.blk.dev);
    nreq[op]++;
    total_ns[op] += e->u.blk.dur_ns;
    if (e->u.blk.dur_ns > longest[op]) longest[op] = e->u.blk.dur_ns;
    char note[80] = "", dur[32], sz[32];
    const char *where = NULL;
    if (op != K36TR_BLK_FLUSH) {
        nsect[op] += e->u.blk.count;
        if (d->seen && d->next_lba == e->u.blk.lba) {
            nseq++;
            snprintf(note, sizeof note, "(sequential)");
        } else if (d->seen) {
            long long jump = (long long)e->u.blk.lba - (long long)d->next_lba;
            nrandom++;
            snprintf(note, sizeof note, "(jump of %s%lld sectors)", jump > 0 ? "+" : "", jump);
        }
        d->seen = 1;
        d->next_lba = e->u.blk.lba + e->u.blk.count;
        where = area(d, e);
        if (op == K36TR_BLK_WRITE && where) {
            if (!strcmp(where, "journal")) journal_writes++; else home_writes++;
        }
    }
    if (quiet) return;
    tfio_duration(dur, sizeof dur, e->u.blk.dur_ns);
    stamp(watch_time_ns(e));
    const char *comm = e->comm[0] ? e->comm : "?";
    if (op == K36TR_BLK_FLUSH) {
        char who[40];
        snprintf(who, sizeof who, "%.15s(%d)", comm, e->pid);
        watch_printf("%-13s flush the write cache of %s: %s  (everything written so far is now safe)\n", who,
               e->u.blk.dev, dur);
        return;
    }
    tfio_bytes(sz, sizeof sz, (uint64_t)e->u.blk.count * e->u.blk.sector_bytes);
    char who[40];
    snprintf(who, sizeof who, "%.15s(%d)", comm, e->pid);
    watch_printf("%-13s %-5s %9s at sector %-8llu of %s: %s", who, tfio_blk_op(op), sz,
           (unsigned long long)e->u.blk.lba, e->u.blk.dev, dur);
    if (note[0]) watch_printf("  %s", note);
    if (journal && where) watch_printf("  [%s]", where);
    if (e->u.blk.result < 0) watch_printf("  FAILED (error %d)", e->u.blk.result);
    watch_printf("\n");
}

static uint64_t announced_seq;     /* the transaction the journal lines are about */
static int have_announced;

static void handle(const struct k36_trace_event *e) {
    if (e->pid && !pid_name(e->pid) && npids < 256) {
        pids[npids].pid = e->pid;
        snprintf(pids[npids].comm, sizeof pids[npids].comm, "%.15s", e->comm);
        npids++;
    }
    switch (e->kind) {
    case K36TR_EV_BLK_SUBMIT:
        return;                          /* one line per request, printed when it is done */
    case K36TR_EV_BLK_DONE:
        on_blk_done(e);
        return;
    case K36TR_EV_FS_JOURNAL: {
        struct devstate *d = dev_of(e->u.fsj.dev);
        if (e->u.fsj.jlen) {
            d->jknown = 1;
            d->jfirst_bytes = e->u.fsj.jfirst * 4096;
            d->jlen_bytes = (uint64_t)e->u.fsj.jlen * 4096;
        }
        if (e->u.fsj.op == K36TR_J_REPLAY && !verbose) return;   /* one line per block: -v */
        if (e->u.fsj.op == K36TR_J_BEGIN) { announced_seq = e->u.fsj.seq; have_announced = 1; }
        else if (journal && !quiet && e->u.fsj.op <= K36TR_J_COMMIT_START &&
                 (!have_announced || announced_seq != e->u.fsj.seq)) {
            /* the transaction began before we started watching: say so once */
            stamp(watch_time_ns(e));
            watch_printf("journal: transaction %llu was already running when iowatch started (its first changes "
                   "are not shown)\n", (unsigned long long)e->u.fsj.seq);
            announced_seq = e->u.fsj.seq;
            have_announced = 1;
        }
        break;
    }
    case K36TR_EV_FS_EVENT: break;
    default: return;
    }
    if (!journal || quiet) return;
    char line[400];
    if (!tracefmt_iosync(e, line, sizeof line, verbose)) return;
    stamp(watch_time_ns(e));
    watch_printf("%s\n", line);
}

static int on_event(const struct k36_trace_event *e, void *arg) {
    (void)arg;
    handle(e);
    return 0;
}

static void summary(void) {
    char d[32];
    watch_printf("\n== iowatch summary ==\n");
    unsigned long moves = nseq + nrandom;
    for (int op = 1; op <= 3; op++) {
        if (!nreq[op]) continue;
        tfio_duration(d, sizeof d, total_ns[op]);
        char l[32];
        tfio_duration(l, sizeof l, longest[op]);
        if (op == K36TR_BLK_FLUSH)
            watch_printf("%-6s requests %lu, time %s, longest %s\n", tfio_blk_op(op), nreq[op], d, l);
        else
            watch_printf("%-6s requests %lu, sectors %lu (%lu KiB at 512 bytes each), time %s, longest %s\n",
                   tfio_blk_op(op), nreq[op], nsect[op], nsect[op] / 2, d, l);
    }
    if (!nreq[1] && !nreq[2] && !nreq[3]) { watch_printf("no disk request was seen (everything came from memory)\n"); return; }
    if (moves)
        watch_printf("sequential: %lu of %lu requests start where the previous one ended (%lu%%); %lu needed a "
               "jump\n", nseq, moves, nseq * 100 / moves, nrandom);
    if (journal_writes || home_writes)
        watch_printf("writes into the journal area: %lu, writes to home locations: %lu\n", journal_writes, home_writes);
}

static int own_opt(int c, const char *arg, void *ctx) {
    (void)arg; (void)ctx;
    if (c == 'q') { quiet = 1; return 0; }
    if (c == 'j') { journal = 1; return 0; }
    return -1;
}

static void usage(void) {
    fprintf(stderr, "usage: iowatch [-v] [-j] [-q] [-s MS] [-S] [-o FILE] [-d SECONDS] [-p PID | -a [CMD...] | CMD [ARG...]]\n"
                    "  -j show the K36FS journal  -v more detail  -q summary only  -a whole system (root)\n");
    watch_usage();
    exit(2);
}

int main(int argc, char **argv) {
    struct watch_opts o;
    watch_init(&o, "iowatch", K36TR_M_BLKIO | K36TR_M_EXIT);
    o.system_cmd_ok = 1;                       /* -a CMD: the whole system while CMD runs */
    if (watch_getopt(&o, argc, argv, "jq", own_opt, NULL) < 0) usage();
    verbose = o.verbose;
    if (journal) o.mask |= K36TR_M_FS;
    /* A disk request is shown when it is done (kind 61); the journal steps with -j (62). */
    o.pace_kinds = (1ULL << 61) | (journal ? 1ULL << 62 : 0);
    tracefmt_iosync_namer(pid_name);
    int rc = watch_run(&o, on_event, NULL);
    if (o.cmd || !rc) summary();          /* (not after a session that could not start) */
    return rc;
}
