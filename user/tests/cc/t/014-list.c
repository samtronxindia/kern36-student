#include <stdio.h>
#include <stdlib.h>
struct node { int val; struct node *next; };
struct node *push(struct node *h, int v) {
    struct node *n = malloc(sizeof *n);
    n->val = v;
    n->next = h;
    return n;
}
struct node *reverse(struct node *h) {
    struct node *p = NULL;
    while (h) { struct node *n = h->next; h->next = p; p = h; h = n; }
    return p;
}
int length(struct node *h) { return h ? 1 + length(h->next) : 0; }
int main(void) {
    struct node *h = NULL;
    for (int i = 0; i < 10; i++) h = push(h, i * i);
    h = reverse(h);
    for (struct node *p = h; p; p = p->next) printf("%d ", p->val);
    printf("\nlen %d\n", length(h));
    while (h) { struct node *n = h->next; free(h); h = n; }
    return 0;
}
