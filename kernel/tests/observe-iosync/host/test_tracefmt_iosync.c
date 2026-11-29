/* Unit test of tracefmt_iosync.c: sentences for events of kinds 48-63, and the layout of
 * the records (sizes, offsets: the kernel and the viewers must agree). */
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "../../../../user/lib/tracefmt_iosync.h"

#define U(m) sizeof(((struct k36_trace_event *)0)->u.m)
_Static_assert(sizeof(struct k36_trace_event) == 128, "event is 128 bytes");
_Static_assert(offsetof(struct k36_trace_event, u) == 40, "union at 40");
_Static_assert(U(sync) == 72 && U(pipe) == 48 && U(blk) == 56 && U(fsj) == 64 && U(fsm) == 40, "sizes");
_Static_assert(offsetof(struct k36_trace_event, u.sync.name) == 80, "sync.name");
_Static_assert(offsetof(struct k36_trace_event, u.pipe.side) == 84, "pipe.side");
_Static_assert(offsetof(struct k36_trace_event, u.blk.dev) == 80, "blk.dev");
_Static_assert(offsetof(struct k36_trace_event, u.fsj.dev) == 88, "fsj.dev");
_Static_assert(K36TR_EV_LOCK_ACQUIRE == 48 && K36TR_EV_FS_EVENT == 63, "kinds 48-63");
_Static_assert(K36TR_M_SYNC == 0x1000 && K36TR_M_BLKIO == 0x2000 && K36TR_M_FS == 0x4000, "masks");

static int failures;
static void expect(const char *what, const struct k36_trace_event *e, const char *want) {
    char out[512];
    int n = tracefmt_iosync(e, out, sizeof out, 0);
    int ok = n > 0 && strstr(out, want) != NULL;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) { printf("    got:  %s\n    want: ...%s...\n", out, want); failures++; }
}

static struct k36_trace_event mk(int kind, const char *comm, int pid) {
    struct k36_trace_event e;
    memset(&e, 0, sizeof e);
    e.kind = (uint16_t)kind;
    e.pid = pid;
    strncpy(e.comm, comm, sizeof e.comm - 1);
    return e;
}

static const char *namer(int pid) { return pid == 7 ? "cat" : NULL; }

int main(void) {
    struct k36_trace_event e = mk(K36TR_EV_LOCK_WAIT, "wc", 9);
    strcpy(e.u.sync.name, "pipe 3 lock");
    e.u.sync.other_pid = 7;
    e.u.sync.nwait = 2;
    expect("lock wait, pid only", &e, "wc(9) must WAIT for lock \"pipe 3 lock\": it is held by pid 7 (2 waiting)");
    tracefmt_iosync_namer(namer);
    expect("lock wait, named holder", &e, "held by cat(7)");
    tracefmt_iosync_namer(NULL);

    e = mk(K36TR_EV_LOCK_HANDOFF, "wc", 9);
    e.u.sync.obj = 0xffff800000123450ULL;
    e.u.sync.wait_ns = 4500000;
    expect("handoff, unnamed lock shows the address", &e, "gets lock lock 0xffff800000123450 after waiting 4.5 ms");

    e = mk(K36TR_EV_CV_SIGNAL, "cat", 7);
    strcpy(e.u.sync.name, "pipe 3 not_empty");
    expect("signal with nobody waiting", &e, "nobody is waiting, the signal is lost");
    e.u.sync.nwoken = 1;
    e.u.sync.other_pid = 9;
    expect("signal wakes one", &e, "wakes pid 9");
    e.kind = K36TR_EV_CV_BROADCAST;
    e.u.sync.nwoken = 3;
    expect("broadcast", &e, "wakes everybody waiting on \"pipe 3 not_empty\" (3 processes)");

    e = mk(K36TR_EV_PIPE_BLOCK, "yes", 11);
    e.u.pipe.pipe_id = 4; e.u.pipe.side = K36TR_PIPE_WRITER; e.u.pipe.result = 4096;
    e.u.pipe.count = 16384; e.u.pipe.size = 16384;
    expect("writer blocks", &e, "yes(11) BLOCKS writing 4096 bytes to pipe 4: it is full (16384 of 16384 bytes used)");
    e.u.pipe.count = 15000;
    expect("writer blocks, some room", &e, "only 1384 bytes are free (15000 of 16384 used)");
    e.u.pipe.side = K36TR_PIPE_READER;
    e.kind = K36TR_EV_PIPE_BLOCK;
    expect("reader blocks", &e, "BLOCKS reading pipe 4: it is empty");
    e.kind = K36TR_EV_PIPE_WAKE; e.u.pipe.wait_ns = 250000; e.u.pipe.result = 0;
    expect("end of file wake-up", &e, "continues reading pipe 4 after waiting 250 us: 0 bytes transferred");
    e.u.pipe.result = -4;
    expect("interrupted wake-up", &e, "gives up reading pipe 4 after waiting 250 us (interrupted by a signal)");
    e.u.pipe.result = 0;
    e.kind = K36TR_EV_PIPE_EOF; e.u.pipe.nwaiting = 1;
    expect("eof", &e, "closes the last write end of pipe 4: readers now see end of file (1 waiting reader woken)");
    e.kind = K36TR_EV_PIPE_EPIPE;
    expect("epipe", &e, "EPIPE and the process gets SIGPIPE");

    e = mk(K36TR_EV_BLK_DONE, "cat", 7);
    e.u.blk.op = K36TR_BLK_READ; e.u.blk.lba = 2048; e.u.blk.count = 8; e.u.blk.sector_bytes = 512;
    e.u.blk.dur_ns = 85000; strcpy(e.u.blk.dev, "ahci0p2");
    expect("block read done", &e, "ahci0p2 finished the read of 4 KiB at sector 2048 in 85 us");
    e.kind = K36TR_EV_BLK_SUBMIT;
    expect("block read submit", &e, "cat(7) asks ahci0p2 to read 4 KiB at sector 2048 (8 sectors)");
    e.u.blk.op = K36TR_BLK_FLUSH; e.kind = K36TR_EV_BLK_DONE; e.u.blk.dur_ns = 1200000;
    expect("flush done", &e, "ahci0p2 answered the flush after 1.2 ms");

    e = mk(K36TR_EV_FS_JOURNAL, "io-fsync", 20);
    e.u.fsj.seq = 41; e.u.fsj.jfirst = 8; e.u.fsj.jlen = 512; e.u.fsj.nblocks = 3;
    e.u.fsj.op = K36TR_J_BEGIN;
    expect("journal begin", &e, "transaction 41 begins");
    e.u.fsj.op = K36TR_J_COMMIT_START; e.u.fsj.a = 5;
    expect("commit start", &e, "committing transaction 41: step 1, its 3 blocks are written to the JOURNAL first (log block 13 on)");
    e.u.fsj.op = K36TR_J_LOG_BODY;
    expect("log body", &e, "NO commit record");
    e.u.fsj.op = K36TR_J_COMMIT_RECORD; e.u.fsj.a = 9;
    expect("commit record", &e, "step 3: the commit record of transaction 41 is written (journal block 17)");
    e.u.fsj.op = K36TR_J_COMMIT_DONE;
    expect("commit done", &e, "transaction 41 is COMMITTED");
    e.u.fsj.op = K36TR_J_CKPT_BEGIN;
    expect("checkpoint begin", &e, "3 committed blocks are copied from memory to their HOME locations");
    e.u.fsj.op = K36TR_J_REPLAY; e.u.fsj.a = 1234; e.u.fsj.b = 0;
    expect("replay", &e, "block 1234 is restored from transaction 41");
    e.u.fsj.b = 43;
    expect("replay revoked", &e, "NOT replayed: transaction 43 freed it later");

    e = mk(K36TR_EV_FS_EVENT, "init", 1);
    e.u.fsm.op = K36TR_FS_MOUNT; e.u.fsm.a = 3; strcpy(e.u.fsm.dev, "ahci1");
    expect("mount with replay", &e, "mount ahci1: the last shutdown was not clean: replayed 3 journal transactions");
    e.u.fsm.a = 0;
    expect("mount clean", &e, "nothing to replay");

    e = mk(K36TR_EV_SYSCALL_ENTER, "x", 1);
    char out[8] = "keep";
    int n = tracefmt_iosync(&e, out, sizeof out, 0);
    printf("%s other kinds are not ours\n", n == 0 && !strcmp(out, "keep") ? "PASS" : "FAIL");
    if (n != 0) failures++;

    char d[32];
    tfio_duration(d, sizeof d, 999);        printf("%s\n", d);
    tfio_duration(d, sizeof d, 2100000000ULL); printf("%s\n", d);
    printf(failures ? "FAILED: %d\n" : "ALL PASSED\n", failures);
    return failures != 0;
}
