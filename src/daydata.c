/* daydata.c - see daydata.h */
#include "daydata.h"
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#ifndef _WIN32
#include <unistd.h>
#include <fcntl.h>
#endif

void dd_raw_path(char *out, size_t n, const char *day)
{
    snprintf(out, n, "logs/%s.csv", day);
}

void dd_sum_path(char *out, size_t n, const char *day)
{
    snprintf(out, n, "logs/sum-%s.csv", day);
}

void dd_day_str(time_t t, char out[11])
{
    struct tm tm = loc_tm(t);
    char b[40];
    snprintf(b, sizeof(b), "%04d-%02d-%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    memcpy(out, b, 10);
    out[10] = 0;
}

long dd_file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    long sz = -1;
    if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
    fclose(f);
    return sz;
}

time_t dd_day_start(const char *day)
{
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    if (sscanf(day, "%4d-%2d-%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday) != 3)
        return (time_t)-1;
    tm.tm_year -= 1900;
    tm.tm_mon  -= 1;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

int dd_use_sum(const char *day)
{
    char p[64];
    dd_sum_path(p, sizeof(p), day);
    if (dd_file_size(p) <= 0) return 0;
    dd_raw_path(p, sizeof(p), day);
    return dd_file_size(p) > DD_RAW_BIG;
}

int dd_st_valid(const char *st)
{
    return (st[0] == 'O' && st[1] == 'K') || (st[0] == 'H' && st[1] == 'I') ||
           (st[0] == 'L' && st[1] == 'O');
}

/* ---- parsing ------------------------------------------------------------ */

/* local midnight of the last date seen: mktime() per row (it re-reads the
 * time zone each call) made a month of 1 s rows crawl */
typedef struct { int ymd; time_t mid; } day_cache_t;

static time_t row_time(const char *line, day_cache_t *dc)
{
    int Y, M, D, h, m, s;
    if (sscanf(line, "%4d-%2d-%2d %2d:%2d:%2d", &Y, &M, &D, &h, &m, &s) != 6)
        return (time_t)-1;
    if (M < 1 || M > 12 || D < 1 || D > 31 || h < 0 || h > 23 ||
        m < 0 || m > 59 || s < 0 || s > 60)
        return (time_t)-1;
    int ymd = Y * 10000 + M * 100 + D;
    if (!dc || dc->ymd != ymd) {
        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D;
        tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = s;
        tm.tm_isdst = -1;
        time_t t = mktime(&tm);
        if (t == (time_t)-1) return t;
        if (dc) { dc->ymd = ymd; dc->mid = t - (h * 3600 + m * 60 + s); }
        return t;
    }
    return dc->mid + h * 3600 + m * 60 + s;
}

/* next comma-separated field: returns its start, sets *end past it */
static const char *field(const char *p, const char **next)
{
    const char *e = p;
    while (*e && *e != ',' && *e != '\n' && *e != '\r') e++;
    *next = (*e == ',') ? e + 1 : NULL;
    return p;
}

static int parse_line(const char *line, int sum, dd_rec_t *r, day_cache_t *dc)
{
    if (!strncmp(line, "timestamp", 9)) return 0;
    time_t t = row_time(line, dc);
    if (t == (time_t)-1) return 0;
    r->t = t;
    r->records = 1;

    const char *p = strchr(line, ',');
    if (!p) return 0;
    p++;
    int ch;
    for (ch = 0; ch < CH_TOTAL && p; ch++) {
        const char *nx;
        char *end;
        field(p, &nx);
        float v = strtof(p, &end);
        r->avg[ch] = v;
        if (!nx) { p = NULL; break; }
        const char *sp = nx;
        field(sp, &nx);
        int k = 0;
        while (k < 5 && sp[k] && sp[k] != ',' && sp[k] != '\n' && sp[k] != '\r') {
            r->st[ch][k] = sp[k];
            k++;
        }
        r->st[ch][k] = 0;
        int ok = (end != p) && dd_st_valid(r->st[ch]);
        r->n[ch]  = ok;
        r->mn[ch] = v;
        r->mx[ch] = v;
        p = nx;
    }
    if (ch == 0) return 0;
    for (; ch < CH_TOTAL; ch++) {       /* short row: rest has no value */
        r->avg[ch] = r->mn[ch] = r->mx[ch] = 0;
        r->n[ch] = 0;
        strcpy(r->st[ch], "-");
    }
    if (!sum) return 1;

    /* summary: min,max,n per channel, then the record count */
    for (ch = 0; ch < CH_TOTAL && p; ch++) {
        const char *nx;
        char *end;
        r->mn[ch] = strtof(p, &end);
        field(p, &nx); if (!nx) { p = NULL; break; }
        p = nx;
        r->mx[ch] = strtof(p, &end);
        field(p, &nx); if (!nx) { p = NULL; break; }
        p = nx;
        int n = atoi(p);
        if (!r->n[ch]) n = 0;             /* status says no valid value */
        r->n[ch] = n < 0 ? 0 : n;
        field(p, &nx);
        p = nx;
    }
    if (p) {
        int rc = atoi(p);
        if (rc > 0) r->records = rc;
    }
    return 1;
}

int dd_parse(const char *line, int sum, dd_rec_t *rec)
{
    return parse_line(line, sum, rec, NULL);
}

/* ---- reader ------------------------------------------------------------- */

int dd_open(dd_reader_t *r, const char *day, int sum)
{
    char p[64];
    if (sum) dd_sum_path(p, sizeof(p), day);
    else     dd_raw_path(p, sizeof(p), day);
    r->sum = sum;
    r->size = 0;
    r->dc_ymd = 0;
    r->dc_mid = 0;
    r->f = fopen(p, "rb");
    if (!r->f) return 0;
    if (fseek(r->f, 0, SEEK_END) == 0) r->size = ftell(r->f);
    fseek(r->f, 0, SEEK_SET);
    /* a big sequential read: a larger stdio buffer halves the syscalls */
    setvbuf(r->f, NULL, _IOFBF, 65536);
    return 1;
}

int dd_next(dd_reader_t *r, dd_rec_t *rec)
{
    if (!r->f) return 0;
    day_cache_t dc = { r->dc_ymd, r->dc_mid };
    while (fgets(r->line, sizeof(r->line), r->f)) {
        size_t ln = strlen(r->line);
        if (ln == 0) continue;
        if (r->line[ln - 1] != '\n') {
            if (feof(r->f)) return 0;      /* row still being written */
            int c;                         /* over-long row: skip it */
            while ((c = fgetc(r->f)) != EOF && c != '\n') { }
            continue;
        }
        int ok = parse_line(r->line, r->sum, rec, &dc);
        r->dc_ymd = dc.ymd;
        r->dc_mid = dc.mid;
        if (ok) return 1;
    }
    return 0;
}

int dd_next_line(dd_reader_t *r, time_t *t)
{
    if (!r->f) return 0;
    day_cache_t dc = { r->dc_ymd, r->dc_mid };
    while (fgets(r->line, sizeof(r->line), r->f)) {
        size_t ln = strlen(r->line);
        if (ln == 0) continue;
        if (r->line[ln - 1] != '\n') {
            if (feof(r->f)) return 0;
            int c;
            while ((c = fgetc(r->f)) != EOF && c != '\n') { }
            continue;
        }
        if (!strncmp(r->line, "timestamp", 9)) continue;
        time_t v = row_time(r->line, &dc);
        r->dc_ymd = dc.ymd;
        r->dc_mid = dc.mid;
        if (v == (time_t)-1) continue;
        *t = v;
        return 1;
    }
    return 0;
}

/* channel tags from a "timestamp,TAG,TAG_st,..." header line */
static void header_tags(const char *line, char tags[][12])
{
    const char *p = line;
    int fld = 0;
    while (p) {
        const char *nx;
        field(p, &nx);
        if (fld >= 1 && (fld & 1) && (fld - 1) / 2 < CH_TOTAL) {
            int ch = (fld - 1) / 2, k = 0;
            while (k < 11 && p[k] && p[k] != ',' && p[k] != '\n' && p[k] != '\r') {
                tags[ch][k] = p[k];
                k++;
            }
            tags[ch][k] = 0;
        }
        fld++;
        p = nx;
    }
}

long dd_pos(dd_reader_t *r)
{
    return r->f ? ftell(r->f) : 0;
}

void dd_close(dd_reader_t *r)
{
    if (r->f) fclose(r->f);
    r->f = NULL;
}

/* ---- one-minute summary ------------------------------------------------- */

void dd_acc_reset(dd_acc_t *a, time_t minute)
{
    memset(a, 0, sizeof(*a));
    a->minute = minute;
    for (int i = 0; i < CH_TOTAL; i++) strcpy(a->last_st[i], "-");
}

void dd_acc_add(dd_acc_t *a, const dd_rec_t *r)
{
    a->records += r->records;
    for (int i = 0; i < CH_TOTAL; i++) {
        a->last_v[i] = r->avg[i];
        memcpy(a->last_st[i], r->st[i], 6);
        if (r->n[i] <= 0) continue;
        if (a->n[i] == 0 || r->mn[i] < a->mn[i]) a->mn[i] = r->mn[i];
        if (a->n[i] == 0 || r->mx[i] > a->mx[i]) a->mx[i] = r->mx[i];
        a->sum[i] += (double)r->avg[i] * r->n[i];
        a->n[i]   += r->n[i];
        int w = (r->st[i][0] == 'H') ? 2 : (r->st[i][0] == 'L') ? 1 : 0;
        if (w > a->worst[i]) a->worst[i] = (unsigned char)w;
    }
}

void dd_acc_rec(const dd_acc_t *a, dd_rec_t *o)
{
    o->t = a->minute;
    o->records = a->records;
    for (int i = 0; i < CH_TOTAL; i++) {
        o->n[i] = a->n[i];
        if (a->n[i] > 0) {
            o->avg[i] = (float)(a->sum[i] / a->n[i]);
            o->mn[i]  = a->mn[i];
            o->mx[i]  = a->mx[i];
            strcpy(o->st[i], a->worst[i] == 2 ? "HI" : a->worst[i] == 1 ? "LO" : "OK");
        } else {
            o->avg[i] = a->last_v[i];
            o->mn[i] = o->mx[i] = 0;
            memcpy(o->st[i], a->last_st[i], 6);
        }
    }
}

/* append to a bounded buffer */
static size_t ap(char *b, size_t n, size_t o, const char *fmt, ...)
{
    if (o >= n) return o;
    va_list v;
    va_start(v, fmt);
    int k = vsnprintf(b + o, n - o, fmt, v);
    va_end(v);
    if (k < 0) return o;
    return (o + (size_t)k < n) ? o + (size_t)k : n - 1;
}

size_t dd_sum_header_str(char *b, size_t n, const char tags[][12], int nch)
{
    size_t o = ap(b, n, 0, "timestamp");
    for (int i = 0; i < nch; i++) o = ap(b, n, o, ",%s,%s_st", tags[i], tags[i]);
    for (int i = 0; i < nch; i++)
        o = ap(b, n, o, ",%s_min,%s_max,%s_n", tags[i], tags[i], tags[i]);
    return ap(b, n, o, ",records\n");
}

size_t dd_sum_row_str(char *b, size_t n, const dd_rec_t *r, int nch)
{
    struct tm tm = loc_tm(r->t);
    size_t o = ap(b, n, 0, "%04d-%02d-%02d %02d:%02d:%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    for (int i = 0; i < nch; i++)
        o = ap(b, n, o, ",%.3f,%s", (double)r->avg[i], r->st[i]);
    for (int i = 0; i < nch; i++) {
        if (r->n[i] > 0)
            o = ap(b, n, o, ",%.3f,%.3f,%d", (double)r->mn[i], (double)r->mx[i], r->n[i]);
        else
            o = ap(b, n, o, ",,,0");
    }
    return ap(b, n, o, ",%d\n", r->records);
}

void dd_sum_header(FILE *f, const char tags[][12], int nch)
{
    char b[DD_ROW_MAX];
    size_t n = dd_sum_header_str(b, sizeof(b), tags, nch);
    fwrite(b, 1, n, f);
}

void dd_sum_row(FILE *f, const dd_rec_t *r, int nch)
{
    char b[DD_ROW_MAX];
    size_t n = dd_sum_row_str(b, sizeof(b), r, nch);
    fwrite(b, 1, n, f);
}

int dd_each_minute(const char *day, int (*cb)(const dd_rec_t *, void *), void *ctx)
{
    dd_reader_t *rd = (dd_reader_t *)calloc(1, sizeof(*rd));
    dd_rec_t *rec = (dd_rec_t *)malloc(sizeof(*rec));
    dd_rec_t *row = (dd_rec_t *)malloc(sizeof(*row));
    dd_acc_t *acc = (dd_acc_t *)malloc(sizeof(*acc));
    int rc = 0;
    if (!rd || !rec || !row || !acc) { rc = -1; goto out; }

    if (dd_open(rd, day, 1)) {                 /* the summary: as it is */
        while (dd_next(rd, rec))
            if (cb(rec, ctx)) { rc = 1; break; }
        dd_close(rd);
        goto out;
    }
    if (!dd_open(rd, day, 0)) goto out;        /* no data that day */
    int have = 0;
    while (dd_next(rd, rec)) {
        time_t mn = rec->t - (rec->t - rd->dc_mid) % 60;
        if (have && acc->minute != mn) {
            dd_acc_rec(acc, row);
            have = 0;
            if (cb(row, ctx)) { rc = 1; break; }
        }
        if (!have) { dd_acc_reset(acc, mn); have = 1; }
        dd_acc_add(acc, rec);
    }
    if (have && rc == 0) {
        dd_acc_rec(acc, row);
        if (cb(row, ctx)) rc = 1;
    }
    dd_close(rd);
out:
    free(rd); free(rec); free(row); free(acc);
    return rc;
}

int dd_sum_rebuild(const char *day, time_t before)
{
    char raw[64], sum[64], tmp[72];
    dd_raw_path(raw, sizeof(raw), day);
    dd_sum_path(sum, sizeof(sum), day);
    snprintf(tmp, sizeof(tmp), "%s.tmp", sum);

    FILE *in = fopen(raw, "rb");
    if (!in) return -1;
    FILE *out = fopen(tmp, "wb");
    if (!out) { fclose(in); return -1; }
    setvbuf(in, NULL, _IOFBF, 65536);

    static char line[8192];               /* logger thread only */
    static dd_rec_t rec, row;
    static dd_acc_t acc;
    char tags[CH_TOTAL][12];
    for (int i = 0; i < CH_TOTAL; i++) snprintf(tags[i], sizeof(tags[i]), "CH%d", i + 1);

    day_cache_t dc = { 0, 0 };
    int have = 0, header = 0;
    while (fgets(line, sizeof(line), in)) {
        if (!strchr(line, '\n')) break;    /* torn last row */
        if (!strncmp(line, "timestamp", 9)) {
            header_tags(line, tags);   /* the record file's own tags */
            continue;
        }
        if (!parse_line(line, 0, &rec, &dc)) continue;
        if (before && rec.t >= before) break;
        time_t mn = rec.t - (rec.t - dc.mid) % 60;
        if (!header) { dd_sum_header(out, (const char (*)[12])tags, CH_TOTAL); header = 1; }
        if (have && acc.minute != mn) {
            dd_acc_rec(&acc, &row);
            dd_sum_row(out, &row, CH_TOTAL);
            have = 0;
        }
        if (!have) { dd_acc_reset(&acc, mn); have = 1; }
        dd_acc_add(&acc, &rec);
    }
    if (have) {
        dd_acc_rec(&acc, &row);
        dd_sum_row(out, &row, CH_TOTAL);
    }
    fclose(in);
    int bad = fflush(out) != 0 || ferror(out);
#ifndef _WIN32
    if (!bad && fsync(fileno(out)) != 0) bad = 1;   /* on the card first */
#endif
    if (fclose(out) != 0) bad = 1;
    if (bad || !header) { remove(tmp); return bad ? -1 : 0; }
#ifdef _WIN32
    remove(sum);        /* Windows rename does not replace */
#endif
    /* one rename: a power cut leaves either the old or the new summary */
    if (rename(tmp, sum) != 0) return -1;
#ifndef _WIN32
    {
        int dfd = open("logs", O_RDONLY);
        if (dfd >= 0) { fsync(dfd); close(dfd); }
    }
#endif
    return 0;
}
