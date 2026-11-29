/* sieve.c - the sieve of Eratosthenes: count the primes below N.
 *     cc sieve.c -o sieve && ./sieve 1000000 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    long n = argc > 1 ? atol(argv[1]) : 100000;
    if (n < 2) {
        printf("0 primes below %ld\n", n);
        return 0;
    }
    char *composite = malloc(n);
    if (!composite) {
        fprintf(stderr, "sieve: not enough memory for %ld numbers\n", n);
        return 1;
    }
    memset(composite, 0, n);
    long count = 0, last = 0;
    for (long i = 2; i < n; i++) {
        if (composite[i]) continue;
        count++;
        last = i;
        for (long j = i * i; j < n; j += i) composite[j] = 1;
    }
    printf("%ld primes below %ld (the largest is %ld)\n", count, n, last);
    free(composite);
    return 0;
}
