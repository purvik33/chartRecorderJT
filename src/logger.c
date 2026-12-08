#include "logger.h"
#include "config.h"
#include "data_model.h"
#include "events.h"
#include "daydata.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

/* Log retention is set by g_cfg.retention_days (0 = keep until the
 * disk-full safety net reclaims space). */

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
static void msleep(int ms) { Sleep(ms); }
static void make_dir(const char *p) { _mkdir(p); }
#else
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <fcntl.h>
static void msleep(int ms) { usleep(ms * 1000); }
static void make_dir(const char *p) { mkdir(p, 0755); }
#endif

/* ---- storage health -------------------------------------------------- */
static volatile int store_bad[STORE_CLASSES];
static volatile int clk_suspect;

static const char *store_name[STORE_CLASSES] = {
    "process data", "alarm records", "audit trail"
};

void storage_note(int cls, int ok)
{
    if (cls < 0 || cls >= STORE_CLASSES) return;
    int was = store_bad[cls];
    store_bad[cls] = !ok;
    /* the audit trail cannot report its own failure into itself */
    if (cls == STORE_EVENT || was == !ok) return;
    if (!ok) event_log("SYSTEM", "STORAGE FAULT: %s could not be written",
                       store_name[cls]);
    else     event_log("SYSTEM", "Storage writing again: %s", store_name[cls]);
}

int storage_fault(void)
{
    for (int i = 0; i < STORE_CLASSES; i++)
        if (store_bad[i]) return 1;
    return 0;
}

int clock_suspect(void) { return clk_suspect; }

/* Force a file's buffered data all the way onto the storage medium, so a
 * power cut can lose at most the row being written now - never a previously
 * stored row and never the filesystem structure itself. 0 = on the medium. */
static int file_durable(FILE *f)
{
    int bad = fflush(f) != 0 || ferror(f);
#ifdef _WIN32
    _commit(_fileno(f));
#else
    if (fsync(fileno(f)) != 0) bad = 1;
#endif
    return bad ? -1 : 0;
}

/* fsync the directory too, so a freshly created day file's directory entry
 * survives a power cut (on ext4 a new file can otherwise vanish). */
static void dir_durable(const char *dir)
{
#ifdef _WIN32
    (void)dir;
#else
    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fd >= 0) { fsync(fd); close(fd); }
#endif
}

/* Portable localtime_r: the plain localtime() returns a pointer into a
 * shared static buffer, so a concurrent localtime() call in another
 * thread clobbers it. Always decode into a caller-owned struct tm. */
static struct tm *loc_time(const time_t *t, struct tm *out)
{
#ifdef _WIN32
    localtime_s(out, t);
    return out;
#else
    return localtime_r(t, out);
#endif
}

static const char *status_txt(ch_status_t s)
{
    switch (s) {
    case CH_ALM_HI: return "HI";
    case CH_ALM_LO: return "LO";
    case CH_SKIP:   return "SKIP";
    case CH_UNDER:  return "UNDER";
    case CH_OVER:   return "OVER";
    case CH_OPEN:   return "OPEN";
    case CH_COMM:   return "COMM";
    default:        return "OK";
    }
}

/* ---- record file + one-minute summary ------------------------------------
 * The day's record file stays open between rows (opening, probing and
 * closing it every second at a 1 s interval was most of the work). Each row
 * is flushed to the OS at once; it is forced onto the card (fsync) with
 * every row at intervals of 5 s and longer, and at least every 5 s at
 * faster intervals - a power cut costs at most the last few seconds, and the
 * SD card is not hammered with a sync every second.
 *
 * Every stored row also goes into the minute summary (daydata.h) that the
 * charts and long reports read instead of 86,400 rows a day. */
static pthread_mutex_t lg_mx = PTHREAD_MUTEX_INITIALIZER;
static FILE    *raw_f;
static char     raw_path[64];
static time_t   raw_synced;
static dd_acc_t sum_acc;
static int      sum_have;
static char     sum_tags[CH_TOTAL][12];

/* open for append; a power cut mid-row leaves no newline, so start a fresh
 * line. *is_new: the file is new (or empty) and needs its header. */
static FILE *open_append(const char *path, int *is_new)
{
    FILE *f = fopen(path, "rb");
    int torn = 0;
    long sz = 0;
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
        if (sz > 0 && fseek(f, -1, SEEK_END) == 0) {
            int c = fgetc(f);
            torn = (c != EOF && c != '\n');
        }
        fclose(f);
    }
    *is_new = (sz <= 0);
    f = fopen(path, "a");
    if (f && torn) fputc('\n', f);
    return f;
}

static int sum_gap;   /* a minute could not be added: rebuild before the next */

static void sum_flush(void)
{
    if (!sum_have) return;
    sum_have = 0;
    dd_rec_t row;
    dd_acc_rec(&sum_acc, &row);
    char day[11], path[64];
    dd_day_str(row.t, day);
    dd_sum_path(path, sizeof(path), day);
    if (sum_gap) {
        /* derived data: the record file is the record - rebuild the day's
         * summary from it up to this minute so the missed minutes return */
        if (dd_sum_rebuild(day, sum_acc.minute) == 0) sum_gap = 0;
    }
    int is_new;
    FILE *f = open_append(path, &is_new);
    if (!f) { sum_gap = 1; return; }
    if (is_new) dd_sum_header(f, (const char (*)[12])sum_tags, CH_TOTAL);
    dd_sum_row(f, &row, CH_TOTAL);
    file_durable(f);
    fclose(f);
    if (is_new) dir_durable("logs");
}

/* 0 = the row is stored */
static int write_sample(time_t when, int iv)
{
    struct tm tmv;
    struct tm *tm = loc_time(&when, &tmv);

    char path[64];
    snprintf(path, sizeof(path), "logs/%04d-%02d-%02d.csv",
             tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday);

    float  val[CH_TOTAL];
    ch_status_t st[CH_TOTAL];
    char   tags[CH_TOTAL][12];

    data_lock();
    for (int i = 0; i < CH_TOTAL; i++) {
        val[i] = g_ch[i].value;
        st[i]  = g_ch[i].status;
        memcpy(tags[i], g_ch[i].tag, sizeof(tags[i]));
        tags[i][sizeof(tags[i]) - 1] = 0;
        for (char *p = tags[i]; *p; p++)          /* keep the CSV columns */
            if (*p == ',' || (unsigned char)*p < 0x20) *p = ' ';
    }
    data_unlock();

    if (raw_f && strcmp(path, raw_path) != 0) {   /* a new day */
        file_durable(raw_f);
        fclose(raw_f);
        raw_f = NULL;
    }
    int is_new = 0;
    if (!raw_f) {
        raw_f = open_append(path, &is_new);
        if (!raw_f) return -1;
        snprintf(raw_path, sizeof(raw_path), "%s", path);
        raw_synced = 0;
        if (is_new) {
            fprintf(raw_f, "timestamp");
            for (int i = 0; i < CH_TOTAL; i++)
                fprintf(raw_f, ",%s,%s_st", tags[i], tags[i]);
            fprintf(raw_f, "\n");
        }
    }

    fprintf(raw_f, "%04d-%02d-%02d %02d:%02d:%02d",
            tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
            tm->tm_hour, tm->tm_min, tm->tm_sec);
    for (int i = 0; i < CH_TOTAL; i++)
        fprintf(raw_f, ",%.3f,%s", (double)val[i], status_txt(st[i]));
    fprintf(raw_f, "\n");

    int r;
    if (iv >= 5 || is_new || when - raw_synced >= 5) {
        r = file_durable(raw_f);              /* onto the card */
        raw_synced = when;
    } else {
        r = (fflush(raw_f) != 0 || ferror(raw_f)) ? -1 : 0;
    }
    if (is_new) dir_durable("logs");      /* make the new file's dirent durable */
    if (r != 0) {                          /* reopen (and re-probe) next time */
        fclose(raw_f);
        raw_f = NULL;
        return -1;
    }

    /* the stored row into the minute summary */
    dd_rec_t rec;
    rec.t = when;
    rec.records = 1;
    for (int i = 0; i < CH_TOTAL; i++) {
        rec.avg[i] = rec.mn[i] = rec.mx[i] = val[i];
        snprintf(rec.st[i], sizeof(rec.st[i]), "%s", status_txt(st[i]));
        rec.n[i] = dd_st_valid(rec.st[i]);
    }
    time_t minute = when - tm->tm_sec;
    if (sum_have && sum_acc.minute != minute) sum_flush();
    if (!sum_have) {
        dd_acc_reset(&sum_acc, minute);
        sum_have = 1;
    }
    dd_acc_add(&sum_acc, &rec);
    memcpy(sum_tags, tags, sizeof(sum_tags));
    return 0;
}

/* process exit (service stop): store the minute in progress and close */
static void logger_atexit(void)
{
    pthread_mutex_lock(&lg_mx);       /* stays held: nothing is written after */
    sum_flush();
    if (raw_f) {
        file_durable(raw_f);
        fclose(raw_f);
        raw_f = NULL;
    }
}

/* Time of the newest stored sample (0 if none): the last row of the newest
 * day file. Used at start to detect a clock that went backwards - the Pi has
 * no battery clock, so after a power cut with no time server it may start at
 * an old date and every new record would be stamped wrong. */
#ifndef _WIN32
static time_t file_last_stamp(const char *path);
static time_t newest_sample_time(void)
{
    DIR *dp = opendir("logs");
    if (!dp) return 0;
    char best[15] = "";
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
        const char *n = e->d_name;
        int y, m, d;
        if (strlen(n) != 14 || strcmp(n + 10, ".csv")) continue;
        if (sscanf(n, "%4d-%2d-%2d", &y, &m, &d) != 3) continue;
        if (strcmp(n, best) > 0) memcpy(best, n, 15);
    }
    closedir(dp);
    if (!best[0]) return 0;

    char path[64];
    snprintf(path, sizeof(path), "logs/%s", best);
    return file_last_stamp(path);
}

/* time of the last row in one record file, 0 = no file / no rows */
static time_t file_last_stamp(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        fseek(f, sz > 16384 ? sz - 16384 : 0, SEEK_SET);
    }
    char line[1024];
    time_t last = 0;
    while (fgets(line, sizeof(line), f)) {
        struct tm t;
        memset(&t, 0, sizeof(t));
        if (sscanf(line, "%4d-%2d-%2d %2d:%2d:%2d", &t.tm_year, &t.tm_mon,
                   &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec) != 6)
            continue;
        t.tm_year -= 1900; t.tm_mon -= 1; t.tm_isdst = -1;
        time_t v = mktime(&t);
        if (v != (time_t)-1 && v > last) last = v;
    }
    fclose(f);
    return last;
}
#else
static time_t newest_sample_time(void) { return 0; }
static time_t file_last_stamp(const char *path) { (void)path; return 0; }
#endif

/* Retention: remove day-based log files (logs/YYYY-MM-DD.csv,
 * logs/events-YYYY-MM-DD.csv, logs/alarms-YYYY-MM-DD.csv) older than
 * LOG_RETENTION_DAYS. Only names matching the dated pattern exactly are
 * touched - anything else in logs/ is left strictly alone. */
/* at most this many files (4 per day: data, summary, alarms, events) per
 * pass; the pass runs once a day, so a wrong clock can never empty the store
 * at once */
#define RETENTION_MAX_FILES 12

#ifndef _WIN32
static int log_file_age_days(const char *name, time_t now)
{
    const char *d = name;
    if (!strncmp(name, "events-", 7) || !strncmp(name, "alarms-", 7))
        d = name + 7;
    else if (!strncmp(name, "sum-", 4))
        d = name + 4;

    /* must be exactly "YYYY-MM-DD.csv" and nothing more */
    if (strlen(d) != 14 || strcmp(d + 10, ".csv")) return -1;

    int y, m, day;
    if (sscanf(d, "%4d-%2d-%2d", &y, &m, &day) != 3) return -1;
    if (m < 1 || m > 12 || day < 1 || day > 31) return -1;

    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year  = y - 1900;
    tmv.tm_mon   = m - 1;
    tmv.tm_mday  = day;
    tmv.tm_hour  = 12;          /* midday: keeps DST off the edges */
    tmv.tm_isdst = -1;
    time_t ft = mktime(&tmv);
    if (ft == (time_t)-1) return -1;

    return (int)((now - ft) / 86400);
}

static void logger_rotate(void)
{
    DIR *dp = opendir("logs");
    if (!dp) return;

    int keep = g_cfg.retention_days;
    if (keep <= 0 || clk_suspect) { closedir(dp); return; }

    time_t now = time(NULL);
    struct dirent *e;
    int removed = 0;
    char first[40] = "";
    while ((e = readdir(dp)) != NULL && removed < RETENTION_MAX_FILES) {
        int age = log_file_age_days(e->d_name, now);
        if (age > keep) {
            char path[300];
            snprintf(path, sizeof(path), "logs/%s", e->d_name);
            if (remove(path) == 0) {
                if (!first[0]) snprintf(first, sizeof(first), "%s", e->d_name);
                removed++;
            }
        }
    }
    closedir(dp);
    if (removed)
        event_log("SYSTEM", "Retention (%d days): removed %d old log file%s (%s%s)",
                  keep, removed, removed == 1 ? "" : "s", first,
                  removed > 1 ? " ..." : "");
}

/* ---- disk-full safety net --------------------------------------------------
 * Retention prunes by age; this prunes by FREE SPACE so the card can never
 * fill up and silently stop the recorder (or destabilise the OS). When free
 * space drops below the floor we delete WHOLE days oldest-first - the data
 * file plus its event and alarm files - and never touch today's file. */
#define DISK_WARN_FREE_MB 600
#define DISK_MIN_FREE_MB  250

static long disk_free_mb(void)
{
    struct statvfs v;
    if (statvfs("logs", &v) != 0) return -1;
    return (long)((double)v.f_bavail * (double)v.f_frsize / (1024.0 * 1024.0));
}

/* oldest logs/<date>.csv strictly before today_str; 0 if none */
static int oldest_log_date(const char *today_str, char out[11])
{
    DIR *dp = opendir("logs");
    if (!dp) return 0;
    char best[11] = "";
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
        const char *n = e->d_name;
        if (strlen(n) != 14 || strcmp(n + 10, ".csv")) continue;  /* data file only */
        int y, m, d;
        if (sscanf(n, "%4d-%2d-%2d", &y, &m, &d) != 3) continue;
        char ds[11];
        memcpy(ds, n, 10); ds[10] = 0;
        if (strcmp(ds, today_str) >= 0) continue;                 /* never today */
        if (best[0] == 0 || strcmp(ds, best) < 0) memcpy(best, ds, 11);
    }
    closedir(dp);
    if (best[0] == 0) return 0;
    memcpy(out, best, 11);
    return 1;
}

static void disk_ensure_space(const char *today_str)
{
    long freemb = disk_free_mb();
    if (freemb < 0) return;                    /* statvfs failed - do nothing */

    static int warned = 0;
    if (freemb < DISK_WARN_FREE_MB && !warned) {
        warned = 1;
        event_log("SYSTEM", "Storage low: %ld MB free", freemb);
    } else if (freemb >= DISK_WARN_FREE_MB) {
        warned = 0;                            /* re-arm the warning */
    }

    int guard = 500;                           /* never spin forever */
    while (freemb >= 0 && freemb < DISK_MIN_FREE_MB && guard-- > 0) {
        char ds[11], p[300];
        if (!oldest_log_date(today_str, ds)) break;   /* nothing older to drop */
        snprintf(p, sizeof(p), "logs/%s.csv", ds);
        if (remove(p) != 0) {
            /* the same "oldest" day would come back on every pass and fill
             * the event log with deletes that never happen */
            static int told;
            if (!told) {
                told = 1;
                event_log("SYSTEM", "Storage full and %s cannot be deleted "
                          "- check the data disk", p);
            }
            break;
        }
        snprintf(p, sizeof(p), "logs/sum-%s.csv", ds);    remove(p);
        snprintf(p, sizeof(p), "logs/events-%s.csv", ds); remove(p);
        snprintf(p, sizeof(p), "logs/alarms-%s.csv", ds); remove(p);
        event_log("SYSTEM", "Storage full: deleted oldest logs for %s", ds);
        freemb = disk_free_mb();
    }
}
#else
static void logger_rotate(void) { }              /* no dirent on the Windows sim */
static void disk_ensure_space(const char *t) { (void)t; }
#endif

/* Samples are stored on wall-clock boundaries, not "N seconds after
 * start": a 1-minute interval stores at 10:01:00, 10:02:00, ...; a
 * 5-minute interval at 10:05:00, 10:10:00, ... The stored timestamp
 * is the boundary itself, so the CSV rows line up exactly. */
static time_t last_written;   /* boundary of the newest stored row */
static char   file_day[11];   /* day file the logger writes into      */
static time_t file_last;      /* newest row in that file               */

/* wake just after the next whole second: at a 1 s interval a plain 1000 ms
 * sleep drifts and every few minutes skips a second */
static void sleep_to_next_second(void)
{
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) { msleep(1000); return; }
    long ms = 1000 - (long)(ts.tv_nsec / 1000000) + 20;
    if (ms < 20) ms = 20;
    if (ms > 1020) ms = 1020;
    msleep((int)ms);
}

static void *logger_thread(void *arg)
{
    (void)arg;
    long last_slot = -1;
    long last_rot_day = -1;
    int  write_fail = 0;
    while (1) {
        sleep_to_next_second();
        hb_beat(HB_LOGGER);          /* the watchdog also covers this loop */

        int iv = g_cfg.store_interval;
        if (iv < 1) iv = 1;            /* 1 s .. 1 h */
        if (iv > 3600) iv = 3600;

        time_t now = time(NULL);
        struct tm tm;
        loc_time(&now, &tm);
        int  sod  = tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
        long slot = sod / iv;

        /* prune expired logs once per calendar day */
        long day = (long)tm.tm_year * 366 + tm.tm_yday;
        if (day != last_rot_day) {
            last_rot_day = day;
            logger_rotate();
        }

        /* close the minute summary once its minute is over (slow
         * intervals have no next row inside the minute to do it) */
        pthread_mutex_lock(&lg_mx);
        if (sum_have && now >= sum_acc.minute + 61) sum_flush();
        pthread_mutex_unlock(&lg_mx);

        if (last_slot < 0) {           /* boot: wait for a boundary */
            last_slot = slot;
            continue;
        }
        if (slot != last_slot) {
            last_slot = slot;
            char today_str[11];
            snprintf(today_str, sizeof(today_str), "%04d-%02d-%02d",
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
            time_t stamp = now - (sod % iv);  /* the boundary */
            if (strcmp(today_str, file_day)) {   /* new day file */
                char fp[32];
                snprintf(fp, sizeof(fp), "logs/%s.csv", today_str);
                memcpy(file_day, today_str, sizeof(file_day));
                file_last = file_last_stamp(fp);
            }
            if (stamp <= file_last) {
                /* the clock went back inside a day file that already holds
                 * later rows: writing now would duplicate them or put rows
                 * out of order. Hold until time passes that file's last
                 * row (at most the rest of that day). */
                if (!clk_suspect) {
                    clk_suspect = 1;
                    event_log("SYSTEM", "CLOCK FAULT: system time is before the "
                              "last stored sample - logging held");
                }
                continue;
            }
            /* A clock that was once ahead (e.g. set a year too far, then
             * corrected) used to hold ALL logging until real time caught up
             * with the newest row. Rows are kept per day file, so only the
             * file being written has to stay in order: log on, and say so. */
            if (stamp <= last_written) {
                static time_t noted;
                if (noted != last_written) {
                    noted = last_written;
                    struct tm lt;
                    loc_time(&last_written, &lt);
                    event_log("SYSTEM", "Clock is earlier than stored data "
                              "(newest row %04d-%02d-%02d %02d:%02d) - logging "
                              "continues; check the date and time",
                              lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                              lt.tm_hour, lt.tm_min);
                }
            }
            if (clk_suspect) {
                clk_suspect = 0;
                event_log("SYSTEM", "Clock OK again - logging resumed");
            }
            pthread_mutex_lock(&lg_mx);
            disk_ensure_space(today_str);     /* free space before writing */
            int ok = (write_sample(stamp, iv) == 0);
            pthread_mutex_unlock(&lg_mx);
            if (ok) {
                file_last = stamp;
                if (stamp > last_written) last_written = stamp;
            }
            /* one failed row can be a glitch; two in a row is a fault */
            write_fail = ok ? 0 : write_fail + 1;
            if (ok || write_fail >= 2) storage_note(STORE_DATA, ok);
        }
    }
    return NULL;
}

void logger_init(void)
{
    make_dir("logs");

    /* clock check BEFORE anything is pruned or written */
    last_written = newest_sample_time();
    if (last_written && time(NULL) + 60 < last_written) {
        clk_suspect = 1;
        struct tm lt;
        loc_time(&last_written, &lt);
        event_log("SYSTEM", "CLOCK FAULT: system time is before the last stored "
                  "sample (%04d-%02d-%02d %02d:%02d) - set the date and time",
                  lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                  lt.tm_hour, lt.tm_min);
    }

    logger_rotate();               /* prune stale logs at boot */

    {   /* first start with summaries (or a summary lost): build today's from
         * the record file so the charts show the whole day */
        time_t now = time(NULL);
        struct tm tmv;
        loc_time(&now, &tmv);
        char day[11], sp[64], rp[64];
        dd_day_str(now, day);
        dd_sum_path(sp, sizeof(sp), day);
        dd_raw_path(rp, sizeof(rp), day);
        /* ...or after a power cut: the minute in progress never reached
         * the summary - rebuild it when the record file goes further */
        time_t rl = file_last_stamp(rp), sl = file_last_stamp(sp);
        if (dd_file_size(rp) > 0 &&
            (dd_file_size(sp) < 0 || (rl && rl - rl % 60 > sl)))
            dd_sum_rebuild(day, now - tmv.tm_sec);
    }
    atexit(logger_atexit);

    {   /* free-space safety check before the first sample is ever written */
        time_t now = time(NULL);
        struct tm tmv;
        loc_time(&now, &tmv);
        char today_str[11];
        snprintf(today_str, sizeof(today_str), "%04d-%02d-%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
        disk_ensure_space(today_str);
    }

    pthread_t t;
    if (pthread_create(&t, NULL, logger_thread, NULL) != 0)
        event_log("SYSTEM", "logger thread failed to start");
}
