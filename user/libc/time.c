/* time.c - calendar conversions. kern36 keeps UTC and has no time zones, so localtime is
 * gmtime and mktime interprets its argument as UTC. */
#include <time.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

char *tzname[2] = { "UTC", "UTC" };
void tzset(void) {}

/* Days since 1970-01-01 <-> civil date (Howard Hinnant's algorithms, proleptic Gregorian). */
static long days_from_civil(long y, unsigned m, unsigned d) {
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

static void civil_from_days(long z, long *y, unsigned *m, unsigned *d) {
    z += 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (long)yoe + era * 400 + (*m <= 2);
}

static int is_leap(long y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

struct tm *gmtime_r(const time_t *restrict t, struct tm *restrict tm) {
    long days = *t / 86400, secs = *t % 86400;
    if (secs < 0) { secs += 86400; days--; }
    long y;
    unsigned m, d;
    civil_from_days(days, &y, &m, &d);
    if (y - 1900 > 2147483647L || y - 1900 < -2147483647L) { errno = EOVERFLOW; return 0; }
    tm->tm_year = (int)(y - 1900);
    tm->tm_mon = (int)m - 1;
    tm->tm_mday = (int)d;
    tm->tm_hour = (int)(secs / 3600);
    tm->tm_min = (int)(secs / 60 % 60);
    tm->tm_sec = (int)(secs % 60);
    tm->tm_wday = (int)((days % 7 + 11) % 7); /* 1970-01-01 was a Thursday (4) */
    tm->tm_yday = (int)(days - days_from_civil(y, 1, 1));
    tm->tm_isdst = 0;
    tm->tm_gmtoff = 0;
    tm->tm_zone = "UTC";
    return tm;
}

struct tm *gmtime(const time_t *t) { static struct tm tm; return gmtime_r(t, &tm); }
struct tm *localtime_r(const time_t *restrict t, struct tm *restrict tm) { return gmtime_r(t, tm); }
struct tm *localtime(const time_t *t) { return gmtime(t); }

/* Normalises out-of-range fields (e.g. tm_mday = 32) like the C standard requires. */
time_t timegm(struct tm *tm) {
    long y = tm->tm_year + 1900L, mon = tm->tm_mon;
    y += mon / 12;
    mon %= 12;
    if (mon < 0) { mon += 12; y--; }
    long days = days_from_civil(y, (unsigned)mon + 1, 1) + tm->tm_mday - 1;
    time_t t = days * 86400L + tm->tm_hour * 3600L + tm->tm_min * 60L + tm->tm_sec;
    gmtime_r(&t, tm);
    return t;
}
time_t mktime(struct tm *tm) { return timegm(tm); }

#ifndef __K36_NO_FLOAT
double difftime(time_t a, time_t b) { return (double)(a - b); }
#endif

static const char *const wday_name[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const mon_name[] = { "January", "February", "March", "April", "May", "June", "July",
                                        "August", "September", "October", "November", "December" };

char *asctime(const struct tm *tm) {
    static char buf[64];
    snprintf(buf, sizeof buf, "%.3s %.3s%3d %.2d:%.2d:%.2d %d\n",
             tm->tm_wday >= 0 && tm->tm_wday < 7 ? wday_name[tm->tm_wday] : "???",
             tm->tm_mon >= 0 && tm->tm_mon < 12 ? mon_name[tm->tm_mon] : "???", tm->tm_mday,
             tm->tm_hour, tm->tm_min, tm->tm_sec, 1900 + tm->tm_year);
    return buf;
}
char *ctime(const time_t *t) { return asctime(localtime(t)); }

/* ISO 8601 week number and week-based year (for %V, %G, %g). */
static int iso_week(const struct tm *tm, long *year) {
    long y = tm->tm_year + 1900L;
    int wday = (tm->tm_wday + 6) % 7;                 /* Monday = 0 */
    int week = (tm->tm_yday - wday + 10) / 7;
    if (week < 1) {
        y--;
        int dec31_yday = 364 + is_leap(y);
        int dec31_wday = (wday - tm->tm_yday - 1 + 7 * 60) % 7;
        week = (dec31_yday - dec31_wday + 10) / 7;
    } else if (week == 53) {
        int days_in_year = 365 + is_leap(y);
        if (tm->tm_yday - wday + 3 >= days_in_year) { week = 1; y++; }
    }
    *year = y;
    return week;
}

size_t strftime(char *restrict s, size_t max, const char *restrict fmt, const struct tm *restrict tm) {
    size_t n = 0;
    char tmp[64];
#define ADD(str) do { const char *a_ = (str); size_t l_ = strlen(a_); if (n + l_ >= max) return 0; memcpy(s + n, a_, l_); n += l_; } while (0)
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            if (n + 1 >= max) return 0;
            s[n++] = *fmt;
            continue;
        }
        fmt++;
        if (*fmt == 'E' || *fmt == 'O') fmt++; /* alternative representations: ignored */
        long iy;
        int h12 = tm->tm_hour % 12 ? tm->tm_hour % 12 : 12;
        switch (*fmt) {
        case 'a': snprintf(tmp, sizeof tmp, "%.3s", wday_name[(tm->tm_wday % 7 + 7) % 7]); ADD(tmp); break;
        case 'A': ADD(wday_name[(tm->tm_wday % 7 + 7) % 7]); break;
        case 'b': case 'h': snprintf(tmp, sizeof tmp, "%.3s", mon_name[(tm->tm_mon % 12 + 12) % 12]); ADD(tmp); break;
        case 'B': ADD(mon_name[(tm->tm_mon % 12 + 12) % 12]); break;
        case 'c': snprintf(tmp, sizeof tmp, "%.3s %.3s %2d %.2d:%.2d:%.2d %d", wday_name[(tm->tm_wday % 7 + 7) % 7],
                           mon_name[(tm->tm_mon % 12 + 12) % 12], tm->tm_mday, tm->tm_hour, tm->tm_min,
                           tm->tm_sec, 1900 + tm->tm_year); ADD(tmp); break;
        case 'C': snprintf(tmp, sizeof tmp, "%02d", (1900 + tm->tm_year) / 100); ADD(tmp); break;
        case 'd': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mday); ADD(tmp); break;
        case 'D': snprintf(tmp, sizeof tmp, "%02d/%02d/%02d", tm->tm_mon + 1, tm->tm_mday, (tm->tm_year + 1900) % 100); ADD(tmp); break;
        case 'e': snprintf(tmp, sizeof tmp, "%2d", tm->tm_mday); ADD(tmp); break;
        case 'F': snprintf(tmp, sizeof tmp, "%04d-%02d-%02d", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday); ADD(tmp); break;
        case 'G': iso_week(tm, &iy); snprintf(tmp, sizeof tmp, "%ld", iy); ADD(tmp); break;
        case 'g': iso_week(tm, &iy); snprintf(tmp, sizeof tmp, "%02ld", iy % 100); ADD(tmp); break;
        case 'H': snprintf(tmp, sizeof tmp, "%02d", tm->tm_hour); ADD(tmp); break;
        case 'I': snprintf(tmp, sizeof tmp, "%02d", h12); ADD(tmp); break;
        case 'j': snprintf(tmp, sizeof tmp, "%03d", tm->tm_yday + 1); ADD(tmp); break;
        case 'k': snprintf(tmp, sizeof tmp, "%2d", tm->tm_hour); ADD(tmp); break;
        case 'l': snprintf(tmp, sizeof tmp, "%2d", h12); ADD(tmp); break;
        case 'm': snprintf(tmp, sizeof tmp, "%02d", tm->tm_mon + 1); ADD(tmp); break;
        case 'M': snprintf(tmp, sizeof tmp, "%02d", tm->tm_min); ADD(tmp); break;
        case 'n': ADD("\n"); break;
        case 'p': ADD(tm->tm_hour < 12 ? "AM" : "PM"); break;
        case 'P': ADD(tm->tm_hour < 12 ? "am" : "pm"); break;
        case 'r': snprintf(tmp, sizeof tmp, "%02d:%02d:%02d %s", h12, tm->tm_min, tm->tm_sec, tm->tm_hour < 12 ? "AM" : "PM"); ADD(tmp); break;
        case 'R': snprintf(tmp, sizeof tmp, "%02d:%02d", tm->tm_hour, tm->tm_min); ADD(tmp); break;
        case 's': { struct tm c = *tm; snprintf(tmp, sizeof tmp, "%ld", (long)timegm(&c)); ADD(tmp); break; }
        case 'S': snprintf(tmp, sizeof tmp, "%02d", tm->tm_sec); ADD(tmp); break;
        case 't': ADD("\t"); break;
        case 'T': snprintf(tmp, sizeof tmp, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec); ADD(tmp); break;
        case 'u': snprintf(tmp, sizeof tmp, "%d", tm->tm_wday ? tm->tm_wday : 7); ADD(tmp); break;
        case 'U': snprintf(tmp, sizeof tmp, "%02d", (tm->tm_yday + 7 - tm->tm_wday) / 7); ADD(tmp); break;
        case 'V': snprintf(tmp, sizeof tmp, "%02d", iso_week(tm, &iy)); ADD(tmp); break;
        case 'w': snprintf(tmp, sizeof tmp, "%d", tm->tm_wday); ADD(tmp); break;
        case 'W': snprintf(tmp, sizeof tmp, "%02d", (tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7); ADD(tmp); break;
        case 'x': snprintf(tmp, sizeof tmp, "%02d/%02d/%02d", tm->tm_mon + 1, tm->tm_mday, (tm->tm_year + 1900) % 100); ADD(tmp); break;
        case 'X': snprintf(tmp, sizeof tmp, "%02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec); ADD(tmp); break;
        case 'y': snprintf(tmp, sizeof tmp, "%02d", (tm->tm_year + 1900) % 100); ADD(tmp); break;
        case 'Y': snprintf(tmp, sizeof tmp, "%d", tm->tm_year + 1900); ADD(tmp); break;
        case 'z': ADD("+0000"); break;
        case 'Z': ADD("UTC"); break;
        case '%': ADD("%"); break;
        case 0: fmt--; break;
        default: tmp[0] = '%'; tmp[1] = *fmt; tmp[2] = 0; ADD(tmp); break;
        }
    }
    s[n] = 0;
    return n;
#undef ADD
}
