#include <stdio.h>
#include <string.h>
struct in { int a, b; };
struct out { struct in i; int arr[3]; char s[5]; union { int u; char c; } un; };
struct out g1 = {{1, 2}, {3, 4, 5}, "abcd", {6}};
struct out g2 = {1, 2, 3, 4, 5, "xy", .un.c = 'q'};
struct out g3 = {.arr[1] = 9, .i.b = 8, .s = "z"};
int g4[] = {[5] = 1, [2] = 2, 3};
int g5[2][3] = {[1] = {4, 5}, [0][2] = 6};
char g6[][4] = {"ab", "cde", {'f'}};
union un { char c[8]; long l; } g7 = {.l = 0x0102030405060708L};
struct { int n; const char *s; } g8[] = {{1, "one"}, [3] = {3, "three"}};
int g9[4] = {1, [0 ... 2] = 7};
static int ring[3];
int *ptr_to_ring = ring + 1;
void dump(const char *t, struct out *o) {
    printf("%s %d %d %d %d %d %s %d\n", t, o->i.a, o->i.b, o->arr[0], o->arr[1], o->arr[2], o->s, o->un.u);
}
int main(void) {
    dump("g1", &g1);
    printf("g2 %d %d %d %d %d %s %c\n", g2.i.a, g2.i.b, g2.arr[0], g2.arr[1], g2.arr[2], g2.s, g2.un.c);
    dump("g3", &g3);
    printf("%zu:", sizeof g4 / sizeof *g4);
    for (int i = 0; i < 7; i++) printf(" %d", g4[i]);
    printf("\n%d %d %d %d %d %d\n", g5[0][0], g5[0][1], g5[0][2], g5[1][0], g5[1][1], g5[1][2]);
    printf("%zu %s %s %s\n", sizeof g6, g6[0], g6[1], g6[2]);
    printf("%d %d\n", g7.c[0], g7.c[7]);
    printf("%zu %s %p %s\n", sizeof g8 / sizeof g8[0], g8[0].s, (void *)g8[1].s, g8[3].s);
    printf("%d %d %d %d\n", g9[0], g9[1], g9[2], g9[3]);
    printf("%d\n", (int)(ptr_to_ring - ring));
    struct out l1 = {{10, 20}, {30}, "wxyz", {40}};
    dump("l1", &l1);
    struct out l2 = {.s = "q", .i = {.b = 5}};
    dump("l2", &l2);
    int l3[5] = {[4] = 4, [1] = 1};
    printf("%d %d %d %d %d\n", l3[0], l3[1], l3[2], l3[3], l3[4]);
    char l4[10] = "hi";
    printf("%d %d %s\n", l4[2], l4[9], l4);
    struct in l5 = (struct in){.b = 3};
    printf("%d %d\n", l5.a, l5.b);
    int n = 3;
    struct in l6 = {n, n * 2};
    struct in l7 = l6;
    printf("%d %d\n", l7.a, l7.b);
    int l8[3][2] = {1, 2, 3, 4, 5};
    printf("%d %d %d\n", l8[1][1], l8[2][0], l8[2][1]);
    char *l9[] = {"p", "q", 0};
    int k = 0;
    while (l9[k]) k++;
    printf("%d\n", k);
    for (int i = 0; i < 3; i++) {
        int *cl = (int[]){i, i * 10};
        struct in *sp = &(struct in){i, -i};
        printf("%d %d %d\n", cl[1], sp->a, sp->b);
    }
    char buf[8] = {0};
    printf("%d\n", (int)strlen(buf));
    return 0;
}
