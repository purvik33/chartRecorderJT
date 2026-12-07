/* Host test: alarm_records_load / events_load keep the newest `max`
 * records in chronological order and stay fast on a very busy day.
 * Build (from the repo root):
 *   gcc -std=c11 -O2 -Isrc tests/test_loaders.c src/alarm.c src/events.c \
 *       src/crypto.c <deps> -o build/tests/test_loaders.exe
 * Run from an empty folder: it writes logs/ there. */
#include "alarm.h"
#include "events.h"
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

static int fails, checks;
static int stub_cfr;
app_cfg_t g_cfg;
int cfr_on(void) { return stub_cfr; }
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); } } while (0)

static double now_ms(void)
{
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

int main(void)
{
    MKDIR("logs");
    time_t base;
    {
        struct tm tm = {0};
        tm.tm_year = 2026 - 1900; tm.tm_mon = 11; tm.tm_mday = 3;
        tm.tm_isdst = -1;
        base = mktime(&tm);
    }
    const int N = 200000;   /* rows in one day: ~2.3 per second */

    /* ---- events ---- */
    FILE *f = fopen("logs/events-2026-12-03.csv", "w");
    fprintf(f, "timestamp,category,description,user,hash\n");
    for (int i = 0; i < N; i++) {
        int s = (int)((long long)i * 86399 / N);
        fprintf(f, "2026-12-03 %02d:%02d:%02d,%s,entry %d,SYSTEM,%064d\n",
                s / 3600, s / 60 % 60, s % 60,
                (i % 3) ? "CONFIG" : "COMM", i, 0);
    }
    fclose(f);

    static event_rec_t ev[100];
    double t = now_ms();
    int n = events_load(base, base + 86399, ev, 100, 0);
    double el = now_ms() - t;
    printf("events_load %d rows -> %d in %.0f ms\n", N, n, el);
    CHECK(n == 100, "events n=%d", n);
    CHECK(!strcmp(ev[0].desc, "entry 199900"), "oldest kept = %s", ev[0].desc);
    CHECK(!strcmp(ev[99].desc, "entry 199999"), "newest = %s", ev[99].desc);
    int ord = 1;
    for (int i = 1; i < n; i++)
        if (strcmp(ev[i - 1].ts, ev[i].ts) > 0) ord = 0;
    CHECK(ord, "events chronological");
    CHECK(el < 2000, "events_load took %.0f ms", el);

    /* filter 1 (no COMM): the newest 100 non-COMM entries */
    n = events_load(base, base + 86399, ev, 100, 1);
    CHECK(n == 100 && !strcmp(ev[99].desc, "entry 199999") &&
          strcmp(ev[0].cat, "COMM") != 0, "filtered newest");

    /* fewer than max: no rotation */
    n = events_load(base + 86399 - 3, base + 86399, ev, 100, 0);
    CHECK(n >= 1 && n < 100, "few rows n=%d", n);
    CHECK(!strcmp(ev[n - 1].desc, "entry 199999"), "few newest last");

    /* exactly max+1 */
    n = events_load(base, base + 86399, ev, 1, 0);
    CHECK(n == 1 && !strcmp(ev[0].desc, "entry 199999"), "max 1");

    /* OFFSET entries: always loaded for exports (filter 0), left out of
     * the operator view (filter 1) only while "Show offset events" = No */
    f = fopen("logs/events-2026-12-04.csv", "w");
    fprintf(f, "timestamp,category,description,user,hash\n");
    fprintf(f, "2026-12-04 10:00:00,CONFIG,a,SYSTEM,%064d\n", 0);
    fprintf(f, "2026-12-04 10:00:01,KFACTOR,b,SYSTEM,%064d\n", 0);
    fprintf(f, "2026-12-04 10:00:02,CONFIG,c,SYSTEM,%064d\n", 0);
    fclose(f);
    g_cfg.ofs_ev_show = 1;
    n = events_load(base + 86400, base + 2 * 86400 - 1, ev, 100, 1);
    CHECK(n == 3, "shown: %d rows", n);
    g_cfg.ofs_ev_show = 0;
    n = events_load(base + 86400, base + 2 * 86400 - 1, ev, 100, 1);
    CHECK(n == 2 && !strcmp(ev[1].desc, "c"), "hidden: %d rows", n);
    n = events_load(base + 86400, base + 2 * 86400 - 1, ev, 100, 0);
    CHECK(n == 3, "export still has the OFFSET row: %d", n);
    stub_cfr = 1;
    n = events_load(base + 86400, base + 2 * 86400 - 1, ev, 100, 1);
    CHECK(n == 3, "21 CFR mode always shows: %d", n);
    stub_cfr = 0;
    g_cfg.ofs_ev_show = 1;

    /* ---- alarms: SET / ACK / CLEAR for 40 channels ---- */
    f = fopen("logs/alarms-2026-12-03.csv", "w");
    fprintf(f, "timestamp,channel,tag,type,event,value\n");
    int sets = 0;
    for (int i = 0; i < N; i++) {
        int s = (int)((long long)i * 86399 / N);
        int ch = (i / 3) % 40 + 1;
        const char *e = (i % 3 == 0) ? "SET" : (i % 3 == 1) ? "ACK" : "CLEAR";
        if (i % 3 == 0) sets++;
        fprintf(f, "2026-12-03 %02d:%02d:%02d,CH%d,TAG%d,HIGH,%s,%d.5\n",
                s / 3600, s / 60 % 60, s % 60, ch, ch, e, i);
    }
    fclose(f);

    static alarm_rec_t ar[2000];
    t = now_ms();
    n = alarm_records_load(base, base + 86399, ar, 100);
    el = now_ms() - t;
    printf("alarm_records_load %d rows (%d SET) -> %d in %.0f ms\n",
           N, sets, n, el);
    CHECK(n == 100, "alarms n=%d", n);
    ord = 1;
    for (int i = 1; i < n; i++)
        if (strcmp(ar[i - 1].set_ts, ar[i].set_ts) > 0) ord = 0;
    CHECK(ord, "alarms chronological");
    /* the newest SET is row N-? : value carries the row number */
    int last_set = ((N - 1) / 3) * 3;
    CHECK((int)ar[99].value == last_set, "newest SET value %.1f vs %d",
          ar[99].value, last_set);
    CHECK((int)ar[0].value == last_set - 99 * 3, "oldest kept value %.1f",
          ar[0].value);
    int acked = 1;
    for (int i = 0; i < n; i++)
        if (!ar[i].ack_ts[0] || (!ar[i].clr_ts[0]) != (i == n - 1)) acked = 0;
    CHECK(acked, "ACK and CLEAR attached (the newest is still active)");
    CHECK(el < 2000, "alarm_records_load took %.0f ms", el);

    t = now_ms();
    n = alarm_records_load(base, base + 86399, ar, 2000);
    el = now_ms() - t;
    printf("alarm_records_load max 2000 -> %d in %.0f ms\n", n, el);
    CHECK(n == 2000 && (int)ar[1999].value == last_set, "export max 2000");

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}

/* stubs for the parts of the recorder these two modules call */
void email_alarm_notify(int ch, int type, float value)
{ (void)ch; (void)type; (void)value; }
void storage_note(int cls, int ok) { (void)cls; (void)ok; }
const char *cfr_user_name(void) { return "SYSTEM"; }
