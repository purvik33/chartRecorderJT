/* report.h - the reduced data set behind a PDF report (panel and web).
 *
 * A report never prints more than RPT_MAX_ROWS reading rows, whatever the
 * range and store interval: the row interval adapts (1 s ... 1 day) so a
 * day of 1-minute data prints every record and a month of 1-second data
 * prints 30-minute averages. Statistics (min / max / average / count) are
 * always taken over every stored record, and the trend keeps the min/max
 * of each chart column, so no excursion is lost. Days whose record file is
 * big are read from their 1-minute summary (daydata.h), which keeps a month
 * of 1 s data to a few seconds of work. */
#ifndef REPORT_H
#define REPORT_H

#include "data_model.h"
#include <time.h>
#include <stddef.h>

#define RPT_MAX_ROWS 1500
#define RPT_COLS     600

typedef struct {
    time_t t;                  /* row (interval) start */
    int    records;            /* stored records averaged into the row */
    float  v[CH_TOTAL];
    char   st[CH_TOTAL][6];    /* OK/HI/LO = value valid, else the fault */
} rpt_row_t;

typedef struct {
    time_t t0, t1;
    int    nch;
    int    interval;           /* seconds per reading row */
    int    aggregated;         /* 1 = some rows average several records */
    long   records;            /* stored records in the range */
    int    days;               /* days that had data */
    char   tag[CH_TOTAL][12];
    char   unit[CH_TOTAL][8];
    int    dec[CH_TOTAL];
    float  lo[CH_TOTAL], hi[CH_TOTAL];
    /* per-channel statistics over every stored record */
    float  mn[CH_TOTAL], mx[CH_TOTAL];
    double sum[CH_TOTAL];
    long   cnt[CH_TOTAL];
    /* trend: min/max per column across the range */
    float  cmn[RPT_COLS][CH_TOTAL], cmx[RPT_COLS][CH_TOTAL];
    unsigned char cok[RPT_COLS][CH_TOTAL];
    int    nrows;
    rpt_row_t rows[RPT_MAX_ROWS];
} report_t;

/* build the report for [t0, t1]. progress (0..1000) and cancel may be NULL.
 * Returns NULL on error/cancel/too long (msg says why). r->records == 0
 * means no data in the range. Free with report_free(). */
report_t *report_build(time_t t0, time_t t1, volatile int *progress,
                       volatile int *cancel, char *msg, size_t msglen);
void report_free(report_t *r);

/* "1 s", "30 s", "5 min", "1 h" ... */
void report_iv_text(int sec, char *out, size_t n);

#endif
