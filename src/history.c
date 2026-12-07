#include "history.h"
#include "data_model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* One-day cache. The trend and polar views reload today every few seconds;
 * re-parsing the whole day file each time (up to ~1 MB of CSV) stalled the
 * touch screen. Rows are only ever appended, so the cache remembers how far
 * the file was read and parses just the new rows. A past day is parsed once
 * and then served from memory. */
static struct {
    int     valid;
    time_t  day;
    int     group;
    long    off;            /* bytes of complete rows already parsed */
    int     rows;
    float   sum[CH_PER_GROUP][TREND_BUCKETS];
    int     cnt[CH_PER_GROUP][TREND_BUCKETS];
} hc;

static void parse_rows(FILE *f, int group)
{
    char line[4096];
    int first_field = group * CH_PER_GROUP * 2;   /* fields after timestamp */

    for (;;) {
        long pos = ftell(f);
        if (!fgets(line, sizeof(line), f)) break;
        if (!strchr(line, '\n')) {
            if (feof(f)) {            /* row still being written: next time */
                fseek(f, pos, SEEK_SET);
                break;
            }
            int c;                    /* over-long row: skip it */
            while ((c = fgetc(f)) != EOF && c != '\n') { }
            hc.off = ftell(f);
            continue;
        }
        hc.off = ftell(f);
        if (!strncmp(line, "timestamp", 9)) continue;

        int Y, M, D, h, m, s;
        if (sscanf(line, "%4d-%2d-%2d %2d:%2d:%2d",
                   &Y, &M, &D, &h, &m, &s) != 6) continue;
        int bucket = (h * 3600 + m * 60 + s) / TREND_BUCKET_SEC;
        if (bucket < 0 || bucket >= TREND_BUCKETS) continue;
        hc.rows++;

        /* walk comma-separated fields: value,status per channel */
        char *p = strchr(line, ',');
        int field = 0;
        float v = 0;
        while (p && field < first_field + CH_PER_GROUP * 2) {
            p++;
            if (field >= first_field) {
                int rel = field - first_field;
                int ch  = rel / 2;
                if ((rel & 1) == 0) {
                    v = strtof(p, NULL);
                } else {
                    /* status field: valid if OK / HI / LO */
                    if (!strncmp(p, "OK", 2) || !strncmp(p, "HI", 2) ||
                        !strncmp(p, "LO", 2)) {
                        hc.sum[ch][bucket] += v;
                        hc.cnt[ch][bucket]++;
                    }
                }
            }
            field++;
            p = strchr(p, ',');
        }
    }
}

int history_load(time_t day_start, int group, trend_day_t *out)
{
    memset(out, 0, sizeof(*out));

    struct tm dt = loc_tm(day_start);
    char path[64];
    snprintf(path, sizeof(path), "logs/%04d-%02d-%02d.csv",
             dt.tm_year + 1900, dt.tm_mon + 1, dt.tm_mday);

    FILE *f = fopen(path, "r");
    if (!f) { hc.valid = 0; return 0; }

    fseek(f, 0, SEEK_END);
    long size = ftell(f);

    /* start over for another day/group, or if the file got shorter
     * (replaced or rewritten) */
    if (!hc.valid || hc.day != day_start || hc.group != group || size < hc.off) {
        memset(&hc, 0, sizeof(hc));
        hc.valid = 1;
        hc.day   = day_start;
        hc.group = group;
    }
    if (size > hc.off) {
        fseek(f, hc.off, SEEK_SET);
        parse_rows(f, group);
    }
    fclose(f);

    for (int c = 0; c < CH_PER_GROUP; c++)
        for (int b = 0; b < TREND_BUCKETS; b++)
            if (hc.cnt[c][b] > 0) {
                out->val[c][b] = hc.sum[c][b] / (float)hc.cnt[c][b];
                out->ok[c][b]  = 1;
            }

    /* sample-hold: bridge short gaps (slow store intervals) so lines
     * stay continuous; gaps longer than 5 minutes remain real gaps */
    int max_hold = 300 / TREND_BUCKET_SEC;
    if (max_hold < 1) max_hold = 1;
    for (int c = 0; c < CH_PER_GROUP; c++) {
        int last = -1;
        for (int b = 0; b < TREND_BUCKETS; b++) {
            if (out->ok[c][b]) {
                last = b;
            } else if (last >= 0 && (b - last) <= max_hold) {
                out->val[c][b] = out->val[c][last];
                out->ok[c][b]  = 1;
            }
        }
    }
    return hc.rows;
}

void history_overlay_live(trend_day_t *out, time_t day_start, int group)
{
    static float   sum[CH_PER_GROUP][TREND_BUCKETS];
    static int     cnt[CH_PER_GROUP][TREND_BUCKETS];
    static float   lval[CH_PER_GROUP * LIVE_SECS];
    static uint8_t lok[CH_PER_GROUP * LIVE_SECS];
    memset(sum, 0, sizeof(sum));
    memset(cnt, 0, sizeof(cnt));

    /* the whole live hour of this group in ONE lock (it used to take the
     * data mutex once per second per channel: 28,800 times) */
    time_t now = time(NULL);
    time_t t0  = now - LIVE_SECS + 1;
    data_live_copy(group * CH_PER_GROUP, CH_PER_GROUP, t0, LIVE_SECS, lval, lok);

    for (int k = 0; k < LIVE_SECS; k++) {
        time_t t = t0 + k;
        if (t < day_start || t >= day_start + 86400) continue;
        int b = (int)((t - day_start) / TREND_BUCKET_SEC);
        if (b < 0 || b >= TREND_BUCKETS) continue;
        for (int c = 0; c < CH_PER_GROUP; c++) {
            if (lok[c * LIVE_SECS + k]) {
                sum[c][b] += lval[c * LIVE_SECS + k];
                cnt[c][b]++;
            }
        }
    }

    for (int c = 0; c < CH_PER_GROUP; c++)
        for (int b = 0; b < TREND_BUCKETS; b++)
            if (cnt[c][b] > 0) {
                out->val[c][b] = sum[c][b] / (float)cnt[c][b];
                out->ok[c][b]  = 1;
            }
}
