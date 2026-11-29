/* env.c - the environment: getenv, setenv, unsetenv, putenv, clearenv.
 * `environ` starts out pointing at the strings on the start-up stack. The first change
 * copies the pointer array to the heap; strings we create are malloc'ed and remembered so
 * they can be freed when replaced. */
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "internal.h"

static char **own_array;       /* environ, once we have copied it */
static size_t own_cap;
static char **owned;           /* strings we allocated (to free on replacement) */
static size_t nowned, owned_cap;

static size_t env_count(void) {
    size_t n = 0;
    if (environ) while (environ[n]) n++;
    return n;
}

static int find(const char *name, size_t len) {
    if (!environ) return -1;
    for (int i = 0; environ[i]; i++)
        if (!strncmp(environ[i], name, len) && environ[i][len] == '=') return i;
    return -1;
}

char *getenv(const char *name) {
    size_t len = strlen(name);
    int i = find(name, len);
    return i < 0 ? 0 : environ[i] + len + 1;
}

static int make_own(size_t extra) {
    size_t n = env_count();
    if (environ == own_array && n + extra + 1 <= own_cap) return 0;
    size_t cap = (n + extra + 1) * 2;
    char **a = malloc(cap * sizeof *a);
    if (!a) return -1;
    for (size_t i = 0; i < n; i++) a[i] = environ[i];
    a[n] = 0;
    if (environ == own_array) free(own_array);
    environ = own_array = a;
    own_cap = cap;
    return 0;
}

static void forget(char *s) {
    for (size_t i = 0; i < nowned; i++)
        if (owned[i] == s) { free(s); owned[i] = owned[--nowned]; return; }
}

static int remember(char *s) {
    if (nowned == owned_cap) {
        size_t nc = owned_cap ? owned_cap * 2 : 16;
        char **q = realloc(owned, nc * sizeof *q);
        if (!q) return -1;
        owned = q;
        owned_cap = nc;
    }
    owned[nowned++] = s;
    return 0;
}

static int put(char *s, size_t namelen) {
    if (make_own(1) < 0) return -1;
    int i = find(s, namelen);
    if (i >= 0) {
        forget(environ[i]);
        environ[i] = s;
    } else {
        size_t n = env_count();
        environ[n] = s;
        environ[n + 1] = 0;
    }
    return 0;
}

int setenv(const char *name, const char *value, int overwrite) {
    size_t nl = strlen(name);
    if (!nl || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!overwrite && find(name, nl) >= 0) return 0;
    size_t vl = strlen(value);
    char *s = malloc(nl + vl + 2);
    if (!s) return -1;
    memcpy(s, name, nl);
    s[nl] = '=';
    memcpy(s + nl + 1, value, vl + 1);
    if (remember(s) < 0) { free(s); return -1; }
    if (put(s, nl) < 0) { forget(s); return -1; }
    return 0;
}

int putenv(char *s) {
    char *eq = strchr(s, '=');
    if (!eq) return unsetenv(s);
    return put(s, (size_t)(eq - s));
}

int unsetenv(const char *name) {
    size_t nl = strlen(name);
    if (!nl || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (make_own(0) < 0) return -1;
    int i;
    while ((i = find(name, nl)) >= 0) {
        forget(environ[i]);
        for (; environ[i]; i++) environ[i] = environ[i + 1];
    }
    return 0;
}

int clearenv(void) {
    while (nowned) free(owned[--nowned]);
    if (environ == own_array) free(own_array);
    own_array = 0;
    own_cap = 0;
    static char *empty[1];
    environ = empty;
    return 0;
}
