/* test_history.c - the incremental day-file cache in history.c must give
 * exactly the same buckets as a fresh full parse, while rows are appended,
 * including a row that is only half written when it is read.
 * Build: gcc -std=c11 -Wall -Wextra -Isrc tests/test_history.c src/history.c src/daydata.c -o build/tests/test_history.exe
 * Run from a scratch directory: it creates logs/<date>.csv there. */
#include "history.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

/* history.c's live overlay needs this; not exercised here */
void data_live_copy(int ch0, int n, time_t t0, int secs, float *val, uint8_t *ok)
{
    (void)ch0; (void)t0;
    memset(val, 0, sizeof(float) * (size_t)n * (size_t)secs);
    memset(ok, 0, (size_t)n * (size_t)secs);
}

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static trend_day_t a, b;
static char path[64];

static void row(FILE *f, int sec, int full)
{
    char line[2048];
    int o = snprintf(line, sizeof line, "2026-11-30 %02d:%02d:%02d",
                     sec / 3600, sec % 3600 / 60, sec % 60);
    for (int c = 0; c < 40; c++)
        o += snprintf(line + o, sizeof line - (size_t)o, ",%.3f,%s",
                      50.0 + 10.0 * sin(sec / 900.0 + c), (sec / 60 + c) % 7 ? "OK" : "COMM");
    if (full) fprintf(f, "%s\n", line);
    else      fprintf(f, "%.*s", o / 2, line);       /* torn: half a row */
}

/* reference: a fresh parse of the whole file (cache forced to restart by
 * loading another group first) */
static int fresh(time_t day, int group, trend_day_t *out)
{
    history_load(day, group ^ 1, out);
    return history_load(day, group, out);
}

static int same(const trend_day_t *x, const trend_day_t *y)
{
    for (int c = 0; c < CH_PER_GROUP; c++)
        for (int k = 0; k < TREND_BUCKETS; k++) {
            if (x->ok[c][k] != y->ok[c][k]) return 0;
            if (x->ok[c][k] && fabsf(x->val[c][k] - y->val[c][k]) > 1e-4f) return 0;
        }
    return 1;
}

int main(void)
{
    MKDIR("logs");
    struct tm t = {0};
    t.tm_year = 2026 - 1900; t.tm_mon = 10; t.tm_mday = 30; t.tm_isdst = -1;
    time_t day = mktime(&t);
    snprintf(path, sizeof path, "logs/2026-11-30.csv");

    FILE *f = fopen(path, "w");
    fprintf(f, "timestamp,x\n");
    for (int s = 0; s < 3600; s += 60) row(f, s, 1);
    fclose(f);

    for (int g = 0; g < 2; g++) {
        int n1 = history_load(day, g, &a);
        int n2 = fresh(day, g, &b);
        CHECK(n1 == 60 && n2 == 60, "group %d first load rows %d/%d", g, n1, n2);
        CHECK(same(&a, &b), "group %d first load buckets", g);
    }

    /* grow the file in steps, sometimes ending in a half-written row */
    int sec = 3600;
    for (int step = 0; step < 30; step++) {
        f = fopen(path, "a");
        for (int k = 0; k < 7; k++, sec += 60) row(f, sec, 1);
        int torn = (step % 3 == 0);
        if (torn) row(f, sec, 0);
        fclose(f);

        int n1 = history_load(day, 0, &a);          /* incremental */
        int n2 = fresh(day, 0, &b);
        CHECK(n1 == n2, "step %d rows incr %d vs fresh %d", step, n1, n2);
        CHECK(same(&a, &b), "step %d buckets differ", step);

        if (torn) {   /* finish the torn row the way the logger would */
            f = fopen(path, "a");
            fprintf(f, "\n");
            fclose(f);
            /* a completed torn row is garbage either way - both must agree */
            history_load(day, 0, &a);
            fresh(day, 0, &b);
            CHECK(same(&a, &b), "step %d after torn row", step);
            sec += 60;
        }
    }

    /* file replaced by a shorter one: cache must start over */
    f = fopen(path, "w");
    fprintf(f, "timestamp,x\n");
    for (int s = 0; s < 600; s += 60) row(f, s, 1);
    fclose(f);
    int n1 = history_load(day, 0, &a);
    int n2 = fresh(day, 0, &b);
    CHECK(n1 == 10 && n2 == 10, "shrunk file rows %d/%d", n1, n2);
    CHECK(same(&a, &b), "shrunk file buckets");

    /* missing day */
    struct tm t2 = t; t2.tm_mday = 29;
    CHECK(history_load(mktime(&t2), 0, &a) == 0, "missing day");

    remove(path);
    printf("%d checks passed, %d failed\n", checks - fails, fails);
    return fails ? 1 : 0;
}
