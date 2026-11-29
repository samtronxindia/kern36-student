#include <stdio.h>
static int arr3[3] = {7, 8, 9};
int (*get_arr(void))[3] { return &arr3; }
int twice(int x) { return 2 * x; }
int thrice(int x) { return 3 * x; }
int (*choose(int k))(int) { return k ? thrice : twice; }
typedef int (*fn_t)(int);
fn_t table[2] = {twice, thrice};
int (*(*pfn)(int))(int) = choose;
int sum2d(int rows, int (*m)[4]) { int s = 0; for (int i = 0; i < rows; i++) for (int j = 0; j < 4; j++) s += m[i][j]; return s; }
int sum_arr(int a[], int n) { int s = 0; while (n--) s += *a++; return s; }
const char *const names[] = {"x", "y"};
int main(void) {
    int (*pa)[3] = get_arr();
    printf("%d %d\n", (*pa)[1], pa[0][2]);
    printf("%d %d\n", choose(0)(5), choose(1)(5));
    printf("%d %d\n", table[1](4), pfn(0)(21));
    int m[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
    printf("%d %d\n", sum2d(2, m), sum_arr(m[1], 4));
    char *(*strs)[2];
    char *two[2] = {"a", "b"};
    strs = &two;
    printf("%s%s\n", (*strs)[0], (*strs)[1]);
    int *ptrs[3], a = 1, b = 2, c = 3;
    ptrs[0] = &a; ptrs[1] = &b; ptrs[2] = &c;
    printf("%d\n", *ptrs[0] + *ptrs[1] * *ptrs[2]);
    void (*vf)(void) = 0;
    printf("%d %s\n", vf == 0, names[1]);
    unsigned long long (*big)[2][3];
    printf("%zu %zu\n", sizeof *big, sizeof **big);
    int x = 5, *const cp = &x;
    *cp = 6;
    const int *volatile vp = &x;
    printf("%d %d\n", x, *vp);
    return 0;
}
