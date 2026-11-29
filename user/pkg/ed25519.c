/* ed25519.c - Ed25519 (RFC 8032), from scratch.
 *
 * Layers, bottom up:
 *   1. The field GF(p), p = 2^255 - 19. An element is five 51-bit limbs (radix 2^51):
 *      v = l0 + l1*2^51 + l2*2^102 + l3*2^153 + l4*2^204. Products use 128-bit
 *      intermediates (gcc's unsigned __int128; on x86_64 a single MUL instruction, no
 *      library call). Because 2^255 = 19 (mod p), a carry out of limb 4 re-enters limb 0
 *      multiplied by 19. Limbs may exceed 51 bits between operations; fe_carry brings
 *      them back, fe_tobytes reduces completely.
 *   2. The curve -x^2 + y^2 = 1 + d x^2 y^2 in extended coordinates (X:Y:Z:T), x = X/Z,
 *      y = Y/Z, xy = T/Z, with the addition and doubling formulas of RFC 8032 5.1.4.
 *   3. Scalars modulo the group order L = 2^252 + 27742317777372353535851937790883648493,
 *      done with a deliberately simple bit-by-bit long division (512 shift/subtract steps,
 *      branch-free).
 *   4. Key generation, signing and verification exactly as RFC 8032 5.1.5 - 5.1.7.
 *
 * Constants d, sqrt(-1) and the base point are computed from their definitions on first
 * use (d = -121665/121666, sqrt(-1) = 2^((p-1)/4), B = the point with y = 4/5, x even),
 * so the only magic numbers in this file are p and L.
 *
 * Side channels: the scalar multiplication is a double-and-always-add ladder with
 * branch-free selection and the scalar reduction is branch-free, but no attempt is made to
 * defend against cache or power analysis beyond that. Signing happens on the repository
 * maintainer's machine; verification handles only public data. */
#include "ed25519.h"
#include "sha512.h"
#include <string.h>

typedef unsigned __int128 u128;
typedef uint64_t fe[5];

#define MASK51 ((1ull << 51) - 1)

/* ---- field arithmetic --------------------------------------------------------------- */

static void fe_copy(fe h, const fe f) { memcpy(h, f, sizeof(fe)); }
static void fe_0(fe h) { memset(h, 0, sizeof(fe)); }
static void fe_1(fe h) { fe_0(h); h[0] = 1; }

static void fe_carry(fe h) {
    uint64_t c;
    c = h[0] >> 51; h[0] &= MASK51; h[1] += c;
    c = h[1] >> 51; h[1] &= MASK51; h[2] += c;
    c = h[2] >> 51; h[2] &= MASK51; h[3] += c;
    c = h[3] >> 51; h[3] &= MASK51; h[4] += c;
    c = h[4] >> 51; h[4] &= MASK51; h[0] += 19 * c;
}

static void fe_add(fe h, const fe f, const fe g) {
    for (int i = 0; i < 5; i++) h[i] = f[i] + g[i];
    fe_carry(h);
}

/* f - g computed as f + 4p - g so no limb goes negative (inputs carried: limbs < 2^52). */
static void fe_sub(fe h, const fe f, const fe g) {
    static const uint64_t fourp[5] = { 0x1FFFFFFFFFFFB4ull, 0x1FFFFFFFFFFFFCull,
                                       0x1FFFFFFFFFFFFCull, 0x1FFFFFFFFFFFFCull,
                                       0x1FFFFFFFFFFFFCull };
    for (int i = 0; i < 5; i++) h[i] = f[i] + fourp[i] - g[i];
    fe_carry(h);
}

static void fe_neg(fe h, const fe f) { fe z; fe_0(z); fe_sub(h, z, f); }

static void fe_mul(fe h, const fe f, const fe g) {
    uint64_t f0 = f[0], f1 = f[1], f2 = f[2], f3 = f[3], f4 = f[4];
    uint64_t g0 = g[0], g1 = g[1], g2 = g[2], g3 = g[3], g4 = g[4];
    uint64_t g1_19 = 19 * g1, g2_19 = 19 * g2, g3_19 = 19 * g3, g4_19 = 19 * g4;
    u128 r0 = (u128)f0 * g0 + (u128)f1 * g4_19 + (u128)f2 * g3_19 + (u128)f3 * g2_19 + (u128)f4 * g1_19;
    u128 r1 = (u128)f0 * g1 + (u128)f1 * g0 + (u128)f2 * g4_19 + (u128)f3 * g3_19 + (u128)f4 * g2_19;
    u128 r2 = (u128)f0 * g2 + (u128)f1 * g1 + (u128)f2 * g0 + (u128)f3 * g4_19 + (u128)f4 * g3_19;
    u128 r3 = (u128)f0 * g3 + (u128)f1 * g2 + (u128)f2 * g1 + (u128)f3 * g0 + (u128)f4 * g4_19;
    u128 r4 = (u128)f0 * g4 + (u128)f1 * g3 + (u128)f2 * g2 + (u128)f3 * g1 + (u128)f4 * g0;
    /* carry the 128-bit sums down to 51-bit limbs */
    r1 += (uint64_t)(r0 >> 51); uint64_t h0 = (uint64_t)r0 & MASK51;
    r2 += (uint64_t)(r1 >> 51); uint64_t h1 = (uint64_t)r1 & MASK51;
    r3 += (uint64_t)(r2 >> 51); uint64_t h2 = (uint64_t)r2 & MASK51;
    r4 += (uint64_t)(r3 >> 51); uint64_t h3 = (uint64_t)r3 & MASK51;
    uint64_t c = (uint64_t)(r4 >> 51); uint64_t h4 = (uint64_t)r4 & MASK51;
    h0 += c * 19;
    h1 += h0 >> 51; h0 &= MASK51;
    h[0] = h0; h[1] = h1; h[2] = h2; h[3] = h3; h[4] = h4;
}

static void fe_sq(fe h, const fe f) { fe_mul(h, f, f); }

/* h = f^e, e a 256-bit little-endian exponent (square and multiply, public exponents only) */
static void fe_pow(fe h, const fe f, const uint8_t e[32]) {
    fe r, b;
    fe_1(r);
    fe_copy(b, f);
    for (int i = 255; i >= 0; i--) {
        fe_sq(r, r);
        if ((e[i / 8] >> (i % 8)) & 1) fe_mul(r, r, b);
    }
    fe_copy(h, r);
}

static void fe_invert(fe h, const fe f) {
    uint8_t e[32];   /* p - 2 = 2^255 - 21 */
    memset(e, 0xff, 32);
    e[0] = 0xeb; e[31] = 0x7f;
    fe_pow(h, f, e);
}

static void fe_pow_p58(fe h, const fe f) {
    uint8_t e[32];   /* (p - 5) / 8 = 2^252 - 3 */
    memset(e, 0xff, 32);
    e[0] = 0xfd; e[31] = 0x0f;
    fe_pow(h, f, e);
}

static void fe_frombytes(fe h, const uint8_t s[32]) {
    uint64_t w[4];
    for (int i = 0; i < 4; i++) {
        uint64_t v = 0;
        for (int j = 7; j >= 0; j--) v = (v << 8) | s[i * 8 + j];
        w[i] = v;
    }
    h[0] = w[0] & MASK51;
    h[1] = ((w[0] >> 51) | (w[1] << 13)) & MASK51;
    h[2] = ((w[1] >> 38) | (w[2] << 26)) & MASK51;
    h[3] = ((w[2] >> 25) | (w[3] << 39)) & MASK51;
    h[4] = (w[3] >> 12) & MASK51;    /* the top bit (bit 255) is ignored */
}

/* Fully reduce to [0, p) and store 32 bytes little-endian. */
static void fe_tobytes(uint8_t s[32], const fe f) {
    fe h;
    fe_copy(h, f);
    fe_carry(h);
    fe_carry(h);
    /* q = floor((h + 19) / 2^255): 1 exactly when h >= p */
    uint64_t q = (h[0] + 19) >> 51;
    q = (h[1] + q) >> 51;
    q = (h[2] + q) >> 51;
    q = (h[3] + q) >> 51;
    q = (h[4] + q) >> 51;
    h[0] += 19 * q;
    uint64_t c;
    c = h[0] >> 51; h[0] &= MASK51; h[1] += c;
    c = h[1] >> 51; h[1] &= MASK51; h[2] += c;
    c = h[2] >> 51; h[2] &= MASK51; h[3] += c;
    c = h[3] >> 51; h[3] &= MASK51; h[4] += c;
    h[4] &= MASK51;                  /* drops q * 2^255 */
    uint64_t w[4];
    w[0] = h[0] | (h[1] << 51);
    w[1] = (h[1] >> 13) | (h[2] << 38);
    w[2] = (h[2] >> 26) | (h[3] << 25);
    w[3] = (h[3] >> 39) | (h[4] << 12);
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 8; j++) s[i * 8 + j] = (uint8_t)(w[i] >> (8 * j));
}

static int fe_isneg(const fe f) { uint8_t s[32]; fe_tobytes(s, f); return s[0] & 1; }
static int fe_iszero(const fe f) {
    uint8_t s[32], acc = 0;
    fe_tobytes(s, f);
    for (int i = 0; i < 32; i++) acc |= s[i];
    return acc == 0;
}
static int fe_equal(const fe a, const fe b) { fe d; fe_sub(d, a, b); return fe_iszero(d); }

/* Branch-free conditional move: h = b ? f : h. */
static void fe_cmov(fe h, const fe f, uint64_t b) {
    uint64_t m = 0 - b;
    for (int i = 0; i < 5; i++) h[i] ^= m & (h[i] ^ f[i]);
}

/* ---- curve constants ------------------------------------------------------------------ */

typedef struct { fe X, Y, Z, T; } ge;

static fe C_d, C_d2, C_sqrtm1;
static ge C_B;
static int consts_ready;

static void fe_small(fe h, uint64_t v) { fe_0(h); h[0] = v; }

static int ge_decode(ge *p, const uint8_t s[32]);

static void init_consts(void) {
    if (consts_ready) return;
    fe a, b;
    /* d = -121665 / 121666 */
    fe_small(a, 121665);
    fe_neg(a, a);
    fe_small(b, 121666);
    fe_invert(b, b);
    fe_mul(C_d, a, b);
    fe_add(C_d2, C_d, C_d);
    /* sqrt(-1) = 2^((p-1)/4), (p-1)/4 = 2^253 - 5 */
    uint8_t e[32];
    memset(e, 0xff, 32);
    e[0] = 0xfb; e[31] = 0x1f;
    fe_small(a, 2);
    fe_pow(C_sqrtm1, a, e);
    consts_ready = 1;
    /* B: y = 4/5 encoded with x's sign bit 0: 0x58 then 31 bytes of 0x66 */
    uint8_t bs[32];
    memset(bs, 0x66, 32);
    bs[0] = 0x58;
    ge_decode(&C_B, bs);
}

/* ---- point arithmetic (RFC 8032 5.1.4) ----------------------------------------------- */

static void ge_identity(ge *p) { fe_0(p->X); fe_1(p->Y); fe_1(p->Z); fe_0(p->T); }

static void ge_add(ge *r, const ge *p, const ge *q) {
    fe A, B, C, D, E, F, G, H, t;
    fe_sub(A, p->Y, p->X); fe_sub(t, q->Y, q->X); fe_mul(A, A, t);
    fe_add(B, p->Y, p->X); fe_add(t, q->Y, q->X); fe_mul(B, B, t);
    fe_mul(C, p->T, q->T); fe_mul(C, C, C_d2);
    fe_mul(D, p->Z, q->Z); fe_add(D, D, D);
    fe_sub(E, B, A); fe_sub(F, D, C); fe_add(G, D, C); fe_add(H, B, A);
    fe_mul(r->X, E, F); fe_mul(r->Y, G, H); fe_mul(r->T, E, H); fe_mul(r->Z, F, G);
}

static void ge_double(ge *r, const ge *p) {
    fe A, B, C, E, F, G, H, t;
    fe_sq(A, p->X); fe_sq(B, p->Y);
    fe_sq(C, p->Z); fe_add(C, C, C);
    fe_add(H, A, B);
    fe_add(t, p->X, p->Y); fe_sq(t, t); fe_sub(E, H, t);
    fe_sub(G, A, B); fe_add(F, C, G);
    fe_mul(r->X, E, F); fe_mul(r->Y, G, H); fe_mul(r->T, E, H); fe_mul(r->Z, F, G);
}

static void ge_cmov(ge *r, const ge *p, uint64_t b) {
    fe_cmov(r->X, p->X, b); fe_cmov(r->Y, p->Y, b); fe_cmov(r->Z, p->Z, b); fe_cmov(r->T, p->T, b);
}

/* r = [k]p, k a 256-bit little-endian scalar: double and always add, select branch-free. */
static void ge_scalarmult(ge *r, const ge *p, const uint8_t k[32]) {
    ge q, t;
    ge_identity(&q);
    for (int i = 255; i >= 0; i--) {
        ge_double(&q, &q);
        ge_add(&t, &q, p);
        ge_cmov(&q, &t, (k[i / 8] >> (i % 8)) & 1);
    }
    *r = q;
}

static void ge_encode(uint8_t s[32], const ge *p) {
    fe zi, x, y;
    fe_invert(zi, p->Z);
    fe_mul(x, p->X, zi);
    fe_mul(y, p->Y, zi);
    fe_tobytes(s, y);
    s[31] |= (uint8_t)(fe_isneg(x) << 7);
}

/* RFC 8032 5.1.3. Returns 0 on success, -1 if s is not a valid point encoding. */
static int ge_decode(ge *p, const uint8_t s[32]) {
    fe y, u, v, v3, x, t;
    int sign = s[31] >> 7;
    fe_frombytes(y, s);
    uint8_t chk[32];
    fe_tobytes(chk, y);                       /* canonical: y < p */
    for (int i = 0; i < 31; i++) if (chk[i] != s[i]) return -1;
    if (chk[31] != (s[31] & 0x7f)) return -1;
    fe one; fe_1(one);
    fe_sq(u, y);
    fe_mul(v, u, C_d);
    fe_sub(u, u, one);                        /* u = y^2 - 1 */
    fe_add(v, v, one);                        /* v = d y^2 + 1 */
    fe_sq(v3, v); fe_mul(v3, v3, v);          /* v^3 */
    fe_sq(x, v3); fe_mul(x, x, v); fe_mul(x, x, u);   /* u v^7 */
    fe_pow_p58(x, x);
    fe_mul(x, x, v3); fe_mul(x, x, u);        /* x = u v^3 (u v^7)^((p-5)/8) */
    fe_sq(t, x); fe_mul(t, t, v);             /* v x^2 */
    if (!fe_equal(t, u)) {
        fe nu; fe_neg(nu, u);
        if (!fe_equal(t, nu)) return -1;
        fe_mul(x, x, C_sqrtm1);
    }
    if (fe_iszero(x) && sign) return -1;
    if (fe_isneg(x) != sign) fe_neg(x, x);
    fe_copy(p->X, x);
    fe_copy(p->Y, y);
    fe_1(p->Z);
    fe_mul(p->T, x, y);
    return 0;
}

/* ---- scalars modulo L ------------------------------------------------------------------ */

static const uint32_t L32[8] = { 0x5cf5d3ed, 0x5812631a, 0xa2f79cd6, 0x14def9de,
                                 0x00000000, 0x00000000, 0x00000000, 0x10000000 };

/* out = in (64 bytes, little-endian) mod L, as 32 bytes. Bit-serial long division: the
 * remainder stays below 2L < 2^254, so 8 words are enough; each step subtracts L when
 * the remainder is >= L, chosen with a mask instead of a branch. */
static void sc_reduce(uint8_t out[32], const uint8_t in[64]) {
    uint32_t r[8] = { 0 };
    for (int bit = 511; bit >= 0; bit--) {
        uint32_t carry = (in[bit / 8] >> (bit % 8)) & 1;
        for (int i = 0; i < 8; i++) {
            uint32_t nc = r[i] >> 31;
            r[i] = (r[i] << 1) | carry;
            carry = nc;
        }
        uint32_t t[8];
        uint64_t borrow = 0;
        for (int i = 0; i < 8; i++) {
            uint64_t d = (uint64_t)r[i] - L32[i] - borrow;
            t[i] = (uint32_t)d;
            borrow = (d >> 63) & 1;
        }
        uint32_t keep = (uint32_t)0 - (uint32_t)borrow;   /* all ones: r < L, keep r */
        for (int i = 0; i < 8; i++) r[i] = (r[i] & keep) | (t[i] & ~keep);
    }
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 4; j++) out[i * 4 + j] = (uint8_t)(r[i] >> (8 * j));
}

static void load32w(uint32_t w[8], const uint8_t s[32]) {
    for (int i = 0; i < 8; i++)
        w[i] = (uint32_t)s[i * 4] | (uint32_t)s[i * 4 + 1] << 8 | (uint32_t)s[i * 4 + 2] << 16 |
               (uint32_t)s[i * 4 + 3] << 24;
}

/* s = (a * b + c) mod L; a, b, c are 32-byte little-endian numbers below 2^256. */
static void sc_muladd(uint8_t s[32], const uint8_t a[32], const uint8_t b[32], const uint8_t c[32]) {
    uint32_t aw[8], bw[8], cw[8], t[17];
    load32w(aw, a); load32w(bw, b); load32w(cw, c);
    memset(t, 0, sizeof t);
    for (int i = 0; i < 8; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < 8; j++) {
            uint64_t cur = (uint64_t)aw[i] * bw[j] + t[i + j] + carry;
            t[i + j] = (uint32_t)cur;
            carry = cur >> 32;
        }
        t[i + 8] = (uint32_t)carry;
    }
    uint64_t carry = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t cur = (uint64_t)t[i] + (i < 8 ? cw[i] : 0) + carry;
        t[i] = (uint32_t)cur;
        carry = cur >> 32;
    }
    /* a*b < 2^512 - 2^257 + 1, so adding c < 2^256 cannot overflow 512 bits */
    uint8_t wide[64];
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 4; j++) wide[i * 4 + j] = (uint8_t)(t[i] >> (8 * j));
    sc_reduce(s, wide);
}

/* 1 if s (32 bytes little-endian) < L */
static int sc_is_canonical(const uint8_t s[32]) {
    uint32_t w[8];
    load32w(w, s);
    for (int i = 7; i >= 0; i--) {
        if (w[i] < L32[i]) return 1;
        if (w[i] > L32[i]) return 0;
    }
    return 0;
}

/* ---- Ed25519 (RFC 8032 5.1.5 - 5.1.7) --------------------------------------------------- */

static void expand_seed(const uint8_t seed[32], uint8_t a[32], uint8_t prefix[32]) {
    uint8_t h[64];
    sha512(seed, 32, h);
    h[0] &= 248;          /* clear the low 3 bits (cofactor 8) */
    h[31] &= 127;         /* clear bit 255 */
    h[31] |= 64;          /* set bit 254 */
    memcpy(a, h, 32);
    memcpy(prefix, h + 32, 32);
    memset(h, 0, sizeof h);
}

void ed25519_public_key(uint8_t pub[32], const uint8_t seed[32]) {
    init_consts();
    uint8_t a[32], prefix[32];
    expand_seed(seed, a, prefix);
    ge A;
    ge_scalarmult(&A, &C_B, a);
    ge_encode(pub, &A);
    memset(a, 0, 32);
    memset(prefix, 0, 32);
}

void ed25519_sign(uint8_t sig[64], const void *msg, size_t len, const uint8_t seed[32],
                  const uint8_t pub[32]) {
    init_consts();
    uint8_t a[32], prefix[32], h[64], r[32], k[32];
    expand_seed(seed, a, prefix);
    struct sha512 c;
    sha512_init(&c);                              /* r = SHA-512(prefix || M) mod L */
    sha512_update(&c, prefix, 32);
    sha512_update(&c, msg, len);
    sha512_final(&c, h);
    sc_reduce(r, h);
    ge R;
    ge_scalarmult(&R, &C_B, r);
    ge_encode(sig, &R);
    sha512_init(&c);                              /* k = SHA-512(R || A || M) mod L */
    sha512_update(&c, sig, 32);
    sha512_update(&c, pub, 32);
    sha512_update(&c, msg, len);
    sha512_final(&c, h);
    sc_reduce(k, h);
    sc_muladd(sig + 32, k, a, r);                 /* S = (r + k * a) mod L */
    memset(a, 0, 32); memset(prefix, 0, 32); memset(r, 0, 32);
}

int ed25519_verify(const uint8_t sig[64], const void *msg, size_t len, const uint8_t pub[32]) {
    init_consts();
    ge A, R, sB, kA;
    if (!sc_is_canonical(sig + 32)) return 0;
    if (ge_decode(&A, pub) < 0) return 0;
    if (ge_decode(&R, sig) < 0) return 0;
    uint8_t h[64], k[32];
    struct sha512 c;
    sha512_init(&c);
    sha512_update(&c, sig, 32);
    sha512_update(&c, pub, 32);
    sha512_update(&c, msg, len);
    sha512_final(&c, h);
    sc_reduce(k, h);
    ge_scalarmult(&sB, &C_B, sig + 32);
    ge_scalarmult(&kA, &A, k);
    ge_add(&kA, &kA, &R);                         /* R + [k]A */
    uint8_t e1[32], e2[32];
    ge_encode(e1, &sB);
    ge_encode(e2, &kA);
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) diff |= e1[i] ^ e2[i];
    return diff == 0;
}
