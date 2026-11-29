/* sha256.h - SHA-256 (FIPS 180-4), HMAC-SHA256 (RFC 2104) and PBKDF2-HMAC-SHA256
 * (RFC 8018), written from scratch for kern36's password hashes (see <crypt.h>). */
#ifndef _SHA256_H
#define _SHA256_H
#include <stddef.h>
#include <stdint.h>

#define SHA256_DIGEST 32
#define SHA256_BLOCK 64

struct sha256 {
    uint32_t h[8];          /* chaining state */
    uint64_t len;           /* bytes hashed so far */
    uint8_t buf[64];        /* partial block */
    size_t nbuf;
};

void sha256_init(struct sha256 *c);
void sha256_update(struct sha256 *c, const void *data, size_t n);
void sha256_final(struct sha256 *c, uint8_t out[SHA256_DIGEST]);   /* wipes the context */
void sha256(const void *data, size_t n, uint8_t out[SHA256_DIGEST]);

/* HMAC-SHA256(key, msg). */
void hmac_sha256(const void *key, size_t klen, const void *msg, size_t mlen, uint8_t out[SHA256_DIGEST]);
/* PBKDF2-HMAC-SHA256(password, salt, iterations) -> dklen bytes. */
void pbkdf2_sha256(const void *pw, size_t pwlen, const void *salt, size_t slen, uint32_t iterations,
                   uint8_t *out, size_t dklen);
/* Overwrite memory in a way the compiler may not optimise away. */
void explicit_bzero(void *p, size_t n);
#endif
