/* k36sha256 - print the SHA-256 of a file (or standard input) in hex; a test helper for
 * the wget/curl tests (kern36 has no sha256sum). Built with kern36's C library
 * (<sha256.h>), so it runs inside kern36 and on the Linux host. Not packaged. */
#include <errno.h>
#include <fcntl.h>
#include <sha256.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int fd = argc > 1 ? open(argv[1], O_RDONLY) : 0;
    if (fd < 0) { fprintf(stderr, "k36sha256: %s: %s\n", argv[1], strerror(errno)); return 1; }
    static unsigned char buf[65536];
    struct sha256 c;
    sha256_init(&c);
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { perror("k36sha256: read"); return 1; }
        if (n == 0) break;
        sha256_update(&c, buf, (size_t)n);
    }
    unsigned char d[SHA256_DIGEST];
    sha256_final(&c, d);
    for (int i = 0; i < SHA256_DIGEST; i++) printf("%02x", d[i]);
    printf("\n");
    return 0;
}
