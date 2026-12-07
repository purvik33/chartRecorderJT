/* events.c - persistent system event log = 21 CFR Part 11 audit trail.
 * One CSV per day: logs/events-YYYY-MM-DD.csv, columns:
 *   timestamp,category,description,user,hash
 * The hash column is a SHA-256 chain: each entry hashes the previous
 * entry's hash together with this entry's fields, so any later edit,
 * insertion, deletion or reordering breaks the chain and is detected by
 * event_audit_verify(). The chain per day file is seeded from a fixed
 * genesis derived from the date. */
#include "events.h"
#include "data_model.h"
#include "users.h"
#include "crypto.h"
#include "logger.h"
#include "config.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
static void ev_mkdir(void) { _mkdir("logs"); }
#else
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
static void ev_mkdir(void) { mkdir("logs", 0755); }
#endif

static pthread_mutex_t ev_mtx = PTHREAD_MUTEX_INITIALIZER;

static char ev_day[11]  = "";   /* day whose chain is currently loaded */
static char ev_prev[65] = "";   /* previous entry's hash (hex)         */

static int ev_is_hash(const char *h)
{
    if (strlen(h) != 64) return 0;
    for (int i = 0; i < 64; i++) {
        char c = h[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return 1;
}

static void ev_genesis(const char *date, char out[65])
{
    char seed[40];
    snprintf(seed, sizeof(seed), "PR-40-AUDIT|%s", date);
    sha256_hex(seed, out);
}

/* load the previous hash for `date`: last data line's hash if the file
 * exists, else the day's genesis hash */
static void ev_load_prev(const char *path, const char *date)
{
    ev_genesis(date, ev_prev);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char l[512];
    while (fgets(l, sizeof(l), f)) {
        if (!strncmp(l, "timestamp", 9)) continue;
        char *h = strrchr(l, ',');
        if (!h) continue;
        h++;
        size_t n = strlen(h);
        while (n && (h[n-1] == '\n' || h[n-1] == '\r' || h[n-1] == ' ')) h[--n] = 0;
        if (ev_is_hash(h)) { memcpy(ev_prev, h, 64); ev_prev[64] = 0; }
    }
    fclose(f);
}

/* 1 when the file exists and its last byte is not a newline (the previous
 * entry was cut short by a power failure): the next entry must start on a
 * line of its own or it would be glued onto the torn one */
static int ev_needs_newline(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    int need = 0;
    if (fseek(f, -1, SEEK_END) == 0) {
        int c = fgetc(f);
        need = (c != EOF && c != '\n');
    }
    fclose(f);
    return need;
}

/* audit fields are comma-separated, one entry per line: no field may carry
 * a comma or a line break (a user name or a channel tag could) */
static void ev_clean(char *p)
{
    for (; *p; p++)
        if (*p == ',') *p = ';';
        else if ((unsigned char)*p < 0x20) *p = ' ';
}

void event_log(const char *category, const char *fmt, ...)
{
    char msg[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    ev_clean(msg);

    time_t now = time(NULL);
    struct tm tm = loc_tm(now);
    char date[11], ts[20];
    snprintf(date, sizeof(date), "%04d-%02d-%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    snprintf(ts, sizeof(ts), "%s %02d:%02d:%02d",
             date, tm.tm_hour, tm.tm_min, tm.tm_sec);

    char path[64];
    snprintf(path, sizeof(path), "logs/events-%s.csv", date);

    char user[40] = "SYSTEM";
    if (strcmp(category, "SYSTEM") != 0 && strcmp(category, "COMM") != 0)
        snprintf(user, sizeof(user), "%s", cfr_user_name());
    ev_clean(user);

    pthread_mutex_lock(&ev_mtx);
    ev_mkdir();

    FILE *chk = fopen(path, "r");
    int new_file = (chk == NULL);
    if (chk) fclose(chk);

    if (strcmp(ev_day, date) != 0) {
        ev_load_prev(path, date);
        snprintf(ev_day, sizeof(ev_day), "%s", date);
    }

    /* core = the four data fields; hash chains it to the previous hash */
    char core[300], hin[400], nh[65];
    snprintf(core, sizeof(core), "%s,%s,%s,%s", ts, category, msg, user);
    snprintf(hin, sizeof(hin), "%s|%s", ev_prev, core);
    sha256_hex(hin, nh);

    int torn = new_file ? 0 : ev_needs_newline(path);
    FILE *f = fopen(path, "a");
    int ok = 0;
    if (f) {
        ok = 1;
        if (torn && fputs("\n", f) < 0) ok = 0;
        if (new_file &&
            fputs("timestamp,category,description,user,hash\n", f) < 0) ok = 0;
        if (fprintf(f, "%s,%s\n", core, nh) < 0) ok = 0;
        /* flush the audit entry to the medium before returning: a power cut
         * must not silently drop the tail of the tamper-evident trail */
        if (fflush(f) != 0) ok = 0;
#ifdef _WIN32
        _commit(_fileno(f));
#else
        if (fsync(fileno(f)) != 0) ok = 0;
        if (new_file) {
            int d = open("logs", O_RDONLY | O_DIRECTORY);
            if (d >= 0) { fsync(d); close(d); }
        }
#endif
        if (fclose(f) != 0) ok = 0;
        if (ok) memcpy(ev_prev, nh, 65);
    }
    pthread_mutex_unlock(&ev_mtx);
    storage_note(STORE_EVENT, ok);
}

int event_offset_shown(void)
{
    return cfr_on() || g_cfg.ofs_ev_show;
}

static void ev_rev(event_rec_t *out, int a, int b)
{
    for (; a < b; a++, b--) {
        event_rec_t t = out[a]; out[a] = out[b]; out[b] = t;
    }
}

int events_load(time_t t0, time_t t1, event_rec_t *out, int max, int filter)
{
    int n = 0, h0 = 0;
    if (max <= 0) return 0;
    int show_ofs = event_offset_shown();
    for (time_t day = t0; day <= t1 + 86400; day += 86400) {
        struct tm dt = loc_tm(day);
        char path[64];
        snprintf(path, sizeof(path), "logs/events-%04d-%02d-%02d.csv",
                 dt.tm_year + 1900, dt.tm_mon + 1, dt.tm_mday);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int cy = -1, cm = -1, cd = -1;
        time_t cmid = 0;

        char line[512];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "timestamp", 9)) continue;
            if (!strchr(line, '\n') && !feof(f)) {   /* over-long: skip rest */
                int c;
                while ((c = fgetc(f)) != EOF && c != '\n') { }
                continue;
            }
            char ts[20] = "", cat[12] = "", desc[200] = "",
                 user[40] = "", hash[72] = "";
            /* description is comma-sanitised by event_log, so this is safe */
            if (sscanf(line, "%19[^,],%11[^,],%199[^,],%39[^,],%71[^\r\n]",
                       ts, cat, desc, user, hash) < 4)
                continue;
            if (filter == 1 && !strcmp(cat, "COMM")) continue;
            if (filter == 1 && !show_ofs &&
                (!strcmp(cat, "KFACTOR") || !strcmp(cat, "OFFSET"))) continue;
            if (filter == 2 &&  strcmp(cat, "COMM")) continue;

            int y, mo, d, hh, mi, ss;
            if (sscanf(ts, "%4d-%2d-%2d %2d:%2d:%2d",
                       &y, &mo, &d, &hh, &mi, &ss) != 6)
                continue;
            if (y != cy || mo != cm || d != cd) {   /* one mktime per date */
                struct tm tm = {0};
                tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
                tm.tm_hour = 12; tm.tm_isdst = -1;
                cmid = mktime(&tm) - 12 * 3600;
                cy = y; cm = mo; cd = d;
            }
            time_t t = cmid + hh * 3600 + mi * 60 + ss;
            if (t < t0 || t > t1) continue;

            /* keep the newest `max` in a ring (out[(h0 + i) % max]); the old
             * shift-down-by-one on every extra row was quadratic on a busy
             * day and ran on the touch-screen thread */
            event_rec_t *r;
            if (n < max) {
                r = &out[n++];
            } else {
                r = &out[h0];
                h0 = (h0 + 1) % max;
            }
            snprintf(r->ts,   sizeof(r->ts),   "%s", ts);
            snprintf(r->cat,  sizeof(r->cat),  "%s", cat);
            snprintf(r->desc, sizeof(r->desc), "%s", desc);
            snprintf(r->user, sizeof(r->user), "%s", user);
        }
        fclose(f);
    }
    if (h0) {                       /* rotate back into chronological order */
        ev_rev(out, 0, h0 - 1);
        ev_rev(out, h0, n - 1);
        ev_rev(out, 0, n - 1);
    }
    return n;   /* chronological; callers render newest-first */
}

/* recompute the chain for a day file; returns 0 if intact, else the
 * 1-based entry number where tampering is first detected. */
int event_audit_verify(const char *date, char *msg, size_t msglen)
{
    char path[64];
    snprintf(path, sizeof(path), "logs/events-%s.csv", date);
    FILE *f = fopen(path, "r");
    if (!f) { snprintf(msg, msglen, "No event log for %s", date); return -1; }

    char prev[65];
    ev_genesis(date, prev);

    char line[512];
    int entry = 0, torn = 0, torn_at = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "timestamp", 9)) continue;
        size_t n = strlen(line);
        while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = 0;
        if (!n) continue;
        char *h = strrchr(line, ',');
        if (!h || !ev_is_hash(h + 1)) {
            if (!torn) torn_at = entry + 1;
            torn++;
            continue;
        }
        *h = 0;
        const char *stored = h + 1;

        char hin[400], calc[65];
        snprintf(hin, sizeof(hin), "%s|%s", prev, line);
        sha256_hex(hin, calc);
        entry++;
        if (strcmp(calc, stored) != 0) {
            fclose(f);
            snprintf(msg, msglen, "TAMPERING detected at entry %d of %s",
                     entry, date);
            return entry;
        }
        memcpy(prev, stored, 65);
    }
    fclose(f);
    if (torn)
        snprintf(msg, msglen, "Audit trail intact - %d entries verified (%s); "
                 "%d incomplete entr%s from a power cut (first after entry %d)",
                 entry, date, torn, torn == 1 ? "y" : "ies", torn_at - 1);
    else
        snprintf(msg, msglen, "Audit trail intact - %d entries verified (%s)",
                 entry, date);
    return 0;
}
