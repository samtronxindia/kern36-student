#ifndef _TIME_H
#define _TIME_H
#include <stddef.h>
#include <sys/types.h>
struct timespec { time_t tv_sec; long tv_nsec; };
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
    long tm_gmtoff;
    const char *tm_zone;
};
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID 3
#define CLOCK_MONOTONIC_RAW 4
#define CLOCK_BOOTTIME 7
#define TIMER_ABSTIME 1
#define CLOCKS_PER_SEC 1000000L
time_t time(time_t *t);
int clock_gettime(clockid_t id, struct timespec *ts);
int clock_settime(clockid_t id, const struct timespec *ts);   /* root only */
int nanosleep(const struct timespec *req, struct timespec *rem);
int clock_nanosleep(clockid_t id, int flags, const struct timespec *req, struct timespec *rem);
clock_t clock(void);
struct tm *gmtime(const time_t *t);
struct tm *gmtime_r(const time_t *restrict t, struct tm *restrict out);
struct tm *localtime(const time_t *t);     /* kern36 has no time zones: same as gmtime */
struct tm *localtime_r(const time_t *restrict t, struct tm *restrict out);
time_t mktime(struct tm *tm);              /* interprets tm as UTC */
time_t timegm(struct tm *tm);
size_t strftime(char *restrict s, size_t max, const char *restrict fmt, const struct tm *restrict tm);
char *asctime(const struct tm *tm);
char *ctime(const time_t *t);
#ifndef __K36_NO_FLOAT
double difftime(time_t a, time_t b);
#endif
void tzset(void);
extern char *tzname[2];
#endif
