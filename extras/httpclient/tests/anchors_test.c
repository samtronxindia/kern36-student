/* anchors_test - check the built-in trust anchors (cacerts.c) with BearSSL's own validator.
 * A test helper of the wget/curl tests, not packaged.
 *
 *   anchors_test BUNDLE.pem
 *
 * For every certificate of BUNDLE (ca-bundle.pem: the Mozilla roots), runs br_x509_minimal
 * with the BUILT-IN anchors on the one-certificate chain "the root itself", at the current
 * time, without a server name. A self-signed root is then accepted only after its signature
 * verifies with the key of the built-in anchor of the same name - so this exercises every
 * anchor (DN encoding, RSA and EC keys, curves, hash functions) the way a real handshake
 * uses it. Prints one line per failure and "anchors_test: N/M ok". Exit status 0 if all ok. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hc.h"

struct buf { unsigned char *p; size_t len, cap; };
static void app(void *ctx, const void *d, size_t n) {
    struct buf *b = ctx;
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2;
        b->p = realloc(b->p, b->cap);
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: anchors_test BUNDLE.pem\n"); return 2; }
    int fd = open(argv[1], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) { perror(argv[1]); return 2; }
    unsigned char *pem = malloc((size_t)st.st_size);
    if (read(fd, pem, (size_t)st.st_size) != st.st_size) { perror("read"); return 2; }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    br_pem_decoder_context pc;
    br_pem_decoder_init(&pc);
    struct buf der = { 0, 0, 0 };
    int total = 0, good = 0;
    size_t len = (size_t)st.st_size, off = 0;
    while (off < len) {
        off += br_pem_decoder_push(&pc, pem + off, len - off);
        int ev = br_pem_decoder_event(&pc);
        if (ev == BR_PEM_BEGIN_OBJ) {
            der.len = 0;
            br_pem_decoder_setdest(&pc, app, &der);
        } else if (ev == BR_PEM_END_OBJ) {
            static br_x509_minimal_context xc;
            br_x509_minimal_init_full(&xc, hc_builtin_anchors, hc_builtin_anchors_num);
            br_x509_minimal_set_time(&xc, (uint32_t)(now.tv_sec / 86400 + 719528), (uint32_t)(now.tv_sec % 86400));
            const br_x509_class **v = &xc.vtable;
            (*v)->start_chain(v, NULL);
            (*v)->start_cert(v, (uint32_t)der.len);
            (*v)->append(v, der.p, der.len);
            (*v)->end_cert(v);
            unsigned err = (*v)->end_chain(v);
            total++;
            if (err == 0 && (*v)->get_pkey(v, NULL)) good++;
            else printf("anchors_test: certificate %d: BearSSL error %u\n", total, err);
        } else if (ev == BR_PEM_ERROR) {
            printf("anchors_test: PEM error\n");
            return 1;
        }
    }
    printf("anchors_test: %d/%d ok (built-in anchors: %zu)\n", good, total, hc_builtin_anchors_num);
    return good == total && total == (int)hc_builtin_anchors_num ? 0 : 1;
}
