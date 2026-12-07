/* test_daydata.c - host checks for the stored-data layer (daydata.c) and
 * the report reduction (report.c): record/summary parsing, the one-minute
 * summary, its rebuild from a record file, and report statistics, row
 * interval and the 31-day limit.
 *
 * Build and run from an empty scratch directory (it writes logs/):
 *   gcc -std=c11 -Wall -Wextra -Isrc tests/test_daydata.c src/daydata.c \
 *       src/report.c -lm -o build/tests/test_daydata.exe
 */
#include "daydata.h"
#include "report.h"
#include "config.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

/* ---- stubs for what report.c takes from the application ---------------- */
app_cfg_t g_cfg;
channel_t g_ch[CH_TOTAL];
void data_lock(void) {}
void data_unlock(void) {}

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
    printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define NEAR(a, b, e) CHECK(fabs((double)(a) - (double)(b)) <= (e))

static const char *DAY = "2026-11-05";

/* value of channel ch at second s of the day - a known waveform */
static float wave(int ch, int s) { return (float)(ch * 10 + (s % 600) * 0.01); }

/* status of channel ch at second s: CH3 is OPEN for the first 30 s of
 * every 5th minute, CH4 is HI for second 10 of every minute */
static const char *stat(int ch, int s)
{
    if (ch == 2 && (s / 60) % 5 == 0 && s % 60 < 30) return "OPEN";
    if (ch == 3 && s % 60 == 10) return "HI";
    return "OK";
}

/* write a record file: 1 s rows from second s0 to s1 (exclusive) */
static void write_raw(int s0, int s1)
{
    char p[64];
    dd_raw_path(p, sizeof(p), DAY);
    FILE *f = fopen(p, "wb");
    fprintf(f, "timestamp");
    for (int i = 0; i < CH_TOTAL; i++) fprintf(f, ",T%d,T%d_st", i + 1, i + 1);
    fprintf(f, "\n");
    for (int s = s0; s < s1; s++) {
        fprintf(f, "%s %02d:%02d:%02d", DAY, s / 3600, (s / 60) % 60, s % 60);
        for (int i = 0; i < CH_TOTAL; i++)
            fprintf(f, ",%.3f,%s", (double)wave(i, s), stat(i, s));
        fprintf(f, "\n");
    }
    fclose(f);
}

static void test_parse(void)
{
    dd_rec_t r;
    CHECK(!dd_parse("timestamp,A,A_st\n", 0, &r));
    CHECK(!dd_parse("garbage\n", 0, &r));
    CHECK(dd_parse("2026-11-05 10:20:30,1.500,OK,2.000,OPEN,3.25,HI\n", 0, &r));
    CHECK(r.records == 1);
    NEAR(r.avg[0], 1.5, 1e-6);
    CHECK(r.n[0] == 1 && r.n[1] == 0 && r.n[2] == 1);
    CHECK(!strcmp(r.st[1], "OPEN") && !strcmp(r.st[2], "HI"));
    CHECK(r.n[3] == 0 && r.n[39] == 0);           /* short row: no value */
    struct tm tm = loc_tm(r.t);
    CHECK(tm.tm_hour == 10 && tm.tm_min == 20 && tm.tm_sec == 30);

    /* summary row round trip */
    dd_rec_t a, b;
    memset(&a, 0, sizeof(a));
    a.t = r.t - tm.tm_sec;
    a.records = 60;
    for (int i = 0; i < CH_TOTAL; i++) {
        a.avg[i] = i + 0.5f; a.mn[i] = (float)i; a.mx[i] = i + 1.0f;
        a.n[i] = 60; strcpy(a.st[i], "OK");
    }
    a.n[5] = 0; strcpy(a.st[5], "COMM");
    strcpy(a.st[6], "LO");
    char line[DD_ROW_MAX];
    size_t n = dd_sum_row_str(line, sizeof(line), &a, CH_TOTAL);
    CHECK(n > 100 && n < sizeof(line) - 1 && line[n - 1] == '\n');
    CHECK(dd_parse(line, 1, &b));
    CHECK(b.t == a.t && b.records == 60);
    NEAR(b.avg[7], 7.5, 1e-4); NEAR(b.mn[7], 7, 1e-4); NEAR(b.mx[7], 8, 1e-4);
    CHECK(b.n[7] == 60 && b.n[5] == 0 && !strcmp(b.st[5], "COMM"));
    CHECK(!strcmp(b.st[6], "LO") && b.n[6] == 60);
    /* the summary also reads as a record row (value,status pairs first) */
    CHECK(dd_parse(line, 0, &b));
    NEAR(b.avg[7], 7.5, 1e-4);

    char hdr[DD_ROW_MAX], tags[CH_TOTAL][12];
    for (int i = 0; i < CH_TOTAL; i++) snprintf(tags[i], 12, "T%d", i + 1);
    n = dd_sum_header_str(hdr, sizeof(hdr), (const char (*)[12])tags, CH_TOTAL);
    CHECK(!strncmp(hdr, "timestamp,T1,T1_st,T2", 21));
    CHECK(strstr(hdr, ",T40_min,T40_max,T40_n,records\n") != NULL);
}

static void test_acc(void)
{
    dd_acc_t a;
    dd_rec_t r, o;
    memset(&r, 0, sizeof(r));
    dd_acc_reset(&a, 1000);
    for (int k = 0; k < 4; k++) {
        r.t = 1000 + k; r.records = 1;
        for (int i = 0; i < CH_TOTAL; i++) {
            r.avg[i] = r.mn[i] = r.mx[i] = (float)(k * 2);
            r.n[i] = 1; strcpy(r.st[i], "OK");
        }
        if (k == 2) { strcpy(r.st[0], "LO"); }
        if (k == 1) { strcpy(r.st[1], "OPEN"); r.n[1] = 0; r.avg[1] = 99; }
        dd_acc_add(&a, &r);
    }
    dd_acc_rec(&a, &o);
    CHECK(o.t == 1000 && o.records == 4);
    NEAR(o.avg[2], 3.0, 1e-6);  NEAR(o.mn[2], 0, 1e-6); NEAR(o.mx[2], 6, 1e-6);
    CHECK(o.n[2] == 4 && !strcmp(o.st[2], "OK"));
    CHECK(!strcmp(o.st[0], "LO"));                 /* worst valid status */
    CHECK(o.n[1] == 3);                             /* OPEN sample left out */
    NEAR(o.avg[1], (0 + 4 + 6) / 3.0, 1e-5);

    /* a whole minute invalid: last status and value kept, n = 0 */
    dd_acc_reset(&a, 2000);
    r.n[0] = 0; strcpy(r.st[0], "COMM"); r.avg[0] = 5;
    dd_acc_add(&a, &r);
    dd_acc_rec(&a, &o);
    CHECK(o.n[0] == 0 && !strcmp(o.st[0], "COMM"));

    /* summary rows add with their weights */
    dd_acc_reset(&a, 0);
    memset(&r, 0, sizeof(r));
    r.records = 60; r.avg[0] = 10; r.mn[0] = 9; r.mx[0] = 11; r.n[0] = 60; strcpy(r.st[0], "OK");
    dd_acc_add(&a, &r);
    r.records = 20; r.avg[0] = 30; r.mn[0] = 29; r.mx[0] = 40; r.n[0] = 20;
    dd_acc_add(&a, &r);
    dd_acc_rec(&a, &o);
    CHECK(o.records == 80 && o.n[0] == 80);
    NEAR(o.avg[0], 15.0, 1e-5); NEAR(o.mn[0], 9, 0); NEAR(o.mx[0], 40, 0);
}

static int each_n;
static double each_sum;
static int each_cb(const dd_rec_t *r, void *ctx)
{
    (void)ctx;
    each_n++;
    each_sum += r->avg[0] * r->n[0];
    return 0;
}

static void test_rebuild(void)
{
    /* 3 h of 1 s rows (10,800 rows, > DD_RAW_BIG) from 01:00:00 */
    write_raw(3600, 3600 + 10800);
    char raw[64], sum[64];
    dd_raw_path(raw, sizeof(raw), DAY);
    dd_sum_path(sum, sizeof(sum), DAY);
    remove(sum);
    CHECK(dd_file_size(raw) > DD_RAW_BIG);
    CHECK(!dd_use_sum(DAY));                        /* no summary yet */

    /* from the record file, without a summary */
    each_n = 0; each_sum = 0;
    CHECK(dd_each_minute(DAY, each_cb, NULL) == 0);
    CHECK(each_n == 180);
    double raw_sum = each_sum;

    /* rebuild all but the last 10 minutes */
    time_t mid = dd_day_start(DAY);
    CHECK(dd_sum_rebuild(DAY, mid + 3600 + 10200) == 0);
    CHECK(dd_use_sum(DAY));
    dd_reader_t rd;
    memset(&rd, 0, sizeof(rd));
    CHECK(dd_open(&rd, DAY, 1));
    dd_rec_t r;
    int rows = 0, ok_rows = 1;
    long recs = 0;
    while (dd_next(&rd, &r)) {
        int s0 = (int)(r.t - mid);
        if (s0 % 60) ok_rows = 0;
        recs += r.records;
        /* expected average of CH1 over the minute */
        double e = 0;
        for (int s = s0; s < s0 + 60; s++) e += wave(0, s);
        e /= 60;
        if (fabs(r.avg[0] - e) > 1e-3) ok_rows = 0;
        if (r.n[0] != 60) ok_rows = 0;
        /* CH3 open for 30 s every 5th minute */
        int open = ((s0 / 60) % 5 == 0);
        if (r.n[2] != (open ? 30 : 60)) ok_rows = 0;
        /* CH4 HI once a minute: the minute's status is HI */
        if (strcmp(r.st[3], "HI")) ok_rows = 0;
        if (fabs(r.mn[1] - wave(1, s0)) > 1e-3) ok_rows = 0;
        rows++;
    }
    dd_close(&rd);
    CHECK(rows == 170);
    CHECK(recs == 170 * 60);
    CHECK(ok_rows);

    /* the tags came from the record file header */
    FILE *f = fopen(sum, "rb");
    char hl[DD_ROW_MAX];
    CHECK(f && fgets(hl, sizeof(hl), f) && !strncmp(hl, "timestamp,T1,T1_st,T2,T2_st", 27));
    if (f) fclose(f);

    /* complete it and read through dd_each_minute: same as from raw */
    CHECK(dd_sum_rebuild(DAY, 0) == 0);
    each_n = 0; each_sum = 0;
    CHECK(dd_each_minute(DAY, each_cb, NULL) == 0);
    CHECK(each_n == 180);
    NEAR(each_sum, raw_sum, fabs(raw_sum) * 1e-6 + 1e-3);

    /* a torn last row is not read */
    f = fopen(raw, "ab");
    fputs("2026-11-05 04:00:00,1.0,OK,2.0", f);
    fclose(f);
    memset(&rd, 0, sizeof(rd));
    CHECK(dd_open(&rd, DAY, 0));
    time_t t, last = 0;
    long n = 0;
    while (dd_next_line(&rd, &t)) { last = t; n++; }
    dd_close(&rd);
    CHECK(n == 10800);
    CHECK(last == mid + 3600 + 10799);
}

static void test_report(void)
{
    g_cfg.cards = 1;                                /* 8 channels */
    for (int i = 0; i < CH_TOTAL; i++) {
        snprintf(g_ch[i].tag, sizeof(g_ch[i].tag), "TT-%d", i + 1);
        snprintf(g_ch[i].unit, sizeof(g_ch[i].unit), "C");
        g_ch[i].lo = 0; g_ch[i].hi = 100;
    }
    char msg[120];
    time_t mid = dd_day_start(DAY);

    /* limit and order checks */
    CHECK(report_build(mid, mid - 1, NULL, NULL, msg, sizeof(msg)) == NULL);
    CHECK(report_build(mid, mid + 32 * 86400, NULL, NULL, msg, sizeof(msg)) == NULL);
    CHECK(strstr(msg, "31") != NULL);

    /* one hour: 5 s rows (720), averages of 5 records, from the records */
    report_t *R = report_build(mid + 3600, mid + 7199, NULL, NULL, msg, sizeof(msg));
    CHECK(R != NULL);
    if (R) {
        CHECK(R->nch == 8);
        CHECK(R->interval == 5);
        CHECK(R->records == 3600);
        CHECK(R->nrows == 720);
        CHECK(R->aggregated == 1);
        CHECK(R->days == 1);
        /* statistics over every record */
        double e = 0, mn = 1e9, mx = -1e9;
        for (int s = 3600; s < 7200; s++) {
            double v = wave(1, s);
            e += v; if (v < mn) mn = v; if (v > mx) mx = v;
        }
        NEAR(R->sum[1] / R->cnt[1], e / 3600, 1e-3);
        NEAR(R->mn[1], mn, 1e-4); NEAR(R->mx[1], mx, 1e-4);
        CHECK(R->cnt[1] == 3600);
        CHECK(R->cnt[2] == 3600 - 12 * 30);         /* CH3 open 30 s / 5 min */
        NEAR(R->rows[0].v[1], (wave(1, 3600) + wave(1, 3601) + wave(1, 3602) +
                               wave(1, 3603) + wave(1, 3604)) / 5, 1e-4);
        CHECK(R->rows[0].records == 5);
        CHECK(!strcmp(R->rows[0].st[2], "OPEN"));   /* whole 5 s open */
        report_free(R);
    }

    /* whole day: 1 min rows, read from the summary (raw is big) */
    R = report_build(mid, mid + 86399, NULL, NULL, msg, sizeof(msg));
    CHECK(R != NULL);
    if (R) {
        CHECK(R->interval == 60);
        CHECK(R->records == 10800);
        CHECK(R->nrows == 180);
        double e = 0, mn = 1e9, mx = -1e9;
        for (int s = 3600; s < 14400; s++) {
            double v = wave(1, s);
            e += v; if (v < mn) mn = v; if (v > mx) mx = v;
        }
        NEAR(R->sum[1] / R->cnt[1], e / 10800, 1e-3);
        NEAR(R->mn[1], mn, 1e-4); NEAR(R->mx[1], mx, 1e-4);
        /* the trend keeps the min/max of each column */
        float cmx = -1e9f;
        for (int k = 0; k < RPT_COLS; k++) if (R->cok[k][1] && R->cmx[k][1] > cmx) cmx = R->cmx[k][1];
        NEAR(cmx, mx, 1e-4);
        report_free(R);
    }

    /* 31 days: 30 min rows; days with no file are simply empty */
    R = report_build(mid - 15 * 86400, mid + 16 * 86400 - 1, NULL, NULL, msg, sizeof(msg));
    CHECK(R != NULL);
    if (R) {
        CHECK(R->interval == 1800);
        CHECK(R->records == 10800);
        CHECK(R->days == 1);
        CHECK(R->nrows == 6);
        report_free(R);
    }

    /* nothing stored in range */
    R = report_build(mid - 3 * 86400, mid - 2 * 86400, NULL, NULL, msg, sizeof(msg));
    CHECK(R != NULL && R->records == 0);
    if (R) report_free(R);

    /* cancel stops the build */
    volatile int cancel = 1;
    CHECK(report_build(mid, mid + 86399, NULL, &cancel, msg, sizeof(msg)) == NULL);
}

int main(void)
{
    MKDIR("logs");
    test_parse();
    test_acc();
    test_rebuild();
    test_report();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
