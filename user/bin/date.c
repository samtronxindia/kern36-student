/* date - print the date and time (UTC: kern36 has no time zones).
 *   date [-u] [-R] [-I] [-d @SECONDS | -d "YYYY-MM-DD[ HH:MM[:SS]]"] [+FORMAT]
 * FORMAT uses strftime conversions (%Y-%m-%d %H:%M:%S, %s for seconds since 1970 ...). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <err.h>

int main(int argc, char **argv) {
    const char *fmt = "%a %b %e %H:%M:%S %Z %Y";
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) < 0) err(1, "clock_gettime");
    time_t t = ts.tv_sec;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '+') fmt = a + 1;
        else if (!strcmp(a, "-u") || !strcmp(a, "--utc")) continue;
        else if (!strcmp(a, "-R")) fmt = "%a, %d %b %Y %H:%M:%S +0000";
        else if (!strcmp(a, "-I")) fmt = "%Y-%m-%d";
        else if (!strncmp(a, "-d", 2)) {
            const char *v = a[2] ? a + 2 : (i + 1 < argc ? argv[++i] : 0);
            if (!v) errx(1, "option requires an argument -- 'd'");
            if (v[0] == '@') {
                char *end;
                t = strtol(v + 1, &end, 10);
                if (*end) errx(1, "invalid date '%s'", v);
            } else {
                struct tm tm;
                memset(&tm, 0, sizeof tm);
                int n = sscanf(v, "%d-%d-%d %d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec);
                if (n < 3) errx(1, "invalid date '%s'", v);
                tm.tm_year -= 1900;
                tm.tm_mon -= 1;
                t = timegm(&tm);
            }
        } else {
            fprintf(stderr, "usage: date [-u] [-R] [-I] [-d DATE] [+FORMAT]\n");
            return 1;
        }
    }
    struct tm tm;
    gmtime_r(&t, &tm);
    char buf[1024];
    if (!*fmt) { putchar('\n'); return 0; }
    size_t n = strftime(buf, sizeof buf, fmt, &tm);
    if (!n) errx(1, "format too long");
    puts(buf);
    return 0;
}
