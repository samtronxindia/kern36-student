#include <stdio.h>
struct a { char c; };
struct b { char c; int i; };
struct c { char c; double d; char e; };
struct d { short s; char c; };
struct e { char c[3]; short s; };
struct f { int i; char c; } __attribute__((aligned(16)));
union g { char c[5]; int i; };
struct h { long l; char c; };
struct i { char c; struct b inner; char d; };
struct j { int x; char tail[]; };
int main(void) {
    printf("%zu %zu %zu %zu %zu %zu %zu %zu %zu %zu\n", sizeof(struct a), sizeof(struct b), sizeof(struct c),
           sizeof(struct d), sizeof(struct e), sizeof(struct f), sizeof(union g), sizeof(struct h),
           sizeof(struct i), sizeof(struct j));
    printf("%zu %zu %zu %zu %zu\n", _Alignof(struct a), _Alignof(struct c), _Alignof(struct f), _Alignof(union g),
           _Alignof(double));
    printf("%zu %zu %zu %zu %zu %zu %zu\n", sizeof(char), sizeof(short), sizeof(int), sizeof(long), sizeof(long long),
           sizeof(void *), sizeof(float));
    int arr[7];
    printf("%zu %zu %zu\n", sizeof arr, sizeof arr[0], sizeof &arr);
    int x = 1;
    printf("%zu %d\n", sizeof(x++), x);
    printf("%zu\n", sizeof(int[3][4]));
    char *p;
    printf("%zu %zu\n", sizeof p, sizeof *p);
    printf("%zu\n", sizeof(struct { int a, b, c; }));
    return 0;
}
