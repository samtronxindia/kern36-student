/* crypt.h - password hashing for kern36 (milestone 4). See docs/security.md, "Password hashes".
 *
 * Format of a hash, as stored in the second field of /etc/shadow:
 *
 *     $k36$ITERATIONS$SALT$HASH
 *
 *   ITERATIONS  decimal, 1000 .. 10000000 (new hashes: CRYPT_K36_ITERATIONS)
 *   SALT        16 random bytes as 32 lowercase hex digits
 *   HASH        PBKDF2-HMAC-SHA256(password, SALT bytes, ITERATIONS), 32 bytes as 64 hex digits
 *
 * A shadow field that does not start with "$k36$" (for example "!", "*", "!$k36$...", or an
 * empty field) never matches any password: such accounts cannot log in with a password. */
#ifndef _CRYPT_H
#define _CRYPT_H
#include <stddef.h>

#define CRYPT_K36_PREFIX "$k36$"
#define CRYPT_K36_ITERATIONS 20000
#define CRYPT_K36_MAX 128          /* buffer size that holds any hash string */

/* POSIX-like crypt(): hash key with the iteration count and salt taken from setting (an
 * existing hash string); returns a static buffer, or NULL (errno EINVAL) if setting is not
 * a valid $k36$ string. */
char *crypt(const char *key, const char *setting);
/* A new hash of key with a fresh random salt (getrandom) into out (CRYPT_K36_MAX bytes).
 * 0, or -1 (errno set). */
int crypt_make(const char *key, char *out, size_t cap);
/* 1 if key matches hash, else 0. The comparison takes the same time wherever the first
 * difference is (no early exit), so timing does not leak how much of a guess was right. */
int crypt_verify(const char *key, const char *hash);

/* Read a password from the terminal (/dev/tty, else standard input) with echo off,
 * printing prompt to the terminal (else standard error). Echo is restored even if a
 * signal (Ctrl+C) arrives, after which the signal is re-raised. Returns buf (the line
 * without its newline, NUL-terminated) or NULL on end of file / error. Lines longer than
 * cap-1 are read completely but truncated. */
char *getpass_tty(const char *prompt, char *buf, size_t cap);
#endif
