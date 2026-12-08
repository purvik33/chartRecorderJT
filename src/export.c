#include "export.h"
#include "alarm.h"
#include "pdf.h"
#include "data_model.h"
#include "daydata.h"
#include "report.h"
#include "events.h"
#include "config.h"
#include "version.h"
#include "users.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <math.h>
#include <pthread.h>

#ifdef _WIN32
#include <windows.h>
#include <io.h>

int usb_find(char *out, size_t n)
{
#ifdef RECORDER_SIM
    /* PC simulator: a folder can stand in for the USB stick */
    const char *ov = getenv("PR40_USB_DIR");
    if (ov && *ov) { snprintf(out, n, "%s", ov); return 1; }
#endif
    DWORD mask = GetLogicalDrives();
    for (int i = 2; i < 26; i++) {          /* skip A: B: */
        if (!(mask & (1u << i))) continue;
        char root[8];
        snprintf(root, sizeof(root), "%c:\\", 'A' + i);
        if (GetDriveTypeA(root) == DRIVE_REMOVABLE) {
            snprintf(out, n, "%c:\\", 'A' + i);
            return 1;
        }
    }
    return 0;
}

static int file_sync(FILE *f) { return _commit(_fileno(f)); }

#else
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>

/* a path is a mount point when its device id differs from its parent's -
 * i.e. a real filesystem (a USB stick) is actually mounted there, not just
 * an empty auto-mount directory like /media/<user>. This is what stops a
 * write "succeeding" to internal storage when no USB is inserted. */
static int is_mountpoint(const char *path)
{
    struct stat s, p;
    char parent[300];
    if (stat(path, &s) != 0) return 0;
    snprintf(parent, sizeof(parent), "%s/..", path);
    if (stat(parent, &p) != 0) return 0;
    return s.st_dev != p.st_dev;
}

/* find a writable, actually-mounted removable volume under base; recurse
 * one level so /media -> /media/<user> -> /media/<user>/<label> works */
static int scan_mounts(const char *base, char *out, size_t n, int depth)
{
    DIR *d = opendir(base);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char path[300];
        snprintf(path, sizeof(path), "%s/%s", base, e->d_name);
        if (is_mountpoint(path) && access(path, W_OK) == 0) {
            snprintf(out, n, "%s/", path);
            closedir(d);
            return 1;
        }
        if (depth > 0 && scan_mounts(path, out, n, depth - 1)) {
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

int usb_find(char *out, size_t n)
{
    if (scan_mounts("/media", out, n, 1))     return 1;
    if (scan_mounts("/run/media", out, n, 1)) return 1;
    return 0;
}

static int file_sync(FILE *f) { return fsync(fileno(f)); }
#endif

/* ---- USB drive status for the screen ----
 * usb_find() walks /media and stat()s the mount point. On a stick that was
 * pulled while mounted, or one that is failing, those calls can block in
 * the kernel for tens of seconds - on the screen thread (it asked once a
 * second for the status-bar icon) that froze the display until the
 * watchdog restarted the recorder. So one background thread does the
 * probing and the screen only reads its last answer. Export workers keep
 * calling usb_find() themselves: they may wait. */
static pthread_mutex_t usbw_mx = PTHREAD_MUTEX_INITIALIZER;
static int  usbw_started, usbw_have;
static char usbw_path[128];

static void *usbw_thread(void *arg)
{
    (void)arg;
    for (;;) {
        char p[128] = "";
        int have = usb_find(p, sizeof(p));
        pthread_mutex_lock(&usbw_mx);
        usbw_have = have;
        snprintf(usbw_path, sizeof(usbw_path), "%s", p);
        pthread_mutex_unlock(&usbw_mx);
        struct timespec ts = { 1, 0 };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int usb_present(char *out, size_t n)
{
    pthread_mutex_lock(&usbw_mx);
    if (!usbw_started) {
        usbw_started = 1;
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, usbw_thread, NULL) != 0)
            usbw_started = 0;                 /* try again next call */
        pthread_attr_destroy(&at);
    }
    int have = usbw_have;
    if (out && n) snprintf(out, n, "%s", have ? usbw_path : "");
    pthread_mutex_unlock(&usbw_mx);
    return have;
}

/* ---- job state ----------------------------------------------------------
 * One export at a time, on its own thread. The exports below read the
 * progress / cancel words; only the job thread runs them. */
static volatile int job_pm;          /* progress 0..1000 */
static volatile int job_cancel;
static char job_step[48];            /* "Part 2", "Writing PDF" ... */

static pthread_mutex_t job_mx = PTHREAD_MUTEX_INITIALIZER;
static int    job_running, job_finished, job_rc, job_kind;
static time_t job_t0, job_t1;
static char   job_msg[160];

/* everything the stick may refuse shows up here: flush, ferror, fsync and
 * fclose all have to succeed before a file counts as written */
static int close_checked(FILE *f)
{
    int bad = fflush(f) != 0 || ferror(f);
    if (!bad && file_sync(f) != 0) bad = 1;
    if (fclose(f) != 0) bad = 1;
    return bad ? -1 : 0;
}

static int range_ok(time_t t0, time_t t1, char *msg, size_t msglen)
{
    if (t1 < t0) { snprintf(msg, msglen, "End is before start"); return 0; }
    if (t1 - t0 > (time_t)DD_MAX_DAYS * 86400 + 60) {
        snprintf(msg, msglen, "Range too long: %d days maximum per export",
                 DD_MAX_DAYS);
        return 0;
    }
    return 1;
}

static void range_name(char *dest, size_t n, const char *usb, const char *kind,
                       time_t t0, time_t t1, int part, const char *ext)
{
    struct tm a = loc_tm(t0), b = loc_tm(t1);
    char ps[16] = "";
    if (part > 1) snprintf(ps, sizeof(ps), "_part%d", part);
    snprintf(dest, n, "%s%s_%04d%02d%02d-%02d%02d_%04d%02d%02d-%02d%02d%s.%s",
             usb, kind,
             a.tm_year + 1900, a.tm_mon + 1, a.tm_mday, a.tm_hour, a.tm_min,
             b.tm_year + 1900, b.tm_mon + 1, b.tm_mday, b.tm_hour, b.tm_min,
             ps, ext);
}

/* the calendar days covering [t0, t1] */
static int range_days(time_t t0, time_t t1, char days[][11], int max)
{
    int nd = 0;
    struct tm tm = loc_tm(t0);
    tm.tm_hour = 12; tm.tm_min = 0; tm.tm_sec = 0; tm.tm_isdst = -1;
    for (; nd < max; tm.tm_mday++) {
        struct tm c = tm;
        time_t mid = mktime(&c);
        if (mid == (time_t)-1) break;
        dd_day_str(mid, days[nd]);
        if (dd_day_start(days[nd]) > t1) break;
        nd++;
    }
    return nd;
}

/* ---- data CSV: every stored record, in parts --------------------------- */
int export_range(time_t t0, time_t t1, char *msg, size_t msglen)
{
    if (!range_ok(t0, t1, msg, msglen)) return -1;
    char usb[128];
    if (!usb_find(usb, sizeof(usb))) {
        snprintf(msg, msglen, "USB drive not connected");
        return -1;
    }

    char days[DD_MAX_DAYS + 3][11];
    int nd = range_days(t0, t1, days, DD_MAX_DAYS + 3);
    long total = 0, done = 0;
    for (int i = 0; i < nd; i++) {
        char p[64];
        dd_raw_path(p, sizeof(p), days[i]);
        long sz = dd_file_size(p);
        if (sz > 0) total += sz;
    }

    static dd_reader_t rd;              /* job thread only */
    static char header[8192];
    char dest[300];
    FILE *out = NULL;
    int part = 0, bad = 0, stopped = 0;
    long rows = 0, prow = 0;
    header[0] = 0;

    for (int di = 0; di < nd && !bad && !stopped; di++) {
        memset(&rd, 0, sizeof(rd));
        if (!dd_open(&rd, days[di], 0)) continue;
        /* the day's header (tags at that time) */
        if (fgets(rd.line, sizeof(rd.line), rd.f) &&
            !strncmp(rd.line, "timestamp", 9)) {
            if (!header[0]) snprintf(header, sizeof(header), "%s", rd.line);
        } else {
            fseek(rd.f, 0, SEEK_SET);            /* no header: read it all */
        }
        time_t t;
        long n = 0;
        while (dd_next_line(&rd, &t)) {
            if ((++n & 1023) == 0) {
                if (job_cancel) { stopped = 1; break; }
                if (total > 0)
                    job_pm = (int)((double)(done + dd_pos(&rd)) * 1000.0 / total);
            }
            if (t < t0 || t > t1) continue;
            if (!out || prow >= EXPORT_PART_ROWS) {
                if (out && close_checked(out) != 0) { out = NULL; bad = 1; break; }
                part++;
                range_name(dest, sizeof(dest), usb, "data", t0, t1, part, "csv");
                out = fopen(dest, "w");
                if (!out) { bad = 1; break; }
                setvbuf(out, NULL, _IOFBF, 65536);
                if (header[0]) fputs(header, out);
                prow = 0;
                snprintf(job_step, sizeof(job_step), "part %d", part);
            }
            if (fputs(rd.line, out) < 0) { bad = 1; break; }
            rows++; prow++;
        }
        done += rd.size;
        dd_close(&rd);
    }
    if (out && close_checked(out) != 0) bad = 1;

    if (bad || stopped) {
        /* never leave a half-written export behind */
        for (int p = 1; p <= part; p++) {
            range_name(dest, sizeof(dest), usb, "data", t0, t1, p, "csv");
            remove(dest);
        }
        snprintf(msg, msglen, stopped ? "Export cancelled - nothing written"
                 : "Write to USB failed (drive full or removed) - export deleted");
        return -1;
    }
    if (rows == 0) {
        snprintf(msg, msglen, "No data in the selected period");
        return 0;
    }
    if (part > 1)
        snprintf(msg, msglen, "Exported %ld records to USB (%d files)", rows, part);
    else
        snprintf(msg, msglen, "Exported %ld records to USB", rows);
    return rows > 0x7fffffffL ? 0x7fffffff : (int)rows;
}

int export_events_range(time_t t0, time_t t1, char *msg, size_t msglen)
{
    if (!range_ok(t0, t1, msg, msglen)) return -1;
    char usb[128];
    if (!usb_find(usb, sizeof(usb))) {
        snprintf(msg, msglen, "USB drive not connected");
        return -1;
    }
    char dest[300];
    range_name(dest, sizeof(dest), usb, "events", t0, t1, 1, "csv");
    FILE *out = fopen(dest, "w");
    if (!out) { snprintf(msg, msglen, "Cannot write to USB drive"); return -1; }

    char days[DD_MAX_DAYS + 3][11];
    int nd = range_days(t0, t1, days, DD_MAX_DAYS + 3);
    int rows = 0, header_done = 0, bad = 0;
    static char line[4096];   /* one export job at a time; an event row with
                                 a long description + hash exceeds 300 */

    for (int di = 0; di < nd && !bad; di++) {
        if (job_cancel) break;
        job_pm = di * 1000 / (nd ? nd : 1);
        char path[64];
        snprintf(path, sizeof(path), "logs/events-%s.csv", days[di]);
        FILE *in = fopen(path, "r");
        if (!in) continue;
        while (fgets(line, sizeof(line), in)) {
            if (!strncmp(line, "timestamp", 9)) {
                if (!header_done) { fputs(line, out); header_done = 1; }
                continue;
            }
            int Y, M, D, h, m, s;
            if (sscanf(line, "%4d-%2d-%2d %2d:%2d:%2d", &Y, &M, &D, &h, &m, &s) != 6)
                continue;
            struct tm tm;
            memset(&tm, 0, sizeof(tm));
            tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D;
            tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = s; tm.tm_isdst = -1;
            time_t t = mktime(&tm);
            if (t >= t0 && t <= t1) {
                if (fputs(line, out) < 0) { bad = 1; break; }
                rows++;
            }
        }
        fclose(in);
    }
    if (close_checked(out) != 0) bad = 1;
    if (bad || job_cancel) {
        remove(dest);
        snprintf(msg, msglen, job_cancel ? "Export cancelled - nothing written"
                 : "Write to USB failed (drive full or removed) - export deleted");
        return -1;
    }
    if (rows == 0) {
        remove(dest);
        snprintf(msg, msglen, "No events in the selected period");
        return 0;
    }
    snprintf(msg, msglen, "Exported %d events to USB", rows);
    return rows;
}

#define EXP_ALARM_MAX 2000

int export_alarms_range(time_t t0, time_t t1, char *msg, size_t msglen)
{
    if (!range_ok(t0, t1, msg, msglen)) return -1;
    char usb[128];
    if (!usb_find(usb, sizeof(usb))) {
        snprintf(msg, msglen, "USB drive not connected");
        return -1;
    }
    alarm_rec_t *recs = (alarm_rec_t *)malloc(EXP_ALARM_MAX * sizeof(alarm_rec_t));
    if (!recs) { snprintf(msg, msglen, "Out of memory"); return -1; }

    int n = alarm_records_load(t0, t1, recs, EXP_ALARM_MAX);
    if (n == 0) {
        free(recs);
        snprintf(msg, msglen, "No alarms in the selected period");
        return 0;
    }
    char dest[300];
    range_name(dest, sizeof(dest), usb, "alarms", t0, t1, 1, "csv");
    FILE *out = fopen(dest, "w");
    if (!out) { free(recs); snprintf(msg, msglen, "Cannot write to USB drive"); return -1; }

    fprintf(out, "channel,tag,type,value,generated,acknowledged,resolved\n");
    for (int i = 0; i < n; i++) {
        alarm_rec_t *r = &recs[i];
        fprintf(out, "%s,%s,%s,%.3f,%s,%s,%s\n",
                r->ch, r->tag, r->type, (double)r->value,
                r->set_ts,
                r->ack_ts[0] ? r->ack_ts : "-",
                r->clr_ts[0] ? r->clr_ts : "ACTIVE");
    }
    free(recs);
    if (close_checked(out) != 0) {
        remove(dest);
        snprintf(msg, msglen, "Write to USB failed (drive full or removed) - export deleted");
        return -1;
    }
    if (n == EXP_ALARM_MAX)
        snprintf(msg, msglen, "Exported the newest %d alarms to USB", n);
    else
        snprintf(msg, msglen, "Exported %d alarms to USB", n);
    return n;
}

/* ---- PDF report (same content as the web dashboard export) ------------- */

static const int rc_pal[8][3] = {
    { 93,202,165},{133,183,235},{240,153,123},{237,147,177},
    {250,199,117},{175,169,236},{151,196, 89},{240,149,149}
};

/* The e-signature belongs to the user who STARTED the report. The PDF is
 * built in the background; by the time the signature block is drawn that
 * user may have left the Menu (signed out) or someone else may have signed
 * in - so it is captured when the job starts. */
static char sig_name[40];
static int  sig_role = -1, sig_have;

static void sig_capture(void)
{
    sig_have = 0;
    if (cfr_on() && g_cfg.esign_enable && cfr_logged_idx() >= 0) {
        snprintf(sig_name, sizeof(sig_name), "%s", cfr_user_name());
        sig_role = cfr_role();
        sig_have = 1;
    }
}

static void rc_fmt(float v, int dec, char *out, int n)
{
    if (dec < 0) dec = 0;
    if (dec > 4) dec = 4;
    snprintf(out, n, "%.*f", dec, disp_fix(v, dec));
}
static float rc_inforow(pdf_t *pd, float x0, float x1, float y,
                        const char *k1, const char *v1,
                        const char *k2, const char *v2)
{
    pdf_text(pd, x0, y + 11, 9, 0, 110, 110, 110, k1);
    pdf_text(pd, x0 + 78, y + 11, 9, 0, 20, 20, 20, v1);
    if (k2) {
        pdf_text(pd, x0 + 260, y + 11, 9, 0, 110, 110, 110, k2);
        pdf_text(pd, x0 + 335, y + 11, 9, 0, 20, 20, 20, v2);
    }
    pdf_line(pd, x0, y + 16, x1, y + 16, 0.4f, 210);
    return y + 18;
}

int export_report_pdf(time_t t0, time_t t1, char *msg, size_t msglen)
{
    if (!range_ok(t0, t1, msg, msglen)) return -1;
    char usb[128];
    if (!usb_find(usb, sizeof(usb))) {
        snprintf(msg, msglen, "No USB drive found"); return -1;
    }

    /* reading the data is ~90 % of the work (export_job_poll scales it) */
    snprintf(job_step, sizeof(job_step), "reading data");
    report_t *R = report_build(t0, t1, &job_pm, &job_cancel, msg, msglen);
    if (!R) return -1;
    if (R->records == 0) { report_free(R); return 0; }
    job_pm = 900;
    snprintf(job_step, sizeof(job_step), "writing PDF");

    pdf_t *pd = pdf_new();
    if (!pd) { report_free(R); snprintf(msg, msglen, "Out of memory"); return -1; }

    const int nch = R->nch;
    const float PW = 595, PH = 842, M = 40;
    const float LW = 842, LH = 595;

    time_t now = time(NULL); struct tm nt = loc_tm(now);
    char rid[40];
    snprintf(rid, sizeof(rid), "PR40-%04d%02d%02d-%02d%02d%02d",
             nt.tm_year + 1900, nt.tm_mon + 1, nt.tm_mday,
             nt.tm_hour, nt.tm_min, nt.tm_sec);
    struct tm a = loc_tm(t0), b = loc_tm(t1);
    char per[80], gen[40], sbuf[24], dbuf[16], ivb[16], ivs[48];
    snprintf(per, sizeof(per),
             "%04d-%02d-%02d %02d:%02d  to  %04d-%02d-%02d %02d:%02d",
             a.tm_year + 1900, a.tm_mon + 1, a.tm_mday, a.tm_hour, a.tm_min,
             b.tm_year + 1900, b.tm_mon + 1, b.tm_mday, b.tm_hour, b.tm_min);
    snprintf(gen, sizeof(gen), "%04d-%02d-%02d %02d:%02d:%02d",
             nt.tm_year + 1900, nt.tm_mon + 1, nt.tm_mday,
             nt.tm_hour, nt.tm_min, nt.tm_sec);
    snprintf(sbuf, sizeof(sbuf), "%ld", R->records);
    snprintf(dbuf, sizeof(dbuf), "%d", R->days);
    report_iv_text(R->interval, ivb, sizeof(ivb));
    if (R->aggregated) snprintf(ivs, sizeof(ivs), "%s averages", ivb);
    else               snprintf(ivs, sizeof(ivs), "every record");
    const char *brand = g_cfg.brand[0] ? g_cfg.brand : "JETPACE Technologies";
    const char *model = g_cfg.model[0] ? g_cfg.model : "PR-40 Paperless Recorder";

    /* ---------- page 1: letterhead + info + summary (portrait) ---------- */
    pdf_page(pd, PW, PH);
    pdf_fill(pd, M, M, 40, 40, 13, 27, 42);
    { float wl[10] = { M+7,M+30, M+16,M+20, M+22,M+25, M+30,M+12, M+37,M+21 };
      pdf_polyline(pd, wl, 5, 2.2f, 79, 195, 247); }
    pdf_text(pd, M + 52, M + 16, 15, 1, 13, 27, 42, brand);
    pdf_text(pd, M + 52, M + 32, 9, 0, 100, 100, 100, model);
    pdf_text_right(pd, PW - M, M + 14, 15, 1, 42, 122, 176, "DATA REPORT");
    pdf_fill(pd, M, M + 46, PW - 2 * M, 1.5f, 13, 27, 42);

    float y = M + 62;
    pdf_text(pd, M, y, 12, 1, 13, 27, 42, "Report information"); y += 16;
    y = rc_inforow(pd, M, PW - M, y, "Report ID", rid, "Firmware", "v" FW_VERSION);
    y = rc_inforow(pd, M, PW - M, y, "Instrument", model, "Records", sbuf);
    y = rc_inforow(pd, M, PW - M, y, "Generated", gen, "Days", dbuf);
    y = rc_inforow(pd, M, PW - M, y, "Period", per, NULL, NULL);
    y = rc_inforow(pd, M, PW - M, y, "Readings", ivs, NULL, NULL);

    y += 18;
    pdf_text(pd, M, y, 12, 1, 13, 27, 42, "Summary (all stored records)"); y += 14;
    pdf_fill(pd, M, y, PW - 2 * M, 16, 238, 243, 247);
    pdf_text(pd, M + 2, y + 11, 8, 1, 13, 27, 42, "Ch");
    pdf_text(pd, M + 40, y + 11, 8, 1, 13, 27, 42, "Tag");
    pdf_text(pd, M + 150, y + 11, 8, 1, 13, 27, 42, "Unit");
    pdf_text_right(pd, M + 300, y + 11, 8, 1, 13, 27, 42, "Min");
    pdf_text_right(pd, M + 370, y + 11, 8, 1, 13, 27, 42, "Max");
    pdf_text_right(pd, M + 440, y + 11, 8, 1, 13, 27, 42, "Avg");
    pdf_text_right(pd, PW - M, y + 11, 8, 1, 13, 27, 42, "Samples");
    y += 16;
    for (int i = 0; i < nch; i++) {
        if (y > PH - M - 20) {                 /* 40 channels: continue */
            pdf_page(pd, PW, PH);
            y = M;
        }
        char cb[16]; snprintf(cb, sizeof(cb), "CH%d", i + 1);
        pdf_text(pd, M + 2, y + 11, 8, 0, 60, 60, 60, cb);
        pdf_text(pd, M + 40, y + 11, 8, 0, 20, 20, 20, R->tag[i]);
        pdf_text(pd, M + 150, y + 11, 8, 0, 120, 120, 120, R->unit[i]);
        if (R->cnt[i] > 0) {
            char mn[24], mx[24], av[24], sm[16];
            rc_fmt(R->mn[i], R->dec[i], mn, sizeof(mn));
            rc_fmt(R->mx[i], R->dec[i], mx, sizeof(mx));
            rc_fmt((float)(R->sum[i] / (double)R->cnt[i]), R->dec[i], av, sizeof(av));
            snprintf(sm, sizeof(sm), "%ld", R->cnt[i]);
            pdf_text_right(pd, M + 300, y + 11, 8, 0, 20, 20, 20, mn);
            pdf_text_right(pd, M + 370, y + 11, 8, 0, 20, 20, 20, mx);
            pdf_text_right(pd, M + 440, y + 11, 8, 0, 20, 20, 20, av);
            pdf_text_right(pd, PW - M, y + 11, 8, 0, 20, 20, 20, sm);
        } else {
            pdf_text_right(pd, PW - M, y + 11, 8, 0, 150, 150, 150, "no data");
        }
        pdf_line(pd, M, y + 16, PW - M, y + 16, 0.3f, 220);
        y += 16;
    }

    /* ---------- trend page (landscape): min/max envelope per column ---- */
    pdf_page(pd, LW, LH);
    pdf_text(pd, M, M + 12, 13, 1, 13, 27, 42,
             "Trend  (normalized to each channel's range)");
    float cx0 = M + 34, cy0 = M + 24, cw = LW - M - cx0, chh = LH - M - 60 - cy0;
    pdf_rect(pd, cx0, cy0, cw, chh, 0.8f, 150);
    for (int k = 0; k <= 5; k++) {
        float yy = cy0 + chh * k / 5.0f;
        if (k > 0 && k < 5) pdf_line(pd, cx0, yy, cx0 + cw, yy, 0.4f, 225);
        char pc[8]; snprintf(pc, sizeof(pc), "%d%%", 100 - 20 * k);
        pdf_text_right(pd, cx0 - 4, yy + 3, 8, 0, 120, 120, 120, pc);
    }
    {
        static float pts[RPT_COLS * 4];
        for (int i = 0; i < nch; i++) {
            float span = R->hi[i] - R->lo[i];
            int m = 0;
            for (int k = 0; k <= RPT_COLS; k++) {
                int ok = k < RPT_COLS && R->cok[k][i];
                if (!ok) {                       /* a gap ends the segment */
                    if (m >= 2)
                        pdf_polyline(pd, pts, m, 0.9f, rc_pal[i%8][0],
                                     rc_pal[i%8][1], rc_pal[i%8][2]);
                    m = 0;
                    continue;
                }
                float x = cx0 + cw * (k + 0.5f) / RPT_COLS;
                float f1 = (R->cmn[k][i] - R->lo[i]) / span;
                float f2 = (R->cmx[k][i] - R->lo[i]) / span;
                f1 = f1 < 0 ? 0 : f1 > 1 ? 1 : f1;
                f2 = f2 < 0 ? 0 : f2 > 1 ? 1 : f2;
                pts[2 * m] = x; pts[2 * m + 1] = cy0 + chh * (1.0f - f1); m++;
                if (f2 != f1) {
                    pts[2 * m] = x; pts[2 * m + 1] = cy0 + chh * (1.0f - f2); m++;
                }
            }
        }
    }
    for (int k = 0; k <= 6; k++) {
        float fr = k / 6.0f; time_t tt = t0 + (time_t)(fr * (double)(t1 - t0));
        struct tm xt = loc_tm(tt); char xl[48];
        snprintf(xl, sizeof(xl), "%02d-%02d %02d:%02d",
                 xt.tm_mon + 1, xt.tm_mday, xt.tm_hour, xt.tm_min);
        pdf_text(pd, cx0 + cw * fr - 24, cy0 + chh + 14, 7.5f, 0,
                 120, 120, 120, xl);
    }
    {
        float lx = M, ly = cy0 + chh + 34;
        for (int i = 0; i < nch; i++) {
            char lg[32]; snprintf(lg, sizeof(lg), "CH%d %s", i + 1, R->tag[i]);
            pdf_fill(pd, lx, ly - 8, 9, 9,
                     rc_pal[i%8][0], rc_pal[i%8][1], rc_pal[i%8][2]);
            pdf_text(pd, lx + 12, ly, 7.5f, 0, 40, 40, 40, lg);
            lx += 12 + pdf_str_w(7.5f, 0, lg) + 16;
            if (lx > LW - 130) { lx = M; ly += 13; }
        }
    }

    /* ---------- readings pages (landscape), per day, channel blocks ---- */
    const int BLK = 20;                          /* channels per table */
    const int ROWS_PP = 36;
    const float timeW = 66;
    int r0 = 0;
    while (r0 < R->nrows) {
        if (job_cancel) break;
        /* rows of one calendar day */
        char dstr[11];
        dd_day_str(R->rows[r0].t, dstr);
        int r1 = r0;
        while (r1 < R->nrows) {
            char d2[11];
            dd_day_str(R->rows[r1].t, d2);
            if (strcmp(d2, dstr)) break;
            r1++;
        }
        long drec = 0;
        for (int k = r0; k < r1; k++) drec += R->rows[k].records;

        for (int c0 = 0; c0 < nch; c0 += BLK) {
            int c1 = c0 + BLK < nch ? c0 + BLK : nch, bn = c1 - c0;
            float colw = (LW - 2 * M - timeW) / (float)bn;
            if (colw > 60) colw = 60;
            float tblw = timeW + colw * bn;
            float fs = colw < 34 ? 6.5f : 7.5f;
            int rowc = ROWS_PP;
            float ry = 0;
            for (int k = r0; k < r1; k++) {
                if (rowc >= ROWS_PP) {
                    pdf_page(pd, LW, LH);
                    rowc = 0;
                    pdf_text(pd, M, M + 12, 12, 1, 13, 27, 42, dstr);
                    char sub[96];
                    if (nch > BLK)
                        snprintf(sub, sizeof(sub), "%ld records - %s - CH%d to CH%d",
                                 drec, ivs, c0 + 1, c1);
                    else
                        snprintf(sub, sizeof(sub), "%ld records - %s", drec, ivs);
                    pdf_text(pd, M + 80, M + 12, 9, 0, 120, 120, 120, sub);
                    ry = M + 24;
                    pdf_fill(pd, M, ry, tblw, 14, 238, 243, 247);
                    pdf_text(pd, M + 2, ry + 10, fs, 1, 13, 27, 42, "Time");
                    for (int i = c0; i < c1; i++) {
                        char h[16]; snprintf(h, sizeof(h), "CH%d", i + 1);
                        pdf_text_right(pd, M + timeW + colw * (i - c0 + 1) - 2,
                                       ry + 10, fs, 1, 13, 27, 42, h);
                    }
                    ry += 14;
                }
                const rpt_row_t *w = &R->rows[k];
                struct tm rt = loc_tm(w->t); char tbuf[12];
                snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d",
                         rt.tm_hour, rt.tm_min, rt.tm_sec);
                pdf_text(pd, M + 2, ry + 10, fs, 0, 60, 60, 60, tbuf);
                for (int i = c0; i < c1; i++) {
                    char cell[24];
                    if (dd_st_valid(w->st[i])) rc_fmt(w->v[i], R->dec[i], cell, sizeof(cell));
                    else snprintf(cell, sizeof(cell), "%s", w->st[i]);
                    pdf_text_right(pd, M + timeW + colw * (i - c0 + 1) - 2,
                                   ry + 10, fs, 0, 30, 30, 30, cell);
                }
                pdf_line(pd, M, ry + 13, M + tblw, ry + 13, 0.25f, 225);
                ry += 13; rowc++;
            }
        }
        r0 = r1;
    }

    /* ---------- signature / approval page (portrait) ---------- */
    pdf_page(pd, PW, PH);
    pdf_text(pd, M, M + 16, 14, 1, 13, 27, 42,
             "Report approval & electronic signature");
    float sy = M + 34;
    pdf_fill(pd, M, sy, PW - 2 * M, 20, 13, 27, 42);
    pdf_text(pd, M + 6, sy + 13, 9, 1, 255, 255, 255, "Action / Meaning");
    pdf_text(pd, M + 140, sy + 13, 9, 1, 255, 255, 255, "Printed name & role");
    pdf_text(pd, M + 320, sy + 13, 9, 1, 255, 255, 255, "Signature");
    pdf_text(pd, M + 440, sy + 13, 9, 1, 255, 255, 255, "Date & time");
    sy += 20;
    /* in 21 CFR mode the logged-in operator's electronic signature (User
     * ID authenticated at login) is executed onto the "Prepared" row */
    const char *signer = NULL, *srole = "";
    if (!job_running) sig_capture();     /* called directly, not as a job */
    if (sig_have) {
        static const char *rt[] = { "Operator","Supervisor","Admin","Super admin" };
        int r = sig_role;
        signer = sig_name;
        srole  = (r >= 0 && r <= 3) ? rt[r] : "";
    }
    const char *acts[3] = { "Prepared / Author", "Reviewed", "Approved" };
    for (int i = 0; i < 3; i++) {
        pdf_rect(pd, M, sy, PW - 2 * M, 50, 0.6f, 150);
        pdf_line(pd, M + 130, sy, M + 130, sy + 50, 0.6f, 150);
        pdf_line(pd, M + 310, sy, M + 310, sy + 50, 0.6f, 150);
        pdf_line(pd, M + 430, sy, M + 430, sy + 50, 0.6f, 150);
        pdf_text(pd, M + 6, sy + 28, 9, 1, 13, 27, 42, acts[i]);
        if (i == 0 && signer) {
            pdf_text(pd, M + 136, sy + 22, 9, 0, 20, 20, 20, signer);
            pdf_text(pd, M + 136, sy + 37, 8, 0, 120, 120, 120, srole);
            pdf_text(pd, M + 316, sy + 28, 9, 1, 40, 120, 60, "[Electronically signed]");
            pdf_text(pd, M + 436, sy + 28, 8, 0, 20, 20, 20, gen);
        }
        sy += 50;
    }
    sy += 18;
    const char *stmt[] = {
      "21 CFR Part 11 Sec. 11.50 - Signature manifestations. Each signature above must record the",
      "signer's printed name, the date and time the signature was executed, and the meaning associated",
      "with the signature (authorship, review, or approval). This document is a controlled printout of",
      "electronic records stored on the recorder; the source records are attributable and time-stamped",
      "at acquisition. Any alteration of this printout voids its validity."
    };
    for (int i = 0; i < 5; i++) { pdf_text(pd, M, sy, 8.5f, 0, 70, 70, 70, stmt[i]); sy += 13; }
    if (R->aggregated) {
        char an[160];
        snprintf(an, sizeof(an), "Reading tables show %s of the stored records; the summary "
                 "statistics and the trend cover every record.", ivs);
        sy += 4; pdf_text(pd, M, sy, 8.5f, 0, 70, 70, 70, an); sy += 13;
    }
    if (signer) {
        char es[140];
        snprintf(es, sizeof(es), "Prepared row electronically signed by %s (%s),"
                 " authenticated at login per 21 CFR 11.200; logged in the audit"
                 " trail.", signer, srole);
        sy += 4; pdf_text(pd, M, sy, 8.5f, 0, 40, 120, 60, es); sy += 13;
    }
    { char idl[128]; snprintf(idl, sizeof(idl), "Report ID: %s     Generated: %s", rid, gen);
      pdf_text(pd, M, sy + 8, 8, 0, 150, 150, 150, idl); }

    long total = R->records;
    int days = R->days;
    report_free(R);
    if (job_cancel) {
        pdf_free(pd);
        snprintf(msg, msglen, "Export cancelled - nothing written");
        return -1;
    }

    /* ---------- save to USB ---------- */
    job_pm = 950;
    char dest[300];
    range_name(dest, sizeof(dest), usb, "report", t0, t1, 1, "pdf");
    int rc = pdf_save(pd, dest);
    pdf_free(pd);
    if (rc != 0) {
        remove(dest);
        snprintf(msg, msglen, "Cannot write PDF to USB (drive full or removed)");
        return -1;
    }
    snprintf(msg, msglen, "Report saved to USB: %ld records, %d day(s)", total, days);
    return total > 0x7fffffffL ? 0x7fffffff : (int)total;
}

/* ---- background job ------------------------------------------------------ */

static void *job_thread(void *arg)
{
    (void)arg;
    char msg[160];
    int kind;
    time_t t0, t1;
    pthread_mutex_lock(&job_mx);
    kind = job_kind; t0 = job_t0; t1 = job_t1;
    pthread_mutex_unlock(&job_mx);

    int rc;
    switch (kind) {
    case EXPORT_ALARMS: rc = export_alarms_range(t0, t1, msg, sizeof(msg)); break;
    case EXPORT_EVENTS: rc = export_events_range(t0, t1, msg, sizeof(msg)); break;
    case EXPORT_PDF:    rc = export_report_pdf(t0, t1, msg, sizeof(msg));   break;
    default:            rc = export_range(t0, t1, msg, sizeof(msg));        break;
    }
    if (rc > 0)
        event_log("EXPORT", "%s%s", kind == EXPORT_PDF ? "PDF report - " : "", msg);

    pthread_mutex_lock(&job_mx);
    snprintf(job_msg, sizeof(job_msg), "%s", msg);
    job_rc = rc;
    job_running = 0;
    job_finished = 1;
    pthread_mutex_unlock(&job_mx);
    return NULL;
}

int export_job_start(int kind, time_t t0, time_t t1, char *msg, size_t msglen)
{
    if (!range_ok(t0, t1, msg, msglen)) return -1;
    char usb[128];
    /* called from the screen: the cached status only (the worker probes
     * the drive itself and reports if it has gone) */
    if (!usb_present(usb, sizeof(usb))) {
        snprintf(msg, msglen, "USB drive not connected");
        return -1;
    }
    pthread_mutex_lock(&job_mx);
    if (job_running) {
        pthread_mutex_unlock(&job_mx);
        snprintf(msg, msglen, "An export is already running");
        return -1;
    }
    job_running = 1;
    job_finished = 0;
    job_kind = kind; job_t0 = t0; job_t1 = t1;
    job_pm = 0; job_cancel = 0; job_step[0] = 0;
    if (kind == EXPORT_PDF) sig_capture();
    pthread_mutex_unlock(&job_mx);

    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int e = pthread_create(&th, &at, job_thread, NULL);
    pthread_attr_destroy(&at);
    if (e != 0) {
        pthread_mutex_lock(&job_mx);
        job_running = 0;
        pthread_mutex_unlock(&job_mx);
        snprintf(msg, msglen, "Cannot start the export");
        return -1;
    }
    snprintf(msg, msglen, "Export started");
    return 0;
}

int export_job_poll(int *permille, char *msg, size_t msglen, int *rc)
{
    int st = 0;
    pthread_mutex_lock(&job_mx);
    if (job_running) {
        st = 1;
        int pm = job_pm;
        if (job_kind == EXPORT_PDF && !strcmp(job_step, "reading data"))
            pm = pm * 9 / 10;
        if (pm < 0) pm = 0;
        if (pm > 1000) pm = 1000;
        if (permille) *permille = pm;
        snprintf(msg, msglen, "%s %d%%%s%s%s",
                 job_kind == EXPORT_PDF ? "Building PDF report..." : "Exporting...",
                 pm / 10, job_step[0] ? " (" : "", job_step,
                 job_step[0] ? ")" : "");
        if (job_cancel) snprintf(msg, msglen, "Cancelling...");
    } else if (job_finished) {
        st = 2;
        job_finished = 0;
        snprintf(msg, msglen, "%s", job_msg);
        if (rc) *rc = job_rc;
        if (permille) *permille = 1000;
    }
    pthread_mutex_unlock(&job_mx);
    return st;
}

void export_job_cancel(void) { job_cancel = 1; }

int export_job_busy(void)
{
    pthread_mutex_lock(&job_mx);
    int b = job_running;
    pthread_mutex_unlock(&job_mx);
    return b;
}
