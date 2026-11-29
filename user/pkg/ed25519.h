/* ed25519.h - Ed25519 signatures (RFC 8032 section 5.1), written from scratch for kern36's
 * package manager: repository indexes are signed with Ed25519.
 *
 * Keys: a 32-byte secret SEED (from which everything is derived) and a 32-byte public key.
 * Signatures are 64 bytes. All functions are pure (no global state but constants computed
 * on first use). Verification is the RFC 8032 cofactorless check [S]B == R + [k]A with
 * canonical-encoding checks on S (< L) and on A and R (y < p). */
#ifndef K36_ED25519_H
#define K36_ED25519_H
#include <stddef.h>
#include <stdint.h>

#define ED25519_SEED 32
#define ED25519_PUBLIC 32
#define ED25519_SIG 64

/* Derive the public key from a 32-byte seed. */
void ed25519_public_key(uint8_t pub[ED25519_PUBLIC], const uint8_t seed[ED25519_SEED]);
/* Sign msg with the seed (pub must belong to the seed). */
void ed25519_sign(uint8_t sig[ED25519_SIG], const void *msg, size_t len,
                  const uint8_t seed[ED25519_SEED], const uint8_t pub[ED25519_PUBLIC]);
/* 1 if sig is a valid signature of msg under pub, 0 otherwise. */
int ed25519_verify(const uint8_t sig[ED25519_SIG], const void *msg, size_t len,
                   const uint8_t pub[ED25519_PUBLIC]);
#endif
