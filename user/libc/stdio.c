/* stdio.c - buffered streams.
 *
 * A FILE is a file descriptor plus one buffer that is used either for reading or for
 * writing at any moment:
 *   reading: buf[rpos..rlen) holds bytes read from the fd but not yet given to the program;
 *   writing: buf[0..wlen) holds bytes the program wrote that are not yet in the fd.
 * Switching direction flushes pending writes, or seeks back over unread bytes.
 * Buffering modes: _IONBF (stderr), _IOLBF (a stream on a terminal: flushed at every '\n'
 * and before reading from any stream), _IOFBF (everything else: flushed when full).
 * All open streams are on a linked list so exit() can flush them.
 *
 * Threads: every stream has its own lock (recursive, libc/pthread.c), taken by each public
 * function, so a printf from one thread is never mixed into another's line, and a thread
 * blocked reading stdin does not hold up the others writing stdout, nor a fork() in another
 * thread (see rd and __stdio_fork). The list of open
 * streams has one more lock (__stdio_lock). Without threads no lock is ever taken.
 *
 * LOCK ORDER (threads). A thread that holds one lock may WAIT for another only in this
 * order:   __stdio_lock  ->  one stream's lock  ->  __malloc_lock
 * Waiting the other way round is never done; a "try" (__libc_trylock, which never waits)
 * is allowed in any order. Every function that holds two:
 *   fclose          waits for __stdio_lock, then the stream's lock (in order)
 *   fdopen/fopen    __stdio_lock only (fopen calls fdopen; malloc before taking it)
 *   flush_all       (fflush(NULL), exit) tries stdout's lock alone; then waits for
 *                   __stdio_lock and only TRIES each stream's lock
 *   flush_linebuffered  (before a read, the stream's lock held) only tries
 *                   __stdio_lock and the other streams' locks
 *   setvbuf, getdelim, a stream's first use (its buffer): the stream's lock, then malloc's
 *   __stdio_fork    (fork) waits for __stdio_lock, then for each stream's lock - except
 *                   a stream whose owner is blocked in read() (rd): it never waits for
 *                   that one (the read may never end) - then for __malloc_lock (pthread.c)
 *   rd              after read() returns, the reader (stream's lock held) waits for a
 *                   fork in progress to finish (the `forking` flag, not a lock: fork
 *                   never waits for this stream, so there is no cycle)
 * There is no popen. malloc's own error reports print to stderr while it holds
 * __malloc_lock (the wrong order); they only happen for a corrupted heap, just before the
 * program is aborted. Closing a stream that another thread is still reading (undefined in
 * POSIX) makes fclose wait, holding __stdio_lock, until that read returns. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <k36_trace.h>
#include "internal.h"

enum {
    F_READ = 1, F_WRITE = 2, F_EOF = 4, F_ERR = 8, F_APPEND = 16,
    F_OWNBUF = 32,  /* buf was malloc'ed by us */
    F_SETUP = 64,   /* buffer and mode decided */
    F_STATIC = 128, /* the FILE object itself is static (stdin/stdout/stderr) */
};

struct _k36_file {
    int fd;
    int flags;
    int mode;               /* _IOFBF, _IOLBF, _IONBF */
    int ungot;              /* a character pushed back by ungetc, or -1 */
    unsigned char *buf;
    size_t size;
    size_t rpos, rlen;      /* read buffer window */
    size_t wlen;            /* pending output */
    struct _k36_file *next;
    struct __libc_lock lock; /* threads: one thread at a time in this stream */
    volatile int reading;   /* threads: the lock's owner is blocked in read() (see rd) */
    int fork_held;          /* __stdio_fork took the lock */
};

static unsigned char stdin_buf[BUFSIZ], stdout_buf[BUFSIZ];
static struct _k36_file f_stdin = { 0, F_READ | F_STATIC, _IOFBF, -1, stdin_buf, BUFSIZ, 0, 0, 0, 0, { 0, 0, 0 }, 0, 0 };
static struct _k36_file f_stdout = { 1, F_WRITE | F_STATIC, _IOFBF, -1, stdout_buf, BUFSIZ, 0, 0, 0, 0, { 0, 0, 0 }, 0, 0 };
static struct _k36_file f_stderr = { 2, F_WRITE | F_STATIC | F_SETUP, _IONBF, -1, 0, 0, 0, 0, 0, 0, { 0, 0, 0 }, 0, 0 };
FILE *stdin = &f_stdin, *stdout = &f_stdout, *stderr = &f_stderr;
static FILE *open_list; /* streams from fopen/fdopen */

static void flush_all(void);

/* Decide the buffering mode the first time a stream is used: line buffered on a terminal. */
static void setup(FILE *f) {
    if (f->flags & F_SETUP) return;
    f->flags |= F_SETUP;
    __stdio_exit_hook = flush_all;
    if (f->mode != _IONBF && isatty(f->fd)) f->mode = _IOLBF;
    if (!f->buf && f->mode != _IONBF) {
        f->buf = malloc(BUFSIZ);
        if (f->buf) { f->size = BUFSIZ; f->flags |= F_OWNBUF; }
        else f->mode = _IONBF;
    }
}

static int write_all(FILE *f, const void *p, size_t n) {
    const char *s = p;
    while (n) {
        ssize_t w = write(f->fd, s, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            f->flags |= F_ERR;
            return -1;
        }
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

static int flush_write(FILE *f) {
    if (!f->wlen) return 0;
    size_t n = f->wlen;
    f->wlen = 0;
    return write_all(f, f->buf, n);
}

/* Give back read-ahead to the file (so the fd offset matches what the program consumed). */
static void drop_read(FILE *f) {
    size_t unread = f->rlen - f->rpos + (f->ungot >= 0);
    if (unread) lseek(f->fd, -(off_t)unread, SEEK_CUR); /* fails harmlessly on pipes/ttys */
    f->rpos = f->rlen = 0;
    f->ungot = -1;
}

static int fflush_nl(FILE *f) {
    if (f->wlen) return flush_write(f);
    if (f->rlen > f->rpos || f->ungot >= 0) drop_read(f);
    return 0;
}

int fflush(FILE *f) {
    if (!f) { flush_all(); return 0; }
    __libc_lock(&f->lock);
    int r = fflush_nl(f);
    __libc_unlock(&f->lock);
    return r;
}

/* Flush every stream that has output and that no other thread is using right now. */
static void flush_all(void) {
    if (__libc_trylock(&f_stdout.lock)) {
        fflush_nl(stdout);
        __libc_unlock(&f_stdout.lock);
    }
    __libc_lock(&__stdio_lock);
    for (FILE *f = open_list; f; f = f->next)
        if (f->wlen && __libc_trylock(&f->lock)) {
            flush_write(f);
            __libc_unlock(&f->lock);
        }
    __libc_unlock(&__stdio_lock);
}

/* Before blocking on input, push out line-buffered output (the prompt before a read). */
static void flush_linebuffered(void) {
    if (f_stdout.mode == _IOLBF && f_stdout.wlen && __libc_trylock(&f_stdout.lock)) {
        if (f_stdout.wlen) flush_write(&f_stdout);
        __libc_unlock(&f_stdout.lock);
    }
    if (!open_list || !__libc_trylock(&__stdio_lock)) return;  /* (we may hold a stream's lock) */
    for (FILE *f = open_list; f; f = f->next)
        if (f->mode == _IOLBF && f->wlen && __libc_trylock(&f->lock)) {
            flush_write(f);
            __libc_unlock(&f->lock);
        }
    __libc_unlock(&__stdio_lock);
}

/* read() for a stream, with its lock held. With threads, a reader can sleep here for ever
 * (stdin), so it says so in f->reading: fork() in another thread does not wait for this
 * lock (__stdio_fork; it sleeps on the lock and is poked awake when reading is set). The
 * stream's fields are not changed while reading is set. After read() returns, the reader
 * clears it and then looks at `forking`; fork sets `forking` and then looks at reading
 * (both sequentially consistent): if fork saw reading set and skipped the stream, the
 * reader sees `forking` and waits, its fields untouched, until the fork is over. So the
 * child gets the stream as it was before the read, never half-updated, and the reader
 * never waits for a lock (see LOCK ORDER at the top). */
static volatile int forking;                 /* __stdio_fork: a fork is in progress */
static ssize_t rd(FILE *f, void *buf, size_t n) {
    ssize_t r;
    __atomic_store_n(&f->reading, 1, __ATOMIC_SEQ_CST);
    if (__libc_threaded && __atomic_load_n(&forking, __ATOMIC_SEQ_CST)) __libc_lock_poke(&f->lock);
    do r = read(f->fd, buf, n); while (r < 0 && errno == EINTR);
    if (!__libc_threaded) { f->reading = 0; return r; }
    int e = errno;
    for (;;) {
        __atomic_store_n(&f->reading, 0, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&forking, __ATOMIC_SEQ_CST)) break;
        /* a fork is in progress and may have skipped this stream: leave it alone (and
         * make sure fork does not start waiting for it) until the fork is over */
        __atomic_store_n(&f->reading, 1, __ATOMIC_SEQ_CST);
        __libc_lock_poke(&f->lock);
        while (__atomic_load_n(&forking, __ATOMIC_SEQ_CST)) __futex_wait(&forking, 1, 0, K36_FUTEX_HINT_LOCK, 1);
    }
    errno = e;
    return r;
}

/* Refill the read buffer. Returns the number of bytes now available, 0 on EOF/error. */
static size_t fill(FILE *f) {
    if (!(f->flags & F_READ)) { f->flags |= F_ERR; errno = EBADF; return 0; }
    setup(f);
    if (f->wlen && flush_write(f) < 0) return 0;
    flush_linebuffered();
    if (!f->buf) { /* unbuffered input: a one-byte buffer in the ungot slot */
        unsigned char c;
        ssize_t r = rd(f, &c, 1);
        if (r <= 0) { f->flags |= r == 0 ? F_EOF : F_ERR; return 0; }
        f->ungot = c;
        return 1;
    }
    ssize_t r = rd(f, f->buf, f->size);
    if (r <= 0) { f->flags |= r == 0 ? F_EOF : F_ERR; f->rpos = f->rlen = 0; return 0; }
    f->rpos = 0;
    f->rlen = (size_t)r;
    return (size_t)r;
}

static int fgetc_nl(FILE *f) {
    if (f->ungot >= 0) { int c = f->ungot; f->ungot = -1; return c; }
    if (f->rpos < f->rlen) return f->buf[f->rpos++];
    if (!fill(f)) return EOF;
    if (f->ungot >= 0) { int c = f->ungot; f->ungot = -1; return c; }
    return f->buf[f->rpos++];
}
int getc(FILE *f) { return fgetc(f); }
int getchar(void) { return fgetc(stdin); }

static int ungetc_nl(int c, FILE *f) {
    if (c == EOF) return EOF;
    if (f->ungot >= 0) {
        if (f->rpos > 0) { f->buf[--f->rpos] = (unsigned char)f->ungot; }
        else return EOF;
    }
    f->ungot = (unsigned char)c;
    f->flags &= ~F_EOF;
    return (unsigned char)c;
}

static size_t fread_nl(void *restrict p, size_t size, size_t n, FILE *restrict f) {
    if (!size || !n) return 0;
    if (n > (size_t)-1 / size) { errno = EOVERFLOW; f->flags |= F_ERR; return 0; }
    size_t want = size * n, got = 0;
    unsigned char *out = p;
    if (f->ungot >= 0) { out[got++] = (unsigned char)f->ungot; f->ungot = -1; }
    while (got < want) {
        size_t avail = f->rlen - f->rpos;
        if (avail) {
            size_t k = avail < want - got ? avail : want - got;
            memcpy(out + got, f->buf + f->rpos, k);
            f->rpos += k;
            got += k;
            continue;
        }
        setup(f);
        if (want - got >= f->size && f->buf) {
            /* large request: read straight into the caller's memory */
            if (f->wlen && flush_write(f) < 0) break;
            flush_linebuffered();
            ssize_t r = rd(f, out + got, want - got);
            if (r <= 0) { f->flags |= r == 0 ? F_EOF : F_ERR; break; }
            got += (size_t)r;
            continue;
        }
        if (!fill(f)) break;
        if (f->ungot >= 0) { out[got++] = (unsigned char)f->ungot; f->ungot = -1; }
    }
    return got / size;
}

static char *fgets_nl(char *restrict s, int n, FILE *restrict f) {
    if (n <= 0) return 0;
    int i = 0;
    while (i < n - 1) {
        int c = fgetc(f);
        if (c == EOF) break;
        s[i++] = (char)c;
        if (c == '\n') break;
    }
    if (i == 0) return 0;
    s[i] = 0;
    return s;
}

static ssize_t getdelim_nl(char **restrict line, size_t *restrict cap, int delim, FILE *restrict f) {
    if (!line || !cap) { errno = EINVAL; return -1; }
    size_t len = 0;
    for (;;) {
        int c = fgetc(f);
        if (c == EOF) {
            if (len == 0) return -1;
            break;
        }
        if (len + 2 > *cap || !*line) {
            size_t nc = *cap < 64 ? 128 : *cap * 2;
            char *q = realloc(*line, nc);
            if (!q) { f->flags |= F_ERR; errno = ENOMEM; return -1; }
            *line = q;
            *cap = nc;
        }
        (*line)[len++] = (char)c;
        if (c == delim) break;
    }
    (*line)[len] = 0;
    return (ssize_t)len;
}
ssize_t getline(char **restrict line, size_t *restrict cap, FILE *restrict f) {
    return getdelim(line, cap, '\n', f);
}

/* Core of all output: buffer according to the mode. */
static size_t put_bytes(FILE *f, const char *p, size_t n) {
    if (!(f->flags & F_WRITE)) { f->flags |= F_ERR; errno = EBADF; return 0; }
    setup(f);
    if (f->rlen > f->rpos || f->ungot >= 0) drop_read(f);
    if (f->mode == _IONBF || !f->buf) {
        if (f->wlen && flush_write(f) < 0) return 0;
        return write_all(f, p, n) < 0 ? 0 : n;
    }
    size_t done = 0;
    while (done < n) {
        if (f->wlen == f->size && flush_write(f) < 0) return done;
        if (f->wlen == 0 && n - done >= f->size) { /* big write: bypass the buffer */
            if (write_all(f, p + done, n - done) < 0) return done;
            return n;
        }
        size_t k = f->size - f->wlen < n - done ? f->size - f->wlen : n - done;
        memcpy(f->buf + f->wlen, p + done, k);
        f->wlen += k;
        done += k;
    }
    if (f->mode == _IOLBF && memchr(p, '\n', n) && flush_write(f) < 0) return 0;
    return n;
}

static size_t fwrite_nl(const void *restrict p, size_t size, size_t n, FILE *restrict f) {
    if (!size || !n) return 0;
    return put_bytes(f, p, size * n) / size;
}

static int fputc_nl(int c, FILE *f) {
    unsigned char ch = (unsigned char)c;
    /* fast path: room in the buffer and not line-buffered at a newline */
    if ((f->flags & F_SETUP) && f->buf && f->mode == _IOFBF && f->wlen < f->size && !(f->rlen > f->rpos) && f->ungot < 0) {
        f->buf[f->wlen++] = ch;
        return ch;
    }
    return put_bytes(f, (const char *)&ch, 1) == 1 ? ch : EOF;
}
int putc(int c, FILE *f) { return fputc(c, f); }
int putchar(int c) { return fputc(c, stdout); }
static int fputs_nl(const char *restrict s, FILE *restrict f) {
    size_t n = strlen(s);
    return put_bytes(f, s, n) == n ? 1 : EOF;
}
static int puts_nl(const char *s) {
    if (fputs(s, stdout) == EOF) return EOF;
    return fputc('\n', stdout) == EOF ? EOF : 1;
}

/* ---- printf to streams ------------------------------------------------------------ */
static void file_put(struct __fmt_sink *s, const char *p, size_t n) { put_bytes(s->ctx, p, n); }

static int vfprintf_nl(FILE *restrict f, const char *restrict fmt, va_list ap) {
    struct __fmt_sink s = { file_put, 0, f };
    int err0 = f->flags & F_ERR;
    int r = __vformat(&s, fmt, ap);
    return (!err0 && (f->flags & F_ERR)) ? -1 : r;
}
int fprintf(FILE *restrict f, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}
int vprintf(const char *restrict fmt, va_list ap) { return vfprintf(stdout, fmt, ap); }
int printf(const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}

/* ---- opening and closing ---------------------------------------------------------- */
static int parse_mode(const char *mode, int *oflags, int *fflags) {
    int acc;
    switch (*mode) {
    case 'r': acc = O_RDONLY; *fflags = F_READ; break;
    case 'w': acc = O_WRONLY | O_CREAT | O_TRUNC; *fflags = F_WRITE; break;
    case 'a': acc = O_WRONLY | O_CREAT | O_APPEND; *fflags = F_WRITE | F_APPEND; break;
    default: errno = EINVAL; return -1;
    }
    for (const char *m = mode + 1; *m; m++) {
        if (*m == '+') { acc = (acc & ~O_ACCMODE) | O_RDWR; *fflags |= F_READ | F_WRITE; }
        else if (*m == 'e') acc |= O_CLOEXEC;
        else if (*m == 'x') acc |= O_EXCL;
    }
    *oflags = acc;
    return 0;
}

FILE *fdopen(int fd, const char *mode) {
    int of, ff;
    if (parse_mode(mode, &of, &ff) < 0) return 0;
    FILE *f = calloc(1, sizeof *f);
    if (!f) return 0;
    f->fd = fd;
    f->flags = ff;
    f->mode = _IOFBF;
    f->ungot = -1;
    __libc_lock(&__stdio_lock);
    f->next = open_list;
    open_list = f;
    __libc_unlock(&__stdio_lock);
    __stdio_exit_hook = flush_all;
    return f;
}

FILE *fopen(const char *path, const char *mode) {
    int of, ff;
    if (parse_mode(mode, &of, &ff) < 0) return 0;
    int fd = open(path, of, 0666);
    if (fd < 0) return 0;
    FILE *f = fdopen(fd, mode);
    if (!f) close(fd);
    return f;
}

static void release(FILE *f) {
    if (f->flags & F_OWNBUF) free(f->buf);
    f->buf = 0;
    f->size = 0;
    f->flags &= ~(F_OWNBUF | F_SETUP);
}

int fclose(FILE *f) {
    int r = 0;
    __libc_lock(&__stdio_lock);     /* lock order: the list, then a stream */
    __libc_lock(&f->lock);
    if (f->wlen && flush_write(f) < 0) r = EOF;
    if (close(f->fd) < 0) r = EOF;
    if (!(f->flags & F_STATIC))
        for (FILE **pp = &open_list; *pp; pp = &(*pp)->next)
            if (*pp == f) { *pp = f->next; break; }
    __libc_unlock(&f->lock);
    __libc_unlock(&__stdio_lock);
    if (f->flags & F_STATIC) { f->flags |= F_ERR; return r; }
    release(f);
    free(f);
    return r;
}

static FILE *freopen_nl(const char *path, const char *mode, FILE *f) {
    int of, ff;
    if (parse_mode(mode, &of, &ff) < 0) return 0;
    fflush(f);
    if (!path) { errno = EINVAL; return 0; }
    int fd = open(path, of, 0666);
    if (fd < 0) return 0;
    if (fd != f->fd) {
        if (dup2(fd, f->fd) < 0) { close(fd); return 0; }
        close(fd);
    }
    f->flags = (f->flags & (F_STATIC | F_OWNBUF | F_SETUP)) | ff;
    f->rpos = f->rlen = f->wlen = 0;
    f->ungot = -1;
    return f;
}

static int setvbuf_nl(FILE *f, char *buf, int mode, size_t size) {
    if (mode != _IONBF && mode != _IOLBF && mode != _IOFBF) return -1;
    fflush(f);
    release(f);
    f->mode = mode;
    if (mode != _IONBF) {
        if (buf && size) { f->buf = (unsigned char *)buf; f->size = size; }
        else {
            f->size = size ? size : BUFSIZ;
            f->buf = malloc(f->size);
            if (!f->buf) { f->mode = _IONBF; f->size = 0; }
            else f->flags |= F_OWNBUF;
        }
    }
    f->flags |= F_SETUP;
    __stdio_exit_hook = flush_all;
    return 0;
}
void setbuf(FILE *f, char *buf) { setvbuf(f, buf, buf ? _IOFBF : _IONBF, BUFSIZ); }

int fileno(FILE *f) { return f->fd; }
int feof(FILE *f) { return (f->flags & F_EOF) != 0; }
int ferror(FILE *f) { return (f->flags & F_ERR) != 0; }
void clearerr(FILE *f) { f->flags &= ~(F_EOF | F_ERR); }

static int fseeko_nl(FILE *f, off_t off, int whence) {
    if (f->wlen && flush_write(f) < 0) return -1;
    if (whence == SEEK_CUR) off -= (off_t)(f->rlen - f->rpos) + (f->ungot >= 0);
    f->rpos = f->rlen = 0;
    f->ungot = -1;
    if (lseek(f->fd, off, whence) < 0) return -1;
    f->flags &= ~F_EOF;
    return 0;
}
int fseek(FILE *f, long off, int whence) { return fseeko(f, off, whence); }

static off_t ftello_nl(FILE *f) {
    off_t pos = lseek(f->fd, 0, SEEK_CUR);
    if (pos < 0) return -1;
    return pos - (off_t)(f->rlen - f->rpos) - (f->ungot >= 0) + (off_t)f->wlen;
}
long ftell(FILE *f) { return ftello(f); }
void rewind(FILE *f) { fseek(f, 0, SEEK_SET); clearerr(f); }
int fgetpos(FILE *f, fpos_t *pos) { off_t p = ftello(f); if (p < 0) return -1; *pos = p; return 0; }
int fsetpos(FILE *f, const fpos_t *pos) { return fseeko(f, *pos, SEEK_SET); }

int remove(const char *path) {
    if (unlink(path) == 0) return 0;
    if (errno == EISDIR) return rmdir(path);
    return -1;
}

FILE *tmpfile(void) {
    char name[] = "/tmp/tmpfileXXXXXX";
    int fd = mkstemp(name);
    if (fd < 0) return 0;
    unlink(name);
    FILE *f = fdopen(fd, "w+");
    if (!f) close(fd);
    return f;
}

/* ---- the public functions: the stream's lock around the work (see the top) ---------- */
int fgetc(FILE *f) {
    __libc_lock(&f->lock);
    int r = fgetc_nl(f);
    __libc_unlock(&f->lock);
    return r;
}

int ungetc(int c, FILE *f) {
    __libc_lock(&f->lock);
    int r = ungetc_nl(c, f);
    __libc_unlock(&f->lock);
    return r;
}

size_t fread(void *restrict p, size_t size, size_t n, FILE *restrict f) {
    __libc_lock(&f->lock);
    size_t r = fread_nl(p, size, n, f);
    __libc_unlock(&f->lock);
    return r;
}

char *fgets(char *restrict s, int n, FILE *restrict f) {
    __libc_lock(&f->lock);
    char * r = fgets_nl(s, n, f);
    __libc_unlock(&f->lock);
    return r;
}

ssize_t getdelim(char **restrict line, size_t *restrict cap, int delim, FILE *restrict f) {
    __libc_lock(&f->lock);
    ssize_t r = getdelim_nl(line, cap, delim, f);
    __libc_unlock(&f->lock);
    return r;
}

size_t fwrite(const void *restrict p, size_t size, size_t n, FILE *restrict f) {
    __libc_lock(&f->lock);
    size_t r = fwrite_nl(p, size, n, f);
    __libc_unlock(&f->lock);
    return r;
}

int fputc(int c, FILE *f) {
    __libc_lock(&f->lock);
    int r = fputc_nl(c, f);
    __libc_unlock(&f->lock);
    return r;
}

int fputs(const char *restrict s, FILE *restrict f) {
    __libc_lock(&f->lock);
    int r = fputs_nl(s, f);
    __libc_unlock(&f->lock);
    return r;
}

int puts(const char *s) {
    __libc_lock(&stdout->lock);
    int r = puts_nl(s);
    __libc_unlock(&stdout->lock);
    return r;
}

int vfprintf(FILE *restrict f, const char *restrict fmt, va_list ap) {
    __libc_lock(&f->lock);
    int r = vfprintf_nl(f, fmt, ap);
    __libc_unlock(&f->lock);
    return r;
}

FILE *freopen(const char *path, const char *mode, FILE *f) {
    __libc_lock(&f->lock);
    FILE * r = freopen_nl(path, mode, f);
    __libc_unlock(&f->lock);
    return r;
}

int setvbuf(FILE *f, char *buf, int mode, size_t size) {
    __libc_lock(&f->lock);
    int r = setvbuf_nl(f, buf, mode, size);
    __libc_unlock(&f->lock);
    return r;
}

int fseeko(FILE *f, off_t off, int whence) {
    __libc_lock(&f->lock);
    int r = fseeko_nl(f, off, whence);
    __libc_unlock(&f->lock);
    return r;
}

off_t ftello(FILE *f) {
    __libc_lock(&f->lock);
    off_t r = ftello_nl(f);
    __libc_unlock(&f->lock);
    return r;
}

/* fork() with threads (libc/pthread.c): take every stream's lock before the fork, so that
 * no stream is copied into the child in the middle of another thread's update, then
 * release them in the parent and reset them in the child (where the owners do not exist).
 * A stream whose owner is blocked in read() (rd above: another thread waiting for input
 * on stdin, a pipe, ...) is not waited for: it may never get input, and its fields are
 * consistent while it waits. Waiting for any other stream sleeps on its lock (a writer
 * blocked on a full pipe can hold it for a long time). phase 0 = before, 1 = parent after,
 * 2 = child after. */
static void fork_lock(FILE *f) {
    if (__libc_lock_unless(&f->lock, &f->reading)) f->fork_held = 1;
}
static void fork_unlock(FILE *f, int phase) {
    static const struct __libc_lock fresh = { 0, 0, 0 };
    if (phase == 2) { f->lock = fresh; f->reading = 0; }
    else if (f->fork_held) __libc_unlock(&f->lock);
    f->fork_held = 0;
}
void __stdio_fork(int phase) {
    static FILE *const fixed[3] = { &f_stdin, &f_stdout, &f_stderr };
    if (phase == 0) {
        __libc_lock(&__stdio_lock);
        __atomic_store_n(&forking, 1, __ATOMIC_SEQ_CST);
        for (int i = 0; i < 3; i++) fork_lock(fixed[i]);
        for (FILE *f = open_list; f; f = f->next) fork_lock(f);
        return;
    }
    struct __libc_lock fresh = { 0, 0, 0 };
    for (FILE *f = open_list; f; f = f->next) fork_unlock(f, phase);
    for (int i = 0; i < 3; i++) fork_unlock(fixed[i], phase);
    __atomic_store_n(&forking, 0, __ATOMIC_SEQ_CST);
    if (phase == 1) __futex_wake(&forking, 0x7fffffff, K36_FUTEX_HINT_LOCK, 1);   /* readers in rd */
    if (phase == 1) __libc_unlock(&__stdio_lock); else __stdio_lock = fresh;
}
