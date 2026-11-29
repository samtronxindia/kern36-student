/* echo - print arguments.   echo [-n] [-e] [-E] [STRING...]
 * -n: no final newline; -e: interpret \n \t \\ \a \b \c \e \f \r \v \0NNN \xHH. */
#include <stdio.h>
#include <string.h>
#include <ctype.h>

static int hexval(int c) { return isdigit(c) ? c - '0' : tolower(c) - 'a' + 10; }

int main(int argc, char **argv) {
    int nl = 1, esc = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] && strspn(argv[i] + 1, "neE") == strlen(argv[i] + 1); i++)
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 'n') nl = 0;
            else if (*o == 'e') esc = 1;
            else esc = 0;
        }
    for (int first = i; i < argc; i++) {
        if (i > first) putchar(' ');
        for (const char *s = argv[i]; *s; s++) {
            if (!esc || *s != '\\' || !s[1]) { putchar(*s); continue; }
            s++;
            switch (*s) {
            case 'n': putchar('\n'); break;
            case 't': putchar('\t'); break;
            case 'r': putchar('\r'); break;
            case 'a': putchar('\a'); break;
            case 'b': putchar('\b'); break;
            case 'f': putchar('\f'); break;
            case 'v': putchar('\v'); break;
            case 'e': putchar(27); break;
            case '\\': putchar('\\'); break;
            case 'c': fflush(stdout); return 0;
            case '0': {
                int v = 0, k = 0;
                while (k < 3 && s[1] >= '0' && s[1] <= '7') { v = v * 8 + (*++s - '0'); k++; }
                putchar(v);
                break;
            }
            case 'x':
                if (isxdigit((unsigned char)s[1])) {
                    int v = hexval((unsigned char)*++s);
                    if (isxdigit((unsigned char)s[1])) v = v * 16 + hexval((unsigned char)*++s);
                    putchar(v);
                } else { putchar('\\'); putchar('x'); }
                break;
            default: putchar('\\'); putchar(*s); break;
            }
        }
    }
    if (nl) putchar('\n');
    return fflush(stdout) == 0 ? 0 : 1;
}
