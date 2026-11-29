/* Lab 6: Locks and condition variables.
 *
 * Name: ____________________          (write your name here)
 *
 * Part 1: lab6_counter_thread - several kernel threads add 1 to one shared counter.
 * Part 2: lab6_bb_read / lab6_bb_write - the bounded buffer (producer/consumer) behind
 *         every pipe, with one mutex and two condition variables: blocking reads and
 *         writes, end of file, broken pipe.
 * Stretch: the rest of what a real pipe promises (non-blocking mode, signals, atomic
 *         writes); then boot with  CMDLINE="pipebuf=lab"  and every pipe in the system
 *         uses YOUR buffer: shell pipelines, the pipe stress tests.
 *
 * The kernel itself keeps using the reference bounded buffer (prebuilt/) unless you boot
 * with pipebuf=lab, so a bug here makes a test fail; it does not break the system.
 *
 * kern36 concurrency model in three sentences (docs/process.md):
 *   1. There is one CPU, and ordinary kernel code is never preempted: it runs until it
 *      sleeps, yields or returns to user mode.
 *   2. The kernel threads in this lab are created KTHREAD_PREEMPTIBLE, so the timer can
 *      switch to another thread between ANY two instructions, exactly like pthreads.
 *   3. So everything they share must be protected by a mutex, and waiting for a condition
 *      is done with a condition variable, which releases the mutex while asleep.
 *
 *   pthreads (Project 4)                       kern36 kernel (this lab)
 *   pthread_mutex_t m = PTHREAD_MUTEX_INIT...  struct mutex m;            (all zero = unlocked)
 *   pthread_mutex_lock(&m)                     mutex_lock(&m)
 *   pthread_mutex_unlock(&m)                   mutex_unlock(&m)
 *   pthread_cond_t c = PTHREAD_COND_INIT...    struct condvar c;          (all zero = valid)
 *   pthread_cond_wait(&c, &m)                  cv_wait(&c, &m)  or  cv_wait_intr(&c, &m)
 *   pthread_cond_signal(&c)                    cv_signal(&c)
 *   pthread_cond_broadcast(&c)                 cv_broadcast(&c)
 *   pthread_create(&t, NULL, fn, arg)          kthread_create("name", fn, arg, KTHREAD_PREEMPTIBLE)
 */
#include <kernel/file.h>
#include <kernel/kerrno.h>
#include <kernel/lab6.h>
#include "../ipc/bounded_buffer.h"

#ifndef EAGAIN
#define EAGAIN 11
#endif
#ifndef EINTR
#define EINTR 4
#endif
#ifndef EPIPE
#define EPIPE 32
#endif

/* ==== Part 1: the shared counter (OSTEP chapter 26, Figure 26.6 / Project 4 part 1) ====
 *
 * Run it first as it is (lab6test counter) and look at the total: several threads each
 * add 1 many times, yet updates are lost. "counter = counter + 1" is three steps (read,
 * add, write); if the timer switches threads between the read and the write, the other
 * thread's updates are overwritten.
 *
 * Lecture pseudo-code (OSTEP Figure 28.1, a lock around the critical section):
 *     lock(&mutex);
 *     counter = counter + 1;      // critical section
 *     unlock(&mutex);
 */
volatile long lab6_counter;
struct mutex lab6_counter_lock;

void lab6_counter_thread(void *arg) {
    long loops = (long)arg;
    for (long i = 0; i < loops; i++) {
       /* TODO(lab 6, part 1): make the read-add-write below a critical section. */
       long value = lab6_counter;     /* read  */
       lab6_preempt_point();          /* the timer may interrupt us here */
       lab6_counter = value + 1;      /* write */
    }
}

/* ==== Part 2: the bounded buffer (OSTEP chapter 30, Figure 30.12; Project 4 part 2) ====
 *
 * The lecture's version, for one int per slot:
 *
 *     void put(int value)  {                    int get() {
 *         lock(&mutex);                             lock(&mutex);
 *         while (count == MAX)                      while (count == 0)
 *             cond_wait(&empty, &mutex);                cond_wait(&fill, &mutex);
 *         buffer[fill_ptr] = value; ...             tmp = buffer[use_ptr]; ...
 *         cond_signal(&fill);                       cond_signal(&empty);
 *         unlock(&mutex);                           unlock(&mutex);
 *     }                                             return tmp; }
 *
 * Here the slots hold BYTES (struct bounded_buffer in kernel/ipc/bounded_buffer.h):
 *     bb->count      bytes stored now (0 .. bb->size)       = "count"
 *     bb->lock       the mutex                              = "mutex"
 *     bb->not_empty  readers (consumers) wait here          = "fill"
 *     bb->not_full   writers (producers) wait here          = "empty"
 *     bb->readers, bb->writers   how many read/write ends are still open
 * bb_get()/bb_put() copy the bytes (the "buffer[...] = ..." lines); bb_space(bb) is the
 * number of free bytes. Because this buffer is a pipe, there are two extra rules
 * (bounded_buffer.h): end of file and broken pipe. (The stretch part adds the others.)
 *
 * ---- lab6_bb_read: the consumer (get) ----
 *     lock(&bb->lock)
 *     while bb->count == 0:                       nothing to read: wait
 *         if bb->writers == 0:  ret = 0, goto out              (end of file)
 *         cv_wait(&bb->not_empty, &bb->lock)
 *     n = smaller of bb->count and iobuf_left(out)
 *     err = 0
 *     got = bb_get(bb, out, n, &err)
 *     ret = got > 0 ? got : err
 *     wake the writers: cv_broadcast(&bb->not_full)   (there is room now)
 *   out:
 *     unlock(&bb->lock)                           EVERY way out must unlock
 *     return ret
 */
int64_t lab6_bb_read(struct bounded_buffer *bb, struct io_buf *out, int nonblock) {
   /* TODO(lab 6, part 2): the consumer, as in the pseudo-code above. */
   (void)bb; (void)out; (void)nonblock;
   return -ENOSYS;
}

/* ---- lab6_bb_write: the producer (put) ----
 *     total = iobuf_left(in), written = 0, err = 0, *broken = 0
 *     lock(&bb->lock)
 *     while written < total:
 *         need = 1                                (wait until there is room for 1 byte)
 *         while bb->readers > 0 and bb_space(bb) < need:     not enough room: wait
 *             cv_wait(&bb->not_full, &bb->lock)
 *         if bb->readers == 0:  *broken = 1, err = -EPIPE, goto out   (nobody will read)
 *         n = smaller of bb_space(bb) and (total - written)
 *         put = bb_put(bb, in, n, &err)
 *         written = written + put
 *         if put > 0: wake the readers: cv_broadcast(&bb->not_empty)  (there is data now)
 *         if err != 0: goto out
 *   out:
 *     unlock(&bb->lock)
 *     return written > 0 ? written : err
 *
 * Until you do the stretch part, `nonblock` is not used: write (void)nonblock; in both
 * functions so that the kernel compiles without warnings.
 *
 * ==== Stretch: the rest of the pipe contract (bounded_buffer.h, POSIX write(2)) ====
 * Three changes to the two functions above, each tested by its own lab6test test:
 *   (a) nonblock:  in BOTH wait loops, before waiting:
 *                      if nonblock: ret (or err) = -EAGAIN, goto out          (lab6test nonblock)
 *   (b) signals:   wait with cv_wait_intr instead of cv_wait (same arguments):
 *                      if cv_wait_intr(...) < 0: ret (or err) = -EINTR, goto out   (lab6test eintr)
 *                  (a sleeping process can then be interrupted by a signal, e.g. Ctrl-C)
 *   (c) atomic:    in lab6_bb_write, need = bb_room_needed(total, written) instead of 1:
 *                  a write of up to 4096 bytes waits until ALL of it fits, so the bytes of two
 *                  writers are never interleaved                          (lab6test atomic)
 * Then let every pipe of the system use your functions (handout, stretch part).
 */
int64_t lab6_bb_write(struct bounded_buffer *bb, struct io_buf *in, int nonblock, int *broken) {
   /* TODO(lab 6, part 2): the producer, as in the pseudo-code above. */
   (void)bb; (void)in; (void)nonblock;
   *broken = 0;
   return -ENOSYS;
}

/* ==== Your measurements (part 1, step 3) ==================================================
 * Run `lab6test counter-time` before and after adding the lock, and copy the two lines
 * here, then answer in one or two sentences each:
 *
 * Without lock:
 * With lock:
 *
 * Q1. Why is the total wrong without the lock?
 * Q2. Why is the version with the lock slower?
 * Q3. Why must the waits in part 2 be `while` loops and not `if`?
 * Q4. lab6_bb_read wakes writers with cv_broadcast. When would cv_signal be enough, and
 *     what could go wrong with cv_signal in a pipe (think of the stretch's atomic writes)?
 */
