/* hc_anchors.c - PEM certificates -> BearSSL trust anchors, for --cacert/--ca-certificate
 * at run time and for mkcacerts (which turns the Mozilla CA set into cacerts.c). */
#include <stdlib.h>
#include <string.h>

#include <bearssl.h>

#include "hc.h"

struct dnbuf { unsigned char *p; size_t len, cap; int oom; };
static void dn_append(void *ctx, const void *buf, size_t len) {
    struct dnbuf *d = ctx;
    if (d->oom) return;
    if (d->len + len > d->cap) {
        size_t nc = (d->len + len) * 2;
        unsigned char *np = realloc(d->p, nc);
        if (!np) { d->oom = 1; return; }
        d->p = np;
        d->cap = nc;
    }
    memcpy(d->p + d->len, buf, len);
    d->len += len;
}

static void *dupmem(const void *p, size_t n) {
    void *q = malloc(n ? n : 1);
    if (q) memcpy(q, p, n);
    return q;
}

/* One DER certificate -> trust anchor (as BearSSL's own tools do: subject DN + public key;
 * flagged CA if basicConstraints says so). 0 ok, -1 undecodable/unsupported. */
static int der_to_anchor(const unsigned char *der, size_t len, br_x509_trust_anchor *ta) {
    br_x509_decoder_context *dc = malloc(sizeof *dc);
    struct dnbuf dn = { 0, 0, 0, 0 };
    if (!dc) return -1;
    br_x509_decoder_init(dc, dn_append, &dn);
    br_x509_decoder_push(dc, der, len);
    const br_x509_pkey *pk = br_x509_decoder_get_pkey(dc);
    int ret = -1;
    if (pk && !dn.oom) {
        memset(ta, 0, sizeof *ta);
        ta->dn.data = dn.p;
        ta->dn.len = dn.len;
        ta->flags = br_x509_decoder_isCA(dc) ? BR_X509_TA_CA : 0;
        ta->pkey.key_type = pk->key_type;
        if (pk->key_type == BR_KEYTYPE_RSA) {
            ta->pkey.key.rsa.n = dupmem(pk->key.rsa.n, pk->key.rsa.nlen);
            ta->pkey.key.rsa.nlen = pk->key.rsa.nlen;
            ta->pkey.key.rsa.e = dupmem(pk->key.rsa.e, pk->key.rsa.elen);
            ta->pkey.key.rsa.elen = pk->key.rsa.elen;
            ret = ta->pkey.key.rsa.n && ta->pkey.key.rsa.e ? 0 : -1;
        } else if (pk->key_type == BR_KEYTYPE_EC) {
            ta->pkey.key.ec.curve = pk->key.ec.curve;
            ta->pkey.key.ec.q = dupmem(pk->key.ec.q, pk->key.ec.qlen);
            ta->pkey.key.ec.qlen = pk->key.ec.qlen;
            ret = ta->pkey.key.ec.q ? 0 : -1;
        }
    }
    if (ret) free(dn.p);
    free(dc);
    return ret;
}

int hc_anchors_from_pem(const unsigned char *pem, size_t len, br_x509_trust_anchor **out, int *bad) {
    br_pem_decoder_context pc;
    struct dnbuf der = { 0, 0, 0, 0 };
    br_x509_trust_anchor *tas = NULL;
    int n = 0, cap = 0, inside = 0, is_cert = 0;
    *bad = 0;
    br_pem_decoder_init(&pc);
    while (len > 0) {
        size_t k = br_pem_decoder_push(&pc, pem, len);
        pem += k;
        len -= k;
        switch (br_pem_decoder_event(&pc)) {
        case BR_PEM_BEGIN_OBJ:
            is_cert = !strcmp(br_pem_decoder_name(&pc), "CERTIFICATE") ||
                      !strcmp(br_pem_decoder_name(&pc), "X509 CERTIFICATE") ||
                      !strcmp(br_pem_decoder_name(&pc), "TRUSTED CERTIFICATE");
            der.len = 0;
            inside = 1;
            br_pem_decoder_setdest(&pc, is_cert ? dn_append : NULL, &der);
            break;
        case BR_PEM_END_OBJ:
            if (inside && is_cert) {
                if (der.oom) goto fail;
                if (n == cap) {
                    cap = cap ? cap * 2 : 16;
                    br_x509_trust_anchor *nt = realloc(tas, (size_t)cap * sizeof *tas);
                    if (!nt) goto fail;
                    tas = nt;
                }
                if (der_to_anchor(der.p, der.len, &tas[n]) == 0) n++;
                else (*bad)++;
            }
            inside = 0;
            break;
        case BR_PEM_ERROR:
            goto fail;
        }
    }
    if (inside) goto fail;                        /* truncated object */
    free(der.p);
    *out = tas;
    return n;
fail:
    free(der.p);
    free(tas);
    return -1;
}
