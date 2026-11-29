/* The handful of C library functions ACPICA needs that kernel/lib/string.c does not have.
 * ackern36.h renames ACPICA's calls to these kern36_acpi_* names, so they never clash with
 * a later addition to the kernel's string library. */
#include <stddef.h>
#include <kernel/string.h>

char *kern36_acpi_strcpy(char *d, const char *s);
char *kern36_acpi_strcat(char *d, const char *s);
char *kern36_acpi_strncat(char *d, const char *s, size_t n);
char *kern36_acpi_strstr(const char *h, const char *n);
unsigned long kern36_acpi_strtoul(const char *s, char **end, int base);

char *kern36_acpi_strcpy(char *d, const char *s) {
    char *r = d;
    while ((*d++ = *s++)) {}
    return r;
}

char *kern36_acpi_strcat(char *d, const char *s) {
    kern36_acpi_strcpy(d + strlen(d), s);
    return d;
}

char *kern36_acpi_strncat(char *d, const char *s, size_t n) {
    char *p = d + strlen(d);
    while (n-- && *s) *p++ = *s++;
    *p = 0;
    return d;
}

char *kern36_acpi_strstr(const char *h, const char *n) {
    size_t ln = strlen(n);
    if (!ln) return (char *)h;
    for (; *h; h++)
        if (*h == *n && !strncmp(h, n, ln)) return (char *)h;
    return NULL;
}

unsigned long kern36_acpi_strtoul(const char *s, char **end, int base) {
    unsigned long v = 0;
    while (*s == ' ' || *s == '\t') s++;
    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
    else if (base == 0 && s[0] == '0') base = 8;
    else if (base == 0) base = 10;
    for (;; s++) {
        int d;
        if (*s >= '0' && *s <= '9') d = *s - '0';
        else if (*s >= 'a' && *s <= 'z') d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') d = *s - 'A' + 10;
        else break;
        if (d >= base) break;
        v = v * (unsigned long)base + (unsigned long)d;
    }
    if (end) *end = (char *)s;
    return v;
}
