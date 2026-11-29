#include <stdio.h>
#include <string.h>
#include <stdlib.h>
int main(void) {
    char buf[64];
    strcpy(buf, "hello");
    strcat(buf, ", world");
    printf("%s %zu\n", buf, strlen(buf));
    printf("%d %d\n", strcmp("abc", "abd") < 0, strncmp("abc", "abd", 2));
    char *d = strdup(buf);
    d[0] = 'H';
    printf("%s\n", d);
    free(d);
    printf("%s\n", strchr(buf, 'w'));
    char s[] = "a,b,,c";
    for (char *t = strtok(s, ","); t; t = strtok(NULL, ",")) printf("[%s]", t);
    printf("\n");
    printf("%d %ld %lu\n", atoi("-42"), strtol("ff", NULL, 16), strtoul("777", NULL, 8));
    char x[10];
    snprintf(x, sizeof x, "%d-%d", 123, 456789);
    printf("%s\n", x);
    printf("\"quoted\" \\ \t tab \x41\101\n");
    printf("%s\n", "con" "cat" "enation");
    printf("%c%c\n", 'a' + 1, "xyz"[2]);
    printf("%zu %zu\n", sizeof("abc"), sizeof(""));
    memset(buf, 'z', 5);
    buf[5] = 0;
    printf("%s %d\n", buf, memcmp("aa", "ab", 2) < 0);
    return 0;
}
