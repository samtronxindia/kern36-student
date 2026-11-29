/* schedviz - draw the output of `workload` as an ASCII Gantt chart (lab 4).
 *
 *   schedviz [-s MS] JOB...       run `workload JOB...` and draw it
 *   workload JOB... | schedviz [-s MS]
 *
 * One row per job; each column is MS milliseconds (default: chosen so the chart fits in
 * 64 columns). A column shows '#' if the job ran for at least half of that time, '+' if it
 * ran for less, ' ' if it did not run. The "cpu" row shows which job used most of each
 * column ('.' idle, '-' other processes), like the charts in OSTEP chapters 7 and 8.
 * Below the chart: arrival, first run, completion, response and turnaround of every job.
 *
 * Example (sched=fifo):   schedviz A:100 B:100 C:100
 *   ms      0         100       200       300
 *   A       ##########
 *   B                 ##########
 *   C                           ##########
 *   cpu     AAAAAAAAAABBBBBBBBBBCCCCCCCCCC                                       */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAX_JOBS 16
#define MAX_SEGS 8192
#define WIDTH 64

struct seg { long start, len; int who; };   /* who: job index, -1 other, -2 idle */
static char names[MAX_JOBS][9];
static long arrive[MAX_JOBS], first[MAX_JOBS], done[MAX_JOBS], resp[MAX_JOBS], turn[MAX_JOBS];
static int njobs;
static struct seg segs[MAX_SEGS];
static int nsegs;

static int find(const char *name) {
    for (int i = 0; i < njobs; i++)
        if (!strcmp(names[i], name)) return i;
    return -1;
}

static FILE *open_input(int argc, char **argv, int a) {
    if (a >= argc) return stdin;
    int fd[2];
    if (pipe(fd) < 0) { perror("schedviz: pipe"); exit(1); }
    pid_t pid = fork();
    if (pid < 0) { perror("schedviz: fork"); exit(1); }
    if (pid == 0) {
        dup2(fd[1], 1);
        close(fd[0]);
        close(fd[1]);
        argv[a - 1] = "workload";
        execvp("workload", &argv[a - 1]);
        perror("schedviz: workload");
        _exit(127);
    }
    close(fd[1]);
    return fdopen(fd[0], "r");
}

/* A round number of ms per column so that `total` fits in WIDTH columns. */
static long pick_scale(long total) {
    static const long steps[] = { 1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 5000 };
    for (unsigned i = 0; i < sizeof steps / sizeof steps[0]; i++)
        if (total / steps[i] < WIDTH) return steps[i];
    return 10000;
}

int main(int argc, char **argv) {
    long scale = 0;
    int a = 1;
    if (a + 1 < argc && !strcmp(argv[a], "-s")) { scale = atol(argv[a + 1]); a += 2; }
    FILE *in = open_input(argc, argv, a);
    char line[512], name[32];
    static char extra[4096];
    while (fgets(line, sizeof line, in)) {
        long x, y;
        int pid;
        if (sscanf(line, "job %8s pid %d arrive %ld", name, &pid, &x) == 3 && njobs < MAX_JOBS) {
            strcpy(names[njobs], name);
            arrive[njobs] = x;
            first[njobs] = done[njobs] = resp[njobs] = turn[njobs] = -1;
            njobs++;
        } else if (sscanf(line, "seg %ld %ld %8s", &x, &y, name) == 3 && nsegs < MAX_SEGS) {
            int w = find(name);
            segs[nsegs++] = (struct seg){ x, y, w >= 0 ? w : !strcmp(name, ".") ? -2 : -1 };
        } else if (sscanf(line, "result %8s", name) == 1) {
            int w = find(name);
            if (w >= 0) sscanf(line, "result %*s arrive %*d first %ld done %ld response %ld turnaround %ld",
                               &first[w], &done[w], &resp[w], &turn[w]);
        } else if ((!strncmp(line, "io ", 3) || !strncmp(line, "average", 7)) &&
                   strlen(extra) + strlen(line) < sizeof extra) {
            strcat(extra, line);            /* printed below the table */
        }
    }
    if (in != stdin) { fclose(in); while (wait(0) > 0) ; }
    if (njobs == 0) { fprintf(stderr, "schedviz: no jobs in the input (is it the output of workload?)\n"); return 1; }
    long end = 0;
    for (int i = 0; i < nsegs; i++)
        if (segs[i].start >= 0 && segs[i].who != -2 && segs[i].start + segs[i].len > end)
            end = segs[i].start + segs[i].len;
    if (scale <= 0) scale = pick_scale(end);
    int cols = (int)((end + scale - 1) / scale);
    if (cols > 200) cols = 200;
    static long ran[MAX_JOBS + 2][200];      /* ms each job (and idle, other) ran per column */
    memset(ran, 0, sizeof ran);
    for (int i = 0; i < nsegs; i++)
        for (long t = segs[i].start; t < segs[i].start + segs[i].len; t++) {
            if (t < 0 || t / scale >= cols) continue;
            int row = segs[i].who >= 0 ? segs[i].who : segs[i].who == -1 ? MAX_JOBS : MAX_JOBS + 1;
            ran[row][t / scale]++;
        }
    printf("%-8s", "ms");
    for (int c = 0; c < cols; c += 10) printf("%-10ld", c * scale);
    printf("   (1 column = %ld ms)\n", scale);
    for (int j = 0; j < njobs; j++) {
        printf("%-8s", names[j]);
        for (int c = 0; c < cols; c++)
            putchar(ran[j][c] * 2 >= scale ? '#' : ran[j][c] ? '+' : ' ');
        putchar('\n');
    }
    printf("%-8s", "cpu");
    for (int c = 0; c < cols; c++) {
        int best = -1;
        long most = 0;
        for (int r = 0; r < MAX_JOBS + 2; r++)
            if (ran[r][c] > most) { most = ran[r][c]; best = r; }
        putchar(best < 0 ? ' ' : best == MAX_JOBS ? '-' : best == MAX_JOBS + 1 ? '.' : names[best][0]);
    }
    printf("\n\n%-8s %7s %7s %7s %9s %11s\n", "job", "arrive", "first", "done", "response", "turnaround");
    for (int j = 0; j < njobs; j++)
        printf("%-8s %7ld %7ld %7ld %9ld %11ld\n", names[j], arrive[j], first[j], done[j], resp[j], turn[j]);
    fputs(extra, stdout);
    return 0;
}
