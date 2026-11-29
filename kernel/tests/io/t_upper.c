/* t_upper: copy standard input to standard output in upper case (pipeline test). */
#include "sys.h"

int main(void) {
    char b[4096];
    for (;;) {
        long n = sys_read(0, b, sizeof b);
        if (n < 0) return 2;
        if (n == 0) return 0;
        for (long i = 0; i < n; i++) if (b[i] >= 'a' && b[i] <= 'z') b[i] = (char)(b[i] - 32);
        for (long done = 0; done < n;) {
            long w = sys_write(1, b + done, (size_t)(n - done));
            if (w <= 0) return 3;
            done += w;
        }
    }
}
