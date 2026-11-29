/* stdio.c - buffered streams.
 *
 * A FILE is a file descriptor plus one buffer that is used either for reading or for
 * writing at any moment:
 *   reading: buf[rpos..rlen) holds bytes read from the fd but not yet given to the program;
 *   writing: buf[0..wlen) holds bytes the program wrote that are not yet in the fd.
 * Switching direction flushes pending writes, or seeks back over unread bytes.
 * Buffering modes: _IONBF (stderr), _IOLBF (a stream on a terminal: flushed at every '\n'
 * and before reading from any stream), _IOFBF (everything else: flushed when full).
 * All open streams are on a linked list so exit() can flush them. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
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
};

static unsigned char stdin_buf[BUFSIZ], stdout_buf[BUFSIZ];
static struct _k36_file f_stdin = { 0, F_READ | F_STATIC, _IOFBF, -1, stdin_buf, BUFSIZ, 0, 0, 0, 0 };
static struct _k36_file f_stdout = { 1, F_WRITE | F_STATIC, _IOFBF, -1, stdout_buf, BUFSIZ, 0, 0, 0, 0 };
static struct _k36_file f_stderr = { 2, F_WRITE | F_STATIC | F_SETUP, _IONBF, -1, 0, 0, 0, 0, 0, 0 };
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

int fflush(FILE *f) {
    if (!f) { flush_all(); return 0; }
    if (f->wlen) return flush_write(f);
    if (f->rlen > f->rpos || f->ungot >= 0) drop_read(f);
    return 0;
}

static void flush_all(void) {
    fflush(stdout);
    for (FILE *f = open_list; f; f = f->next)
        if (f->wlen) flush_write(f);
}

/* Before blocking on input, push out line-buffered output (the prompt before a read). */
static void flush_linebuffered(void) {
    if (f_stdout.mode == _IOLBF && f_stdout.wlen) flush_write(&f_stdout);
    for (FILE *f = open_list; f; f = f->next)
        if (f->mode == _IOLBF && f->wlen) flush_write(f);
}

/* Refill the read buffer. Returns the number of bytes now available, 0 on EOF/error. */
static size_t fill(FILE *f) {
    if (!(f->flags & F_READ)) { f->flags |= F_ERR; errno = EBADF; return 0; }
    setup(f);
    if (f->wlen && flush_write(f) < 0) return 0;
    flush_linebuffered();
    if (!f->buf) { /* unbuffered input: a one-byte buffer in the ungot slot */
        unsigned char c;
        ssize_t r;
        do r = read(f->fd, &c, 1); while (r < 0 && errno == EINTR);
        if (r <= 0) { f->flags |= r == 0 ? F_EOF : F_ERR; return 0; }
        f->ungot = c;
        return 1;
    }
    ssize_t r;
    do r = read(f->fd, f->buf, f->size); while (r < 0 && errno == EINTR);
    if (r <= 0) { f->flags |= r == 0 ? F_EOF : F_ERR; f->rpos = f->rlen = 0; return 0; }
    f->rpos = 0;
    f->rlen = (size_t)r;
    return (size_t)r;
}

int fgetc(FILE *f) {
    if (f->ungot >= 0) { int c = f->ungot; f->ungot = -1; return c; }
    if (f->rpos < f->rlen) return f->buf[f->rpos++];
    if (!fill(f)) return EOF;
    if (f->ungot >= 0) { int c = f->ungot; f->ungot = -1; return c; }
    return f->buf[f->rpos++];
}
int getc(FILE *f) { return fgetc(f); }
int getchar(void) { return fgetc(stdin); }

int ungetc(int c, FILE *f) {
    if (c == EOF) return EOF;
    if (f->ungot >= 0) {
        if (f->rpos > 0) { f->buf[--f->rpos] = (unsigned char)f->ungot; }
        else return EOF;
    }
    f->ungot = (unsigned char)c;
    f->flags &= ~F_EOF;
    return (unsigned char)c;
}

size_t fread(void *restrict p, size_t size, size_t n, FILE *restrict f) {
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
            ssize_t r;
            do r = read(f->fd, out + got, want - got); while (r < 0 && errno == EINTR);
            if (r <= 0) { f->flags |= r == 0 ? F_EOF : F_ERR; break; }
            got += (size_t)r;
            continue;
        }
        if (!fill(f)) break;
        if (f->ungot >= 0) { out[got++] = (unsigned char)f->ungot; f->ungot = -1; }
    }
    return got / size;
}

char *fgets(char *restrict s, int n, FILE *restrict f) {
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

ssize_t getdelim(char **restrict line, size_t *restrict cap, int delim, FILE *restrict f) {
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

size_t fwrite(const void *restrict p, size_t size, size_t n, FILE *restrict f) {
    if (!size || !n) return 0;
    return put_bytes(f, p, size * n) / size;
}

int fputc(int c, FILE *f) {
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
int fputs(const char *restrict s, FILE *restrict f) {
    size_t n = strlen(s);
    return put_bytes(f, s, n) == n ? 1 : EOF;
}
int puts(const char *s) {
    if (fputs(s, stdout) == EOF) return EOF;
    return fputc('\n', stdout) == EOF ? EOF : 1;
}

/* ---- printf to streams ------------------------------------------------------------ */
static void file_put(struct __fmt_sink *s, const char *p, size_t n) { put_bytes(s->ctx, p, n); }

int vfprintf(FILE *restrict f, const char *restrict fmt, va_list ap) {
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
    f->next = open_list;
    open_list = f;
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
    if (f->wlen && flush_write(f) < 0) r = EOF;
    if (close(f->fd) < 0) r = EOF;
    if (f->flags & F_STATIC) { f->flags |= F_ERR; return r; }
    for (FILE **pp = &open_list; *pp; pp = &(*pp)->next)
        if (*pp == f) { *pp = f->next; break; }
    release(f);
    free(f);
    return r;
}

FILE *freopen(const char *path, const char *mode, FILE *f) {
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

int setvbuf(FILE *f, char *buf, int mode, size_t size) {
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

int fseeko(FILE *f, off_t off, int whence) {
    if (f->wlen && flush_write(f) < 0) return -1;
    if (whence == SEEK_CUR) off -= (off_t)(f->rlen - f->rpos) + (f->ungot >= 0);
    f->rpos = f->rlen = 0;
    f->ungot = -1;
    if (lseek(f->fd, off, whence) < 0) return -1;
    f->flags &= ~F_EOF;
    return 0;
}
int fseek(FILE *f, long off, int whence) { return fseeko(f, off, whence); }

off_t ftello(FILE *f) {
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
