/* sha512.h - SHA-512 (FIPS 180-4), written from scratch for Ed25519 (RFC 8032 uses
 * SHA-512 for key expansion and for the challenge hash). Portable C: compiles against
 * kern36's C library and the host's. */
#ifndef K36_SHA512_H
#define K36_SHA512_H
#include <stddef.h>
#include <stdint.h>

#define SHA512_DIGEST 64
#define SHA512_BLOCK 128

struct sha512 {
    uint64_t h[8];
    uint64_t len;          /* bytes hashed so far (2^64 bytes is plenty) */
    uint8_t buf[128];
    size_t nbuf;
};

void sha512_init(struct sha512 *c);
void sha512_update(struct sha512 *c, const void *data, size_t n);
void sha512_final(struct sha512 *c, uint8_t out[SHA512_DIGEST]);
void sha512(const void *data, size_t n, uint8_t out[SHA512_DIGEST]);
#endif
