/* daydata.h - the stored process data on disk, and fast ways to read it.
 *
 * Two files per day:
 *   logs/YYYY-MM-DD.csv      every stored record (the store interval, down
 *                            to 1 s: up to ~45 MB a day). This is the record.
 *   logs/sum-YYYY-MM-DD.csv  one row per minute, derived from the stored
 *                            records only: per channel average + status, then
 *                            min / max / valid count, then the record count.
 *
 * The summary starts with the same "timestamp,value,status,..." layout as
 * the record file, so any reader of the record file can read it too. Charts
 * and long reports use the summary when the record file is large, so a day
 * of 1 s data (86,400 rows) is drawn from 1,440 rows. */
#ifndef DAYDATA_H
#define DAYDATA_H

#include "data_model.h"
#include <stdio.h>
#include <stddef.h>
#include <time.h>

/* a record file above this size is "big": charts read the summary */
#define DD_RAW_BIG       (4L * 1024 * 1024)
/* longest range one export / report may cover */
#define DD_MAX_DAYS      31

typedef struct {
    time_t t;                  /* record time (minute start for a summary) */
    int    records;            /* stored records this row stands for       */
    float  avg[CH_TOTAL];      /* value (average for a summary row)        */
    float  mn[CH_TOTAL];
    float  mx[CH_TOTAL];
    int    n[CH_TOTAL];        /* valid samples; 0 = no valid value        */
    char   st[CH_TOTAL][6];    /* OK HI LO OPEN COMM SKIP UNDER OVER       */
} dd_rec_t;

void dd_raw_path(char *out, size_t n, const char *day);   /* day = YYYY-MM-DD */
void dd_sum_path(char *out, size_t n, const char *day);
void dd_day_str(time_t t, char out[11]);
long dd_file_size(const char *path);                       /* -1 = missing */
time_t dd_day_start(const char *day);                      /* local midnight */
/* 1 when charts should read the summary for this day (it exists and the
 * record file is big) */
int  dd_use_sum(const char *day);
/* status text counts as a measured value (OK / HI / LO) */
int  dd_st_valid(const char *st);

/* ---- reading -------------------------------------------------------- */
typedef struct {
    FILE *f;
    int   sum;                 /* 1 = reading a summary file */
    long  size;
    int   dc_ymd;              /* cached local midnight of the last date */
    time_t dc_mid;
    char  line[8192];
} dd_reader_t;

/* open the record file (sum = 0) or the summary (sum = 1) of a day */
int  dd_open(dd_reader_t *r, const char *day, int sum);
/* next data row (header and broken rows skipped); 1 = got one, 0 = end */
int  dd_next(dd_reader_t *r, dd_rec_t *rec);
/* next complete data line as text (r->line) with its time, unparsed -
 * for copying records out quickly; 1 = got one, 0 = end */
int  dd_next_line(dd_reader_t *r, time_t *t);
long dd_pos(dd_reader_t *r);
void dd_close(dd_reader_t *r);
/* parse one line (record or summary layout); 1 = valid data row */
int  dd_parse(const char *line, int sum, dd_rec_t *rec);

/* ---- one-minute summary -------------------------------------------- */
typedef struct {
    time_t minute;             /* minute start; 0 = empty */
    int    records;
    double sum[CH_TOTAL];
    float  mn[CH_TOTAL], mx[CH_TOTAL];
    int    n[CH_TOTAL];
    unsigned char worst[CH_TOTAL];   /* 0 OK, 1 LO, 2 HI */
    float  last_v[CH_TOTAL];
    char   last_st[CH_TOTAL][6];
} dd_acc_t;

void dd_acc_reset(dd_acc_t *a, time_t minute);
/* add one stored record (or a summary row: its min/max/n are kept) */
void dd_acc_add(dd_acc_t *a, const dd_rec_t *r);
/* the accumulated minute as a summary row (status by the worst valid one) */
void dd_acc_rec(const dd_acc_t *a, dd_rec_t *out);
/* longest summary line (40 channels) */
#define DD_ROW_MAX 4096
void dd_sum_header(FILE *f, const char tags[][12], int nch);
void dd_sum_row(FILE *f, const dd_rec_t *r, int nch);
size_t dd_sum_header_str(char *b, size_t n, const char tags[][12], int nch);
size_t dd_sum_row_str(char *b, size_t n, const dd_rec_t *r, int nch);
/* every minute of a day as a summary row: from the summary file when there
 * is one, else aggregated from the record file. cb returns non-zero to stop.
 * Returns 0 done, 1 stopped by cb, -1 out of memory. */
int  dd_each_minute(const char *day, int (*cb)(const dd_rec_t *, void *), void *ctx);
/* rebuild a day's summary from its record file, rows before `before`
 * only (0 = all); written to a temp file and renamed. 0 = ok */
int  dd_sum_rebuild(const char *day, time_t before);

#endif
