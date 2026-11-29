/* fnmatch.c - shell wildcard matching: * ? [abc] [a-z] [!x] [^x] [[:class:]] and \ escapes.
 * Used by find -name, the shell's case statement and its globbing.
 * The algorithm is the classic one for '*': remember the last star and where it began
 * matching; on a mismatch let that star swallow one more character and retry. */
#include <fnmatch.h>
#include <string.h>
#include <ctype.h>

static int fold(int c, int flags) { return flags & FNM_CASEFOLD ? tolower(c) : c; }

static int class_match(const char *name, size_t len, int c) {
#define CL(n, f) if (len == sizeof n - 1 && !strncmp(name, n, len)) return f(c) != 0;
    CL("alpha", isalpha) CL("digit", isdigit) CL("alnum", isalnum) CL("upper", isupper)
    CL("lower", islower) CL("space", isspace) CL("blank", isblank) CL("punct", ispunct)
    CL("print", isprint) CL("graph", isgraph) CL("cntrl", iscntrl) CL("xdigit", isxdigit)
#undef CL
    return 0;
}

/* Match a bracket expression starting after '['. Returns the length consumed (up to and
 * including ']') or 0 if the bracket is not well formed (then '[' is a literal). */
static int bracket(const char *p, int c, int flags, int *matched) {
    const char *start = p;
    int neg = 0, ok = 0;
    if (*p == '!' || *p == '^') { neg = 1; p++; }
    int first = 1;
    while (*p && (first || *p != ']')) {
        first = 0;
        if (p[0] == '[' && p[1] == ':') {
            const char *e = strstr(p + 2, ":]");
            if (e) {
                if (class_match(p + 2, (size_t)(e - p - 2), c)) ok = 1;
                p = e + 2;
                continue;
            }
        }
        int lo = (unsigned char)*p;
        if (lo == '\\' && !(flags & FNM_NOESCAPE) && p[1]) lo = (unsigned char)*++p;
        p++;
        int hi = lo;
        if (p[0] == '-' && p[1] && p[1] != ']') {
            hi = (unsigned char)p[1];
            if (hi == '\\' && !(flags & FNM_NOESCAPE) && p[2]) { hi = (unsigned char)p[2]; p++; }
            p += 2;
        }
        if (fold(c, flags) >= fold(lo, flags) && fold(c, flags) <= fold(hi, flags)) ok = 1;
        else if ((flags & FNM_CASEFOLD) && c >= lo && c <= hi) ok = 1;
    }
    if (*p != ']') return 0;
    *matched = ok ^ neg;
    return (int)(p - start) + 1;
}

int fnmatch(const char *pat, const char *s, int flags) {
    const char *star_p = 0, *star_s = 0, *s0 = s;
    for (;;) {
        int c = (unsigned char)*s;
        if (*pat == '*') {
            /* a leading '.' must be matched explicitly with FNM_PERIOD */
            if ((flags & FNM_PERIOD) && c == '.' && (s == s0 || ((flags & FNM_PATHNAME) && s[-1] == '/')))
                goto mismatch;
            while (*pat == '*') pat++;
            star_p = pat;
            star_s = s;
            continue;
        }
        if (!c) {
            if (!*pat) return 0;
            goto mismatch;
        }
        if ((flags & FNM_PATHNAME) && c == '/') {
            if (*pat != '/') goto mismatch_hard;
            pat++; s++;
            continue;
        }
        if (*pat == '?') {
            if ((flags & FNM_PERIOD) && c == '.' && (s == s0 || ((flags & FNM_PATHNAME) && s[-1] == '/')))
                goto mismatch;
            pat++; s++;
            continue;
        }
        if (*pat == '[') {
            int m = 0;
            int n = bracket(pat + 1, c, flags, &m);
            if (n) {
                if (!m) goto mismatch;
                pat += n + 1; s++;
                continue;
            }
            /* malformed bracket: treat '[' literally */
        }
        if (*pat == '\\' && !(flags & FNM_NOESCAPE) && pat[1]) pat++;
        if (*pat && fold((unsigned char)*pat, flags) == fold(c, flags)) { pat++; s++; continue; }
    mismatch:
        if (!star_p || !*star_s) return FNM_NOMATCH;
        if ((flags & FNM_PATHNAME) && *star_s == '/') return FNM_NOMATCH;
        pat = star_p;
        s = ++star_s;
        continue;
    mismatch_hard:
        return FNM_NOMATCH;
    }
}
