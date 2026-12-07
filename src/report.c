/* report.c - see report.h */
#include "report.h"
#include "daydata.h"
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const int rpt_ivs[] = {
    1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800,
    3600, 7200, 10800, 21600, 43200, 86400
};

void report_iv_text(int sec, char *out, size_t n)
{
    if (sec < 60)               snprintf(out, n, "%d s", sec);
    else if (sec < 3600)        snprintf(out, n, "%d min", sec / 60);
    else if (sec < 86400)       snprintf(out, n, "%d h", sec / 3600);
    else                        snprintf(out, n, "%d day", sec / 86400);
}

void report_free(report_t *r) { free(r); }

static void emit_row(report_t *r, const dd_acc_t *acc)
{
    if (r->nrows >= RPT_MAX_ROWS || acc->records <= 0) return;
    static const dd_rec_t zero;
    dd_rec_t o = zero;
    dd_acc_rec(acc, &o);
    rpt_row_t *w = &r->rows[r->nrows++];
    w->t = o.t;
    w->records = o.records;
    if (o.records > 1) r->aggregated = 1;
    for (int i = 0; i < CH_TOTAL; i++) {
        w->v[i] = o.avg[i];
        memcpy(w->st[i], o.st[i], 6);
    }
}

report_t *report_build(time_t t0, time_t t1, volatile int *progress,
                       volatile int *cancel, char *msg, size_t msglen)
{
    if (t1 < t0) { snprintf(msg, msglen, "End is before start"); return NULL; }
    if (t1 - t0 > (time_t)DD_MAX_DAYS * 86400 + 60) {
        snprintf(msg, msglen, "Range too long: %d days maximum", DD_MAX_DAYS);
        return NULL;
    }
    report_t *r = (report_t *)calloc(1, sizeof(*r));
    if (!r) { snprintf(msg, msglen, "Out of memory"); return NULL; }
    r->t0 = t0;
    r->t1 = t1;

    int nch = g_cfg.cards * CH_PER_GROUP;
    if (nch < CH_PER_GROUP) nch = CH_PER_GROUP;
    if (nch > CH_TOTAL) nch = CH_TOTAL;
    r->nch = nch;
    data_lock();
    for (int i = 0; i < CH_TOTAL; i++) {
        snprintf(r->tag[i],  sizeof(r->tag[i]),  "%s", g_ch[i].tag);
        snprintf(r->unit[i], sizeof(r->unit[i]), "%s", g_ch[i].unit);
        r->dec[i] = ch_dec(&g_ch[i]);
        r->lo[i] = g_ch[i].lo;
        r->hi[i] = g_ch[i].hi;
        if (!(r->hi[i] > r->lo[i])) { r->lo[i] = 0; r->hi[i] = 1; }
    }
    data_unlock();

    /* row interval: the shortest that keeps the reading table bounded */
    double span = (double)(t1 - t0) + 1.0;
    r->interval = rpt_ivs[sizeof(rpt_ivs) / sizeof(rpt_ivs[0]) - 1];
    for (size_t k = 0; k < sizeof(rpt_ivs) / sizeof(rpt_ivs[0]); k++)
        if (span / rpt_ivs[k] <= RPT_MAX_ROWS - 10) { r->interval = rpt_ivs[k]; break; }

    /* the calendar days covering the range, and which file to read */
    char days[DD_MAX_DAYS + 3][11];
    int  use_sum[DD_MAX_DAYS + 3];
    long bytes[DD_MAX_DAYS + 3], total = 0;
    int  nd = 0;
    {
        struct tm tm = loc_tm(t0);
        tm.tm_hour = 12; tm.tm_min = 0; tm.tm_sec = 0; tm.tm_isdst = -1;
        for (; nd < DD_MAX_DAYS + 3; tm.tm_mday++) {
            struct tm c = tm;
            time_t mid = mktime(&c);
            if (mid == (time_t)-1) break;
            dd_day_str(mid, days[nd]);
            if (dd_day_start(days[nd]) > t1) break;
            /* a summary is used only when it cannot change the numbers that
             * matter: rows of a minute or longer, and a record file too big
             * to read quickly */
            use_sum[nd] = r->interval >= 60 && dd_use_sum(days[nd]);
            char p[64];
            if (use_sum[nd]) dd_sum_path(p, sizeof(p), days[nd]);
            else             dd_raw_path(p, sizeof(p), days[nd]);
            bytes[nd] = dd_file_size(p);
            if (bytes[nd] > 0) total += bytes[nd];
            nd++;
        }
    }

    for (int i = 0; i < CH_TOTAL; i++) { r->mn[i] = 1e30f; r->mx[i] = -1e30f; }

    static const dd_reader_t rzero;
    dd_reader_t *rd = (dd_reader_t *)malloc(sizeof(*rd));
    dd_rec_t *rec = (dd_rec_t *)malloc(sizeof(*rec));
    dd_acc_t *acc = (dd_acc_t *)malloc(sizeof(*acc));
    if (!rd || !rec || !acc) {
        free(rd); free(rec); free(acc); free(r);
        snprintf(msg, msglen, "Out of memory");
        return NULL;
    }
    int have = 0;
    long done = 0, nrow = 0;
    int stopped = 0;

    for (int di = 0; di < nd && !stopped; di++) {
        if (cancel && *cancel) { stopped = 1; break; }
        *rd = rzero;
        if (bytes[di] <= 0 || !dd_open(rd, days[di], use_sum[di])) continue;
        time_t mid = dd_day_start(days[di]);
        int any = 0;
        while (dd_next(rd, rec)) {
            if ((++nrow & 511) == 0) {
                if (cancel && *cancel) { stopped = 1; break; }
                if (progress && total > 0)
                    *progress = (int)((double)(done + dd_pos(rd)) * 1000.0 / total);
            }
            if (rec->t < t0 || rec->t > t1) continue;
            any = 1;
            r->records += rec->records;
            int col = (int)((double)(rec->t - t0) * RPT_COLS / span);
            if (col < 0) col = 0;
            if (col >= RPT_COLS) col = RPT_COLS - 1;
            for (int i = 0; i < nch; i++) {
                if (rec->n[i] <= 0) continue;
                if (rec->mn[i] < r->mn[i]) r->mn[i] = rec->mn[i];
                if (rec->mx[i] > r->mx[i]) r->mx[i] = rec->mx[i];
                r->sum[i] += (double)rec->avg[i] * rec->n[i];
                r->cnt[i] += rec->n[i];
                if (!r->cok[col][i] || rec->mn[i] < r->cmn[col][i]) r->cmn[col][i] = rec->mn[i];
                if (!r->cok[col][i] || rec->mx[i] > r->cmx[col][i]) r->cmx[col][i] = rec->mx[i];
                r->cok[col][i] = 1;
            }
            /* reading rows: interval buckets aligned to local midnight */
            time_t b = mid + ((rec->t - mid) / r->interval) * r->interval;
            if (have && acc->minute != b) { emit_row(r, acc); have = 0; }
            if (!have) { dd_acc_reset(acc, b); have = 1; }
            dd_acc_add(acc, rec);
        }
        done += bytes[di];
        dd_close(rd);
        if (any) r->days++;
    }
    if (have && !stopped) emit_row(r, acc);
    free(rd); free(rec); free(acc);

    if (stopped) {
        free(r);
        snprintf(msg, msglen, "Cancelled");
        return NULL;
    }
    if (progress) *progress = 1000;
    if (r->records == 0) snprintf(msg, msglen, "No data in the selected period");
    else                 msg[0] = 0;
    return r;
}
