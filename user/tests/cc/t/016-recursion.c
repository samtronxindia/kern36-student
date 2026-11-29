#include <stdio.h>
int ack(int m, int n) {
    if (m == 0) return n + 1;
    if (n == 0) return ack(m - 1, 1);
    return ack(m - 1, ack(m, n - 1));
}
void hanoi(int n, int from, int to, int via, int *moves) {
    if (n == 0) return;
    hanoi(n - 1, from, via, to, moves);
    (*moves)++;
    hanoi(n - 1, via, to, from, moves);
}
int is_even(int n);
int is_odd(int n) { return n == 0 ? 0 : is_even(n - 1); }
int is_even(int n) { return n == 0 ? 1 : is_odd(n - 1); }
long fact(int n) { return n <= 1 ? 1 : n * fact(n - 1); }
int main(void) {
    printf("%d\n", ack(2, 3));
    int m = 0;
    hanoi(12, 1, 3, 2, &m);
    printf("%d\n", m);
    printf("%d %d\n", is_even(100), is_odd(77));
    printf("%ld\n", fact(20));
    return 0;
}
