/* list.c - a singly linked list: insertion in order, search, deletion, reversal.
 *     cc list.c -o list && ./list 5 3 9 1 7 */
#include <stdio.h>
#include <stdlib.h>

struct node {
    int value;
    struct node *next;
};

/* insert keeping the list sorted; returns the (possibly new) head */
static struct node *insert_sorted(struct node *head, int v) {
    struct node **pp = &head;
    while (*pp && (*pp)->value < v) pp = &(*pp)->next;
    struct node *n = malloc(sizeof *n);
    if (!n) {
        perror("malloc");
        exit(1);
    }
    n->value = v;
    n->next = *pp;
    *pp = n;
    return head;
}

static struct node *remove_value(struct node *head, int v) {
    for (struct node **pp = &head; *pp; pp = &(*pp)->next) {
        if ((*pp)->value == v) {
            struct node *dead = *pp;
            *pp = dead->next;
            free(dead);
            break;
        }
    }
    return head;
}

static struct node *reverse(struct node *head) {
    struct node *prev = NULL;
    while (head) {
        struct node *next = head->next;
        head->next = prev;
        prev = head;
        head = next;
    }
    return prev;
}

static void print(const char *label, struct node *head) {
    printf("%-10s", label);
    for (; head; head = head->next) printf(" %d", head->value);
    printf("\n");
}

int main(int argc, char **argv) {
    struct node *list = NULL;
    if (argc > 1) {
        for (int i = 1; i < argc; i++) list = insert_sorted(list, atoi(argv[i]));
    } else {
        int demo[] = {42, 7, 19, 3, 25, 11};
        for (size_t i = 0; i < sizeof demo / sizeof demo[0]; i++) list = insert_sorted(list, demo[i]);
    }
    print("sorted:", list);
    list = remove_value(list, list ? list->value : 0);
    print("removed:", list);
    list = reverse(list);
    print("reversed:", list);
    while (list) {
        struct node *n = list->next;
        free(list);
        list = n;
    }
    return 0;
}
