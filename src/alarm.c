#include "alarm.h"
#include "data_model.h"
#include "events.h"
#include "email.h"
#include "logger.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#include <fcntl.h>
#endif

/* Force a just-written row all the way onto the storage medium, so a power
 * cut loses at most the row being written now - never a stored alarm record.
 * (The process-data logger already does this; the alarm audit log must too.) */
static int alarm_durable(FILE *f, int new_file)
{
    int ok = (fflush(f) == 0);
#ifdef _WIN32
    if (_commit(_fileno(f)) != 0) ok = 0;
    (void)new_file;
#else
    if (fsync(fileno(f)) != 0) ok = 0;
    if (new_file) {               /* also persist the new file's dir entry */
        int d = open("logs", O_RDONLY | O_DIRECTORY);
        if (d >= 0) { fsync(d); close(d); }
    }
#endif
    return ok;
}

/* ---- persistent alarm event log: logs/alarms-YYYY-MM-DD.csv ----
 * One row per event action (SET / CLEAR / ACK), chronological, so the
 * full alarm history survives restarts and can be exported. */
static const char *type_txt_log[] = { "HIGH", "LOW", "COMM", "OPEN" };

/* a formatted-but-not-yet-written log row: capture the target file and
 * the exact CSV line while under the data lock, flush to disk later */
typedef struct {
    char path[64];
    char line[200];
} alarm_row_t;

/* format the row (reads g_ch/e - must run while holding the data lock) */
static void alarm_fmt_row(alarm_row_t *row, const alarm_evt_t *e,
                          const char *action)
{
    time_t now = time(NULL);
    struct tm tm = loc_tm(now);

    /* the tag is free text: a comma or line break in it would shift the
     * columns and an empty one cannot be read back - either way the alarm
     * would vanish from the history and the export */
    char tag[sizeof(g_ch[0].tag)];
    snprintf(tag, sizeof(tag), "%s", g_ch[e->ch].tag);
    for (char *p = tag; *p; p++)
        if (*p == ',' || *p == '\r' || *p == '\n') *p = ' ';
    if (!tag[0]) snprintf(tag, sizeof(tag), "-");

    snprintf(row->path, sizeof(row->path), "logs/alarms-%04d-%02d-%02d.csv",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    snprintf(row->line, sizeof(row->line),
             "%04d-%02d-%02d %02d:%02d:%02d,CH%d,%s,%s,%s,%.3f\n",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec,
             e->ch + 1, tag,
             type_txt_log[e->type], action, (double)e->value);
}

/* write a pre-formatted row to disk (no data lock needed / must not hold
 * it - blocking SD-card I/O) */
static void alarm_write_row(const alarm_row_t *row)
{
    /* a power cut can leave the last row without its line break: end that
     * torn row first, or this row is glued onto it (the torn row's time and
     * a garbage tag win, the real row is lost) - same repair as events.c */
    FILE *chk = fopen(row->path, "rb");
    int new_file = (chk == NULL);
    int torn = 0;
    if (chk) {
        if (fseek(chk, -1, SEEK_END) == 0) {
            int c = fgetc(chk);
            torn = (c != EOF && c != '\n');
        }
        fclose(chk);
    }

    FILE *f = fopen(row->path, "a");
    if (!f) { storage_note(STORE_ALARM, 0); return; }
    int ok = 1;
    if (torn && fputs("\n", f) < 0) ok = 0;
    if (new_file &&
        fprintf(f, "timestamp,channel,tag,type,event,value\n") < 0) ok = 0;
    if (fputs(row->line, f) < 0) ok = 0;
    if (!alarm_durable(f, new_file)) ok = 0;   /* survive power loss */
    if (fclose(f) != 0) ok = 0;
    storage_note(STORE_ALARM, ok);
}

/* rows produced during one locked alarm_eval() pass, flushed after unlock.
 * Worst case per channel: close + evicted-slot close + re-open = 3 rows. */
static alarm_row_t pend_rows[3 * CH_TOTAL];
static int         pend_n;

static void alarm_stage_row(const alarm_evt_t *e, const char *action)
{
    if (pend_n < (int)(sizeof(pend_rows) / sizeof(pend_rows[0])))
        alarm_fmt_row(&pend_rows[pend_n++], e, action);
}

/* ring buffer of events, newest at (head-1) */
static alarm_evt_t hist[ALARM_HIST];
static int head, count;

/* per-channel latched state: index into hist of the open event, or -1 */
static int open_evt[CH_TOTAL];
static int inited;

static int slot_is_open(int slot)
{
    for (int i = 0; i < CH_TOTAL; i++)
        if (open_evt[i] == slot) return 1;
    return 0;
}

static void push_event(int ch, alarm_type_t type, float value)
{
    /* Never reuse the slot of an episode that is still open: writing a CLEAR
     * for an alarm that is still present would put a false entry in the
     * alarm file (and a second SET + e-mail on the next pass). At most
     * CH_TOTAL slots are open, so a free one is always found. */
    for (int k = 0; k < CH_TOTAL && slot_is_open(head); k++)
        head = (head + 1) % ALARM_HIST;
    alarm_evt_t *e = &hist[head];

    e->t_set   = time(NULL);
    e->t_clear = 0;
    e->t_ack   = 0;
    e->ch      = ch;
    e->type    = type;
    e->value   = value;
    e->acked   = 0;
    e->deleted = 0;
    open_evt[ch] = head;

    head = (head + 1) % ALARM_HIST;
    if (count < ALARM_HIST) count++;

    alarm_stage_row(e, "SET");
    email_alarm_notify(ch, type, value);   /* queue an alarm email (if enabled) */
}

static void close_event(int ch)
{
    if (open_evt[ch] >= 0) {
        alarm_evt_t *e = &hist[open_evt[ch]];
        e->t_clear = time(NULL);
        if (e->acked) e->deleted = 1;   /* acked + cleared: drop it */
        open_evt[ch] = -1;
        alarm_stage_row(e, "CLEAR");
    }
}

/* Episodes that were still open when the recorder stopped (power cut,
 * restart) are picked up again from the alarm files, so:
 *  - an alarm that is still present continues as the SAME episode - no
 *    second SET row and no second e-mail for one excursion;
 *  - an alarm that ended while the recorder was off gets its CLEAR row at
 *    the first valid reading, instead of staying "ACTIVE" in the history
 *    and the reports for ever.
 * Runs once, before the first evaluation, without the data lock (file I/O). */
#define RESTORE_DAYS 92
static void alarm_restore_open(void)
{
    static alarm_rec_t recs[400];
    static alarm_evt_t found[CH_TOTAL];
    static uint8_t     have[CH_TOTAL];
    time_t now = time(NULL);
    int n = alarm_records_load(now - (time_t)RESTORE_DAYS * 86400,
                               now + 86400, recs, 400);

    memset(have, 0, sizeof(have));
    for (int i = 0; i < n; i++) {              /* chronological: newest wins */
        const alarm_rec_t *r = &recs[i];
        int ch = (r->ch[0] == 'C' && r->ch[1] == 'H') ? atoi(r->ch + 2) - 1 : -1;
        if (ch < 0 || ch >= CH_TOTAL) continue;
        if (r->clr_ts[0]) { have[ch] = 0; continue; }   /* a later, closed one */

        alarm_type_t ty;
        if      (!strcmp(r->type, "HIGH")) ty = ALM_HI;
        else if (!strcmp(r->type, "LOW"))  ty = ALM_LO;
        else if (!strcmp(r->type, "OPEN")) ty = ALM_OPEN;
        else continue;

        struct tm tm;
        memset(&tm, 0, sizeof(tm));
        if (sscanf(r->set_ts, "%4d-%2d-%2d %2d:%2d:%2d", &tm.tm_year,
                   &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min,
                   &tm.tm_sec) != 6) continue;
        tm.tm_year -= 1900; tm.tm_mon -= 1; tm.tm_isdst = -1;

        alarm_evt_t *e = &found[ch];
        memset(e, 0, sizeof(*e));
        e->t_set = mktime(&tm);
        e->ch    = ch;
        e->type  = ty;
        e->value = r->value;
        if (r->ack_ts[0]) { e->acked = 1; e->t_ack = e->t_set; }
        have[ch] = 1;
    }

    data_lock();
    for (int ch = 0; ch < CH_TOTAL; ch++) {
        if (!have[ch] || count >= ALARM_HIST) continue;
        hist[head] = found[ch];
        open_evt[ch] = head;
        head = (head + 1) % ALARM_HIST;
        count++;
    }
    data_unlock();
}

void alarm_eval(void)
{
    if (!inited) {                 /* only the acquisition thread gets here */
        for (int i = 0; i < CH_TOTAL; i++) open_evt[i] = -1;
        alarm_restore_open();
    }

    data_lock();
    pend_n = 0;
    inited = 1;

    for (int i = 0; i < CH_TOTAL; i++) {
        channel_t *c = &g_ch[i];
        if (c->status == CH_OPEN) {
            if (open_evt[i] < 0 || hist[open_evt[i]].type != ALM_OPEN) {
                close_event(i);
                push_event(i, ALM_OPEN, 0);
            }
            continue;
        }
        /* a channel that is switched off has no alarm */
        if (c->status == CH_SKIP) {
            close_event(i);
            continue;
        }
        /* CH_COMM (card-link loss) is deliberately NOT an alarm, and it says
         * nothing about the process: an alarm that was active when the card
         * stopped answering is neither cleared nor raised again. It stays
         * open and is judged on the next real reading - writing CLEAR here
         * would record that the excursion ended when nobody measured it. */
        if (c->status == CH_COMM) continue;

        /* a setpoint counts only when it is enabled, i.e. inside the range -
         * same rule the bar markers and digital tiles use. The default
         * alm_lo = lo-1 means "low alarm off", so an under-range reading must
         * not raise (or latch) a LOW alarm; likewise alm_hi >= hi = "high off". */
        int hi_en = (c->alm_hi > c->lo && c->alm_hi < c->hi);
        int lo_en = (c->alm_lo > c->lo && c->alm_lo < c->hi);

        /* Over / under range: the input is beyond what the card can measure.
         * Above the range is above the HIGH setpoint (below: the LOW one), so
         * a HIGH alarm must stay active - or be raised - while the process is
         * at its worst, not be cleared. The value recorded is the range end. */
        if (c->status == CH_OVER || c->status == CH_UNDER) {
            int          over = (c->status == CH_OVER);
            alarm_type_t want = over ? ALM_HI : ALM_LO;
            if (!(over ? hi_en : lo_en)) {
                close_event(i);
            } else if (open_evt[i] < 0 || hist[open_evt[i]].type != want) {
                close_event(i);
                push_event(i, want, over ? c->hi : c->lo);
            }
            continue;
        }

        /* channel is measuring again: close any open OPEN (sensor-open)
         * event now that the sensor reads a valid value */
        if (open_evt[i] >= 0 && hist[open_evt[i]].type == ALM_OPEN)
            close_event(i);

        float hys = (c->hi - c->lo) * 0.005f;   /* 0.5 % hysteresis */
        ch_status_t ns = CH_OK;
        /* the alarm this channel is in now comes from its open episode, not
         * from c->status: the status was COMM / OVER / OK-after-restart in
         * between, the episode was not */
        int in_hi = (open_evt[i] >= 0 && hist[open_evt[i]].type == ALM_HI);
        int in_lo = (open_evt[i] >= 0 && hist[open_evt[i]].type == ALM_LO);

        if      (hi_en && c->value > c->alm_hi)  ns = CH_ALM_HI;
        else if (lo_en && c->value < c->alm_lo)  ns = CH_ALM_LO;
        else if (hi_en && in_hi && c->value > c->alm_hi - hys) ns = CH_ALM_HI;
        else if (lo_en && in_lo && c->value < c->alm_lo + hys) ns = CH_ALM_LO;

        if (ns == CH_ALM_HI || ns == CH_ALM_LO) {
            alarm_type_t want = (ns == CH_ALM_HI) ? ALM_HI : ALM_LO;
            if (open_evt[i] < 0 || hist[open_evt[i]].type != want) {
                /* always close the prior episode first: a direct HIGH<->LOW
                 * jump in one poll must still write the first episode's
                 * CLEAR, or it would be an unclosed record in the trail */
                close_event(i);
                push_event(i, want, c->value);
            }
        } else {
            close_event(i);        /* nothing open: does nothing */
        }
        c->status = ns;
    }
    data_unlock();

    /* flush the captured rows to disk now the data lock is released, so
     * blocking SD-card I/O never stalls the acquisition thread / UI */
    for (int i = 0; i < pend_n; i++)
        alarm_write_row(&pend_rows[i]);
}

int alarm_active_count(void)
{
    data_lock();
    int n = 0;
    if (inited)
        for (int i = 0; i < CH_TOTAL; i++)
            if (open_evt[i] >= 0) n++;
    data_unlock();
    return n;
}

int alarm_unacked_count(void)
{
    data_lock();
    int n = 0;
    for (int i = 0; i < count; i++)
        if (!hist[i].acked && !hist[i].deleted) n++;
    data_unlock();
    return n;
}

void alarm_ack_all(void)
{
    /* ack can arrive from the UI thread and the Modbus-TCP thread; serialise
     * them so the static staging buffer below is single-writer */
    static pthread_mutex_t ack_mtx = PTHREAD_MUTEX_INITIALIZER;
    static alarm_row_t ack_rows[ALARM_HIST];
    pthread_mutex_lock(&ack_mtx);

    int nr = 0, nacked = 0;
    data_lock();
    for (int k = 0; k < count; k++) {
        /* oldest first, so the ACK rows come in episode order */
        int i = (head - count + k + 2 * ALARM_HIST) % ALARM_HIST;
        if (!hist[i].acked && !hist[i].deleted) {
            hist[i].t_ack = time(NULL);
            if (nr < ALARM_HIST) alarm_fmt_row(&ack_rows[nr++], &hist[i], "ACK");
            nacked++;
        }
        hist[i].acked = 1;
        if (hist[i].t_clear != 0) hist[i].deleted = 1;
    }
    data_unlock();

    /* write the ACK rows AFTER releasing the data lock, so blocking SD I/O
     * never stalls the acquisition / alarm-evaluation thread */
    for (int i = 0; i < nr; i++) alarm_write_row(&ack_rows[i]);
    pthread_mutex_unlock(&ack_mtx);

    if (nacked > 0)
        event_log("ALARM", "Acknowledged %d alarm(s)", nacked);
}

/* Split "timestamp,channel,tag,type,event,value". The first two and the
 * last three fields never contain a comma; whatever lies between is the tag
 * (it may be empty, and rows written before tags were sanitised may hold a
 * comma). Returns 0 for a line that is not a record. */
static void cut(char *dst, size_t n, const char *a, const char *b)
{
    size_t len = (size_t)(b - a);
    if (len >= n) len = n - 1;
    memcpy(dst, a, len);
    dst[len] = 0;
}

static int alarm_split(char *line, char *ts, size_t nts, char *ch, size_t nch,
                       char *tag, size_t ntag, char *ty, size_t nty,
                       char *ev, size_t nev, char *vv, size_t nvv)
{
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;

    char *c1 = strchr(line, ',');
    char *c2 = c1 ? strchr(c1 + 1, ',') : NULL;
    if (!c2) return 0;
    char *c5 = strrchr(line, ',');                   /* before value */
    if (!c5 || c5 <= c2) return 0;
    char *c4 = c5 - 1;
    while (c4 > c2 && *c4 != ',') c4--;              /* before event */
    if (c4 <= c2) return 0;
    char *c3 = c4 - 1;
    while (c3 > c2 && *c3 != ',') c3--;              /* before type  */
    if (*c3 != ',' || c3 < c2) return 0;
    /* c2 == c3 would mean there is no tag field at all (5 columns) */
    if (c3 == c2) return 0;

    cut(ts,  nts,  line,   c1);
    cut(ch,  nch,  c1 + 1, c2);
    cut(tag, ntag, c2 + 1, c3);
    cut(ty,  nty,  c3 + 1, c4);
    cut(ev,  nev,  c4 + 1, c5);
    cut(vv,  nvv,  c5 + 1, line + n);
    return ts[0] && ch[0] && ty[0] && ev[0];
}

/* reverse out[a..b] in place (used to rotate the ring into order) */
static void arec_rev(alarm_rec_t *out, int a, int b)
{
    for (; a < b; a++, b--) {
        alarm_rec_t t = out[a]; out[a] = out[b]; out[b] = t;
    }
}

/* The newest `max` SET records are kept in a ring: out[(h0 + i) % max] is
 * the i-th oldest. Before, every record past `max` shifted the whole array
 * down by one - on a busy alarm log (a channel chattering round a limit for
 * weeks) that was millions of large copies on the touch-screen thread. */
#define AR(i) out[(h0 + (i)) % max]

int alarm_records_load(time_t t0, time_t t1, alarm_rec_t *out, int max)
{
    int n = 0, h0 = 0;
    if (max <= 0) return 0;

    for (time_t day = t0 - 86400; day <= t1 + 86400; day += 86400) {
        struct tm dt = loc_tm(day);
        char path[64];
        snprintf(path, sizeof(path), "logs/alarms-%04d-%02d-%02d.csv",
                 dt.tm_year + 1900, dt.tm_mon + 1, dt.tm_mday);
        FILE *f = fopen(path, "r");
        if (!f) continue;

        /* one mktime per file date, not per line */
        int cy = -1, cm = -1, cd = -1;
        time_t cmid = 0;

        char line[220];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "timestamp", 9)) continue;
            if (!strchr(line, '\n') && !feof(f)) {   /* over-long: skip rest */
                int c;
                while ((c = fgetc(f)) != EOF && c != '\n') { }
                continue;
            }

            char ts[24] = "", ch[8] = "", tag[16] = "", ty[8] = "",
                 ev[8] = "", vv[20] = "";
            if (!alarm_split(line, ts, sizeof(ts), ch, sizeof(ch),
                             tag, sizeof(tag), ty, sizeof(ty),
                             ev, sizeof(ev), vv, sizeof(vv)))
                continue;

            /* COMM link-loss is not an alarm - skip any legacy COMM rows
             * so only HIGH / LOW / OPEN appear in the history. */
            if (!strcmp(ty, "COMM")) continue;

            int y, mo, d, hh, mi, ss;
            if (sscanf(ts, "%4d-%2d-%2d %2d:%2d:%2d",
                       &y, &mo, &d, &hh, &mi, &ss) != 6)
                continue;
            if (y != cy || mo != cm || d != cd) {
                struct tm tm = {0};
                tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
                tm.tm_hour = 12;           /* noon: clear of any DST edge */
                tm.tm_isdst = -1;
                cmid = mktime(&tm) - 12 * 3600;
                cy = y; cm = mo; cd = d;
            }
            time_t t = cmid + hh * 3600 + mi * 60 + ss;

            if (!strcmp(ev, "SET")) {
                if (t < t0 || t > t1) continue;
                /* a new SET while an earlier episode for this channel is
                 * still open means that episode ended (recorder restart or
                 * re-trigger) - close it so it isn't shown as perpetually
                 * ACTIVE while the channel now reads normal */
                /* every SET closes the one before it, so only the latest
                 * record of this channel/type can still be open: stop at
                 * it (the old scan went through all `max` records for
                 * every SET once that channel's alarm was cleared) */
                for (int k = n - 1; k >= 0; k--)
                    if (!strcmp(AR(k).ch, ch) && !strcmp(AR(k).type, ty)) {
                        if (AR(k).clr_ts[0] == 0)
                            snprintf(AR(k).clr_ts, sizeof(AR(k).clr_ts),
                                     "%s", ts);
                        break;
                    }
                alarm_rec_t *r;
                if (n < max) {
                    r = &AR(n);
                    n++;
                } else {                  /* full: drop the oldest */
                    r = &out[h0];
                    h0 = (h0 + 1) % max;
                }
                snprintf(r->ch,  sizeof(r->ch),  "%s", ch);
                snprintf(r->tag, sizeof(r->tag), "%s", tag);
                snprintf(r->type, sizeof(r->type), "%s", ty);
                r->value = strtof(vv, NULL);
                snprintf(r->set_ts, sizeof(r->set_ts), "%s", ts);
                r->ack_ts[0] = 0;
                r->clr_ts[0] = 0;
            } else if (!strcmp(ev, "ACK")) {
                /* "Acknowledge all" writes one ACK per waiting episode,
                 * oldest first: each belongs to the oldest episode of this
                 * channel/type that has no ACK yet (the newest one would
                 * take the first ACK and lose the others) */
                int pick = -1;   /* back from the newest to the first one
                                    that already has its ACK */
                for (int i = n - 1; i >= 0; i--) {
                    alarm_rec_t *r = &AR(i);
                    if (strcmp(r->ch, ch) || strcmp(r->type, ty)) continue;
                    if (r->ack_ts[0]) break;
                    if (strcmp(r->set_ts, ts) <= 0) pick = i;
                }
                if (pick >= 0)
                    snprintf(AR(pick).ack_ts, sizeof(AR(pick).ack_ts), "%s", ts);
            } else {
                /* attach CLEAR to the latest matching open record */
                for (int i = n - 1; i >= 0; i--) {
                    alarm_rec_t *r = &AR(i);
                    if (strcmp(r->ch, ch) || strcmp(r->type, ty))
                        continue;
                    if (!strcmp(ev, "ACK") && r->ack_ts[0] == 0) {
                        snprintf(r->ack_ts, sizeof(r->ack_ts), "%s", ts);
                        break;
                    }
                    if (!strcmp(ev, "CLEAR") && r->clr_ts[0] == 0) {
                        snprintf(r->clr_ts, sizeof(r->clr_ts), "%s", ts);
                        break;
                    }
                    if (!strcmp(ev, "ACK") || !strcmp(ev, "CLEAR"))
                        break;
                }
            }
        }
        fclose(f);
    }
    /* rotate the ring so out[0] is the oldest again (chronological) */
    if (h0) {
        arec_rev(out, 0, h0 - 1);
        arec_rev(out, h0, n - 1);
        arec_rev(out, 0, n - 1);
    }
    return n;
}
#undef AR

int alarm_get_history(alarm_evt_t *out, int max)
{
    data_lock();
    int n = 0;
    for (int i = 0; i < count && n < max; i++) {
        int idx = (head - 1 - i + ALARM_HIST) % ALARM_HIST;
        if (hist[idx].deleted) continue;
        out[n++] = hist[idx];
    }
    data_unlock();
    return n;
}
