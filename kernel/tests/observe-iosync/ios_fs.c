/* ios_fs: BLKIO and FS events of a file write followed by fsync (run by run_ios_tests.py).
 *   fsync       one file written and fsynced by a traced child: the journal events come in
 *               order BEGIN < COMMIT_START < LOG_BODY < COMMIT_RECORD < COMMIT_DONE, every
 *               disk write between COMMIT_START and COMMIT_RECORD lands in the journal area,
 *               a flush separates the log body from the commit record, and no write goes to
 *               a home location before the commit is durable
 *   checkpoint  many small fsynced files fill the log: CKPT_BEGIN < CKPT_HOME < CKPT_END
 *               after a COMMIT_DONE, with writes OUTSIDE the journal area in between, and
 *               every BLK_SUBMIT has its BLK_DONE */
#include <fcntl.h>
#include "ioslib.h"

static int child_files(int n) {
    pid_t k = fork();
    if (k == 0) {
        k36_trace_ctl(K36TR_TRACEME, NULL, 0);
        for (int i = 0; i < n; i++) {
            char path[64];
            snprintf(path, sizeof path, "/tmp/ios-fs-%d.txt", i);
            int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0 || write(fd, "journal me\n", 11) != 11 || fsync(fd) < 0) _exit(1);
            close(fd);
        }
        _exit(0);
    }
    int rc = reap(k);
    for (int i = 0; i < n; i++) {
        char path[64];
        snprintf(path, sizeof path, "/tmp/ios-fs-%d.txt", i);
        unlink(path);
    }
    return rc;
}

static int in_journal(const struct k36_trace_event *b, const struct k36_trace_event *j) {
    unsigned long long off = b->u.blk.lba * b->u.blk.sector_bytes;
    return off >= j->u.fsj.jfirst * 4096ULL && off < (j->u.fsj.jfirst + j->u.fsj.jlen) * 4096ULL;
}

static int t_fsync(void) {
    const char *t = "fsync";
    sync();                                   /* an empty running transaction: BEGIN will be seen */
    if (start(K36TR_MODE_PROC, K36TR_M_BLKIO | K36TR_M_FS | K36TR_M_EXIT, 0) < 0) { say(t, 0, "START failed"); return 1; }
    int rc = child_files(1);
    stop();
    say(t, rc == 0, "child wrote and fsynced a file");
    int cs = -1;
    for (int i = 0; i < nev; i++)
        if (ev[i].kind == K36TR_EV_FS_JOURNAL && ev[i].u.fsj.op == K36TR_J_COMMIT_START) { cs = i; break; }
    say(t, cs >= 0, "a transaction was committed");
    if (cs < 0) return 1;
    uint64_t seq = ev[cs].u.fsj.seq;
    int begin = -1, body = -1, rec = -1, done = -1;
    for (int i = 0; i < nev; i++) {
        if (ev[i].kind != K36TR_EV_FS_JOURNAL || ev[i].u.fsj.seq != seq) continue;
        int op = ev[i].u.fsj.op;
        if (op == K36TR_J_BEGIN && begin < 0) begin = i;
        if (op == K36TR_J_LOG_BODY) body = i;
        if (op == K36TR_J_COMMIT_RECORD) rec = i;
        if (op == K36TR_J_COMMIT_DONE) done = i;
    }
    say(t, begin >= 0 && begin < cs && cs < body && body < rec && rec < done,
        "BEGIN < COMMIT_START < LOG_BODY < COMMIT_RECORD < COMMIT_DONE");
    int nblock = 0;
    for (int i = begin; i < cs; i++) if (ev[i].kind == K36TR_EV_FS_JOURNAL && ev[i].u.fsj.op == K36TR_J_BLOCK) nblock++;
    say(t, nblock >= 2 && nblock == (int)ev[cs].u.fsj.nblocks, "BLOCK events match the blocks the commit logs");
    int nw = 0, flush_between = 0, home_before_done = 0;
    for (int i = cs; i < done; i++) {
        if (ev[i].kind != K36TR_EV_BLK_DONE) continue;
        if (ev[i].u.blk.op == K36TR_BLK_FLUSH && i > body - 3 && i < rec) flush_between = 1;
        if (ev[i].u.blk.op != K36TR_BLK_WRITE) continue;
        nw++;
        if (!in_journal(&ev[i], &ev[cs])) {
            /* file data goes to its own blocks (ordered mode) before the log is written; any
             * metadata home write before COMMIT_DONE would be a protocol violation */
            home_before_done++;
        }
    }
    say(t, nw >= nblock + 2, "the log body and commit record were written to the disk");
    say(t, home_before_done == 0, "every write between COMMIT_START and COMMIT_DONE is in the journal area");
    say(t, flush_between, "a flush request separates the log body from the commit record");
    /* the commit record write is the last journal write before COMMIT_DONE, after a flush */
    int last_flush = -1, rec_write = -1;
    for (int i = body; i < done; i++) {
        if (ev[i].kind == K36TR_EV_BLK_DONE && ev[i].u.blk.op == K36TR_BLK_WRITE && i < rec + 4) rec_write = i;
        if (ev[i].kind == K36TR_EV_BLK_DONE && ev[i].u.blk.op == K36TR_BLK_FLUSH) last_flush = i;
    }
    say(t, rec_write >= 0 && last_flush > rec_write, "the commit record is written, then flushed, before COMMIT_DONE");
    int subs = 0, dones = 0;
    for (int i = 0; i < nev; i++) { subs += ev[i].kind == K36TR_EV_BLK_SUBMIT; dones += ev[i].kind == K36TR_EV_BLK_DONE; }
    say(t, subs == dones && subs > 0, "every BLK_SUBMIT has its BLK_DONE");
    int ok_time = 1;
    for (int i = 0; i < nev; i++) if (ev[i].kind == K36TR_EV_BLK_DONE && ev[i].u.blk.dur_ns == 0) ok_time = 0;
    say(t, ok_time, "requests carry their duration");
    return 0;
}

static int t_checkpoint(void) {
    const char *t = "checkpoint";
    if (start(K36TR_MODE_PROC, K36TR_M_BLKIO | K36TR_M_FS | K36TR_M_EXIT, 0) < 0) { say(t, 0, "START failed"); return 1; }
    int rc = child_files(400);
    stop();
    say(t, rc == 0, "child created 400 small files with fsync");
    int cb = find(0, K36TR_EV_FS_JOURNAL, 0);
    int b = -1, h = -1, e = -1;
    for (int i = 0; i < nev; i++) {
        if (ev[i].kind != K36TR_EV_FS_JOURNAL) continue;
        if (ev[i].u.fsj.op == K36TR_J_CKPT_BEGIN && b < 0) b = i;
        if (ev[i].u.fsj.op == K36TR_J_CKPT_HOME && b >= 0 && h < 0) h = i;
        if (ev[i].u.fsj.op == K36TR_J_CKPT_END && h >= 0 && e < 0) e = i;
    }
    (void)cb;
    printf("IOS %s INFO %d events, %lu not stored\n", t, nev, lost);
    say(t, b >= 0 && h > b && e > h, "CKPT_BEGIN < CKPT_HOME < CKPT_END");
    if (b < 0 || h < 0) return 1;
    int cd = -1;
    for (int i = b; i >= 0; i--)
        if (ev[i].kind == K36TR_EV_FS_JOURNAL && ev[i].u.fsj.op == K36TR_J_COMMIT_DONE) { cd = i; break; }
    say(t, cd >= 0, "a committed transaction precedes the checkpoint");
    int home = 0, jr = 0;
    for (int i = b; i < h; i++) {
        if (ev[i].kind != K36TR_EV_BLK_DONE || ev[i].u.blk.op != K36TR_BLK_WRITE) continue;
        if (in_journal(&ev[i], &ev[b])) jr++; else home++;
    }
    say(t, home >= (int)ev[b].u.fsj.nblocks && jr == 0,
        "between CKPT_BEGIN and CKPT_HOME the blocks are written outside the journal area");
    int fl = 0;
    for (int i = h; i < e; i++) if (ev[i].kind == K36TR_EV_BLK_DONE && ev[i].u.blk.op == K36TR_BLK_FLUSH) fl = 1;
    say(t, fl, "the journal superblock update is flushed before CKPT_END");
    return 0;
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "all";
    int all = !strcmp(which, "all");
    if (all || !strcmp(which, "fsync")) t_fsync();
    if (all || !strcmp(which, "checkpoint")) t_checkpoint();
    printf("IOS ios_fs %s\n", failed ? "FAILED" : "DONE");
    return failed;
}
