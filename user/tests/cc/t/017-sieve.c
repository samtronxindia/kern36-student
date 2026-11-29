#include <stdio.h>
#include <string.h>
#define N 100000
static char composite[N + 1];
int main(void) {
    memset(composite, 0, sizeof composite);
    int count = 0;
    long sum = 0;
    for (int i = 2; i <= N; i++) {
        if (composite[i]) continue;
        count++;
        sum += i;
        for (long j = (long)i * i; j <= N; j += i) composite[j] = 1;
    }
    printf("%d primes below %d, sum %ld\n", count, N, sum);
    return 0;
}
