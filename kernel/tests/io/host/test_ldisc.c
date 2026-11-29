/* Host unit test of the terminal line discipline (kernel/tty/ldisc.c). */
#include <stdio.h>
#include <string.h>
#include "ldisc.h"

static int pass, fail;
#define CHECK(c, n) do { if (c) pass++; else { fail++; printf("FAIL %s (line %d)\n", n, __LINE__); } } while (0)

static char echo[65536];
static size_t echo_len;
static int sigs[16], nsig;
static void out(void *ctx, const char *s, size_t n) {
    (void)ctx;
    if (echo_len + n < sizeof echo) { memcpy(echo + echo_len, s, n); echo_len += n; }
}
static void sig(void *ctx, int s) { (void)ctx; if (nsig < 16) sigs[nsig++] = s; }

static struct ldisc ld;
static void reset(void) { ldisc_init(&ld, out, sig, NULL); echo_len = 0; nsig = 0; }
static void type(const char *s) { while (*s) ldisc_receive(&ld, (uint8_t)*s++); }
static void typen(const char *s, size_t n) { for (size_t i = 0; i < n; i++) ldisc_receive(&ld, (uint8_t)s[i]); }
static size_t rd(char *b, size_t cap, int *eof) { return ldisc_read(&ld, (uint8_t *)b, cap, eof); }
static int echo_is(const char *s) { return echo_len == strlen(s) && !memcmp(echo, s, echo_len); }

static void canonical(void) {
    char b[5000];
    int eof;
    reset();
    type("abc");
    CHECK(!ldisc_readable(&ld) && rd(b, 100, &eof) == 0 && !eof, "no line yet");
    type("\r");
    CHECK(ldisc_readable(&ld), "line after CR (ICRNL)");
    CHECK(rd(b, 100, &eof) == 4 && !memcmp(b, "abc\n", 4), "read the line");
    CHECK(echo_is("abc\r\n"), "echo with ONLCR");
    reset();
    type("hello\x7f\x7fp\n");
    CHECK(rd(b, 100, &eof) == 5 && !memcmp(b, "help\n", 5), "erase");
    CHECK(echo_is("hello\b \b\b \bp\r\n"), "ECHOE erase echo");
    reset();
    type("\x7f\x7f" "x\n");
    CHECK(rd(b, 100, &eof) == 2 && echo_is("x\r\n"), "erase on empty line does nothing");
    reset();
    type("one two  \x17three\n");
    CHECK(rd(b, 100, &eof) == 10 && !memcmp(b, "one three\n", 10), "werase eats blanks then a word");
    reset();
    type("foo bar\x17" "baz\n");
    CHECK(rd(b, 100, &eof) == 8 && !memcmp(b, "foo baz\n", 8), "word erase removes 'bar'");
    reset();
    type("garbage\x15ok\n");
    CHECK(rd(b, 100, &eof) == 3 && !memcmp(b, "ok\n", 3), "kill line");
    reset();
    type("\x04");
    CHECK(ldisc_readable(&ld) && rd(b, 100, &eof) == 0 && eof, "EOF on empty line");
    CHECK(!ldisc_readable(&ld), "EOF record consumed");
    reset();
    type("abc\x04");
    CHECK(rd(b, 100, &eof) == 3 && !eof && !memcmp(b, "abc", 3), "EOF after text: line without NL");
    type("\x04");
    CHECK(rd(b, 100, &eof) == 0 && eof, "then a real EOF");
    reset();
    type("one\ntwo\n");
    CHECK(rd(b, 100, &eof) == 4 && !memcmp(b, "one\n", 4), "one line per read");
    CHECK(rd(b, 100, &eof) == 4 && !memcmp(b, "two\n", 4), "second line");
    reset();
    type("abcdefgh\n");
    CHECK(rd(b, 3, &eof) == 3 && rd(b + 3, 3, &eof) == 3 && rd(b + 6, 10, &eof) == 3 &&
          !memcmp(b, "abcdefgh\n", 9), "small reads split a line");
    CHECK(!ldisc_readable(&ld), "line fully consumed");
    reset();
    type("a\x16\x03" "b\n");
    CHECK(rd(b, 100, &eof) == 4 && !memcmp(b, "a\x03" "b\n", 4) && nsig == 0, "VLNEXT quotes ^C");
    CHECK(echo_is("a^\b^Cb\r\n"), "VLNEXT echo");
    reset();
    type("x\x03");
    CHECK(nsig == 1 && sigs[0] == K_SIGINT && !ldisc_readable(&ld), "^C: SIGINT, input flushed");
    CHECK(echo_is("x^C"), "^C echoed");
    type("\x1c");
    CHECK(nsig == 2 && sigs[1] == K_SIGQUIT, "^\\: SIGQUIT");
    type("\x1a");
    CHECK(nsig == 2, "^Z swallowed, no signal (no job control)");
    reset();
    ld.t.c_lflag |= K_NOFLSH;
    type("keep\n" "x\x03");
    CHECK(rd(b, 100, &eof) == 5, "NOFLSH keeps queued input");
    reset();
    ld.t.c_lflag &= ~(uint32_t)K_ISIG;
    type("\x03\n");
    CHECK(rd(b, 100, &eof) == 2 && b[0] == 3 && nsig == 0, "ISIG off: ^C is data");
    reset();
    ld.t.c_iflag |= K_IGNCR;
    type("a\rb\n");
    CHECK(rd(b, 100, &eof) == 3 && !memcmp(b, "ab\n", 3), "IGNCR");
    reset();
    ld.t.c_lflag &= ~(uint32_t)K_ECHO;
    type("secret\n");
    CHECK(echo_len == 0 && rd(b, 100, &eof) == 7, "ECHO off: nothing echoed");
    reset();
    ld.t.c_lflag &= ~(uint32_t)K_ECHO;
    ld.t.c_lflag |= K_ECHONL;
    type("pw\n");
    CHECK(echo_is("\r\n"), "ECHONL echoes only the newline");
    reset();
    ld.t.c_cc[K_VEOL] = ';';
    type("ab;cd\n");
    CHECK(rd(b, 100, &eof) == 3 && !memcmp(b, "ab;", 3), "VEOL ends a line");
    reset();
    type("\x01\n");
    CHECK(echo_is("^A\r\n"), "ECHOCTL shows ^A");
    reset();
    type("\x01\x7f");
    CHECK(echo_is("^A\b \b\b \b"), "erasing a ^A erases two columns");
    reset();
    type("ab\t\x7f");
    CHECK(echo_is("ab\t\b\b\b\b\b\b"), "erasing a tab at column 2 moves back 6 columns");
    reset();
    typen("\0a\n", 3);     /* NUL must not match the disabled VEOL/VEOL2 (== 0) */
    CHECK(rd(b, 100, &eof) == 3 && b[0] == 0, "NUL is data, disabled c_cc entries never match");
    /* a line longer than the buffer: excess dropped, newline still accepted */
    reset();
    static char lng[6000];
    memset(lng, 'x', sizeof lng);
    typen(lng, sizeof lng);
    type("\n");
    size_t n = rd(b, sizeof b, &eof);
    CHECK(n == LD_BUF && b[n - 1] == '\n', "over-long line truncated to 4095 + newline");
    /* reader not keeping up: lines beyond the queue are dropped, never overflow */
    reset();
    for (int i = 0; i < 2000; i++) type("abc\n");
    size_t tot = 0;
    while ((n = rd(b, sizeof b, &eof)) > 0) tot += n;
    CHECK(tot > 0 && tot <= LD_BUF, "flooded queue bounded");
}

static void raw(void) {
    char b[100];
    int eof;
    reset();
    struct k_termios t = ld.t;
    t.c_lflag &= ~(uint32_t)(K_ICANON | K_ECHO);
    ldisc_set_termios(&ld, &t);
    type("q");
    CHECK(ldisc_readable(&ld) && rd(b, 100, &eof) == 1 && b[0] == 'q', "raw: byte at once");
    type("\x1b[A");
    CHECK(ldisc_queued(&ld) == 3 && rd(b, 2, &eof) == 2 && rd(b + 2, 9, &eof) == 1 &&
          !memcmp(b, "\x1b[A", 3), "raw: arrow key bytes");
    type("\x7f\x15\x04");
    CHECK(rd(b, 100, &eof) == 3 && b[0] == 0x7f && b[2] == 4, "raw: editing chars are data");
    CHECK(echo_len == 0, "raw without ECHO: silent");
    /* canonical -> raw keeps the partial line */
    reset();
    type("done\npart");
    t = ld.t;
    t.c_lflag &= ~(uint32_t)K_ICANON;
    ldisc_set_termios(&ld, &t);
    CHECK(rd(b, 100, &eof) == 9 && !memcmp(b, "done\npart", 9), "switch to raw: everything readable");
    /* raw -> canonical: queued bytes become one line */
    type("xyz");
    t.c_lflag |= K_ICANON;
    ldisc_set_termios(&ld, &t);
    CHECK(ldisc_readable(&ld) && rd(b, 100, &eof) == 3, "switch to canonical: raw bytes readable");
    ldisc_flush_input(&ld);
    CHECK(ldisc_queued(&ld) == 0 && !ldisc_readable(&ld), "flush");
}

static void output(void) {
    reset();
    ldisc_write(&ld, (const uint8_t *)"a\nb", 3);
    CHECK(echo_is("a\r\nb"), "ONLCR");
    reset();
    ld.t.c_oflag &= ~(uint32_t)K_OPOST;
    ldisc_write(&ld, (const uint8_t *)"a\nb", 3);
    CHECK(echo_is("a\nb"), "OPOST off: raw output");
    reset();
    ld.t.c_oflag |= K_OCRNL;
    ldisc_write(&ld, (const uint8_t *)"a\rb", 3);
    CHECK(echo_is("a\nb"), "OCRNL");
    reset();
    ld.t.c_oflag |= K_ONOCR;
    ldisc_write(&ld, (const uint8_t *)"\rab\r", 4);
    CHECK(echo_is("ab\r"), "ONOCR drops CR at column 0");
    reset();
    static uint8_t big[10000];
    memset(big, 'y', sizeof big);
    ldisc_write(&ld, big, sizeof big);
    CHECK(echo_len == sizeof big, "large output passes through");
}

int main(void) {
    canonical();
    raw();
    output();
    printf("test_ldisc: %d passed, %d failed\n", pass, fail);
    return fail != 0;
}
