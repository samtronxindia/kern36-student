#include <stdio.h>
int main(void) {
    int total = 0;
    for (int i = 0, j = 10; i < j; i++, j--) total += i * j;
    printf("%d\n", total);
    int n = 0;
    for (int i = 0; i < 10; i++) {
        for (int j = 0; j < 10; j++) {
            if (j > i) break;
            if ((i + j) % 3 == 0) continue;
            n++;
        }
    }
    printf("%d\n", n);
    int k = 0;
    while (1) {
        switch (k % 4) {
        case 0: k += 3; continue;
        case 3: k += 2; break;
        default: k++;
        }
        if (k > 40) break;
    }
    printf("%d\n", k);
    int count = 0;
    do {
        count++;
        if (count == 5) continue;
    } while (count < 10);
    printf("%d\n", count);
    unsigned u = 10;
    while (u--) ;
    printf("%u\n", u);
    int found = -1;
    for (int a = 0; a < 20 && found < 0; a++)
        for (int b = 0; b < 20; b++)
            if (a * b == 91) { found = a * 100 + b; goto done; }
done:
    printf("%d\n", found);
    int depth = 0;
    for (int a = 0; a < 3; a++) for (int b = 0; b < 3; b++) for (int c = 0; c < 3; c++) for (int d = 0; d < 3; d++) depth += a ^ b ^ c ^ d;
    printf("%d\n", depth);
    long fib[60] = {0, 1};
    for (int i = 2; i < 60; i++) fib[i] = fib[i - 1] + fib[i - 2];
    printf("%ld\n", fib[59]);
    return 0;
}
