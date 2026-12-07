#include "data_model.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <time.h>

channel_t g_ch[CH_TOTAL];
static pthread_mutex_t data_mtx = PTHREAD_MUTEX_INITIALIZER;

void data_lock(void)   { pthread_mutex_lock(&data_mtx); }
void data_unlock(void) { pthread_mutex_unlock(&data_mtx); }

/* ---- thread heartbeats (see data_model.h) ---- */
static long hb_now(void)
{
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) return (long)ts.tv_sec;
#endif
    timespec_get(&ts, TIME_UTC);
    return (long)ts.tv_sec;
}

static volatile long hb_last[HB_COUNT];
static volatile long hb_start;

void hb_beat(int who)
{
    if (who >= 0 && who < HB_COUNT) hb_last[who] = hb_now();
}

int hb_age(int who)
{
    if (who < 0 || who >= HB_COUNT) return 0;
    long now = hb_now();
    if (!hb_start) hb_start = now;
    long last = hb_last[who] ? hb_last[who] : hb_start;
    long age = now - last;
    return age < 0 ? 0 : (int)age;
}

const char *disp_str(char *buf, int n, double v, int dec)
{
    if (dec < 0) dec = 0;
    if (dec > 4) dec = 4;
    snprintf(buf, (size_t)n, "%.*f", dec, disp_fix(v, dec));
    return buf;
}

/* ---- live one-second ring ---- */
static float  lv_val[CH_TOTAL][LIVE_SECS];
static uint8_t lv_ok[CH_TOTAL][LIVE_SECS];
static time_t lv_t[LIVE_SECS];

void data_live_push(void)
{
    static time_t last_push;
    time_t now = time(NULL);

    pthread_mutex_lock(&data_mtx);
    /* back-fill seconds the acquisition cycle skipped so the live
     * ring is gapless (poll cycles are not exactly 1 Hz) */
    time_t from = now;
    if (last_push != 0 && last_push < now && now - last_push <= 10)
        from = last_push + 1;
    last_push = now;

    for (time_t t = from; t <= now; t++) {
        int s = (int)(t % LIVE_SECS);
        if (lv_t[s] == t) continue;
        lv_t[s] = t;
        for (int c = 0; c < CH_TOTAL; c++) {
            ch_status_t st = g_ch[c].status;
            if (st == CH_OK || st == CH_ALM_HI || st == CH_ALM_LO) {
                lv_val[c][s] = g_ch[c].value;
                lv_ok[c][s]  = 1;
            } else {
                lv_ok[c][s]  = 0;
            }
        }
    }
    pthread_mutex_unlock(&data_mtx);
}

int data_live_get(int ch, time_t t, float *v)
{
    if (ch < 0 || ch >= CH_TOTAL) return 0;
    int s = (int)(t % LIVE_SECS);
    /* read under the same lock the writer (data_live_push) holds so the
     * slot's timestamp/value/ok flags are observed consistently */
    data_lock();
    int ok = (lv_t[s] == t && lv_ok[ch][s]);
    if (ok) *v = lv_val[ch][s];
    data_unlock();
    return ok;
}

void data_live_copy(int ch0, int n, time_t t0, int secs, float *val, uint8_t *ok)
{
    if (secs > LIVE_SECS) secs = LIVE_SECS;
    data_lock();
    for (int k = 0; k < secs; k++) {
        time_t t = t0 + k;
        int s = (int)(t % LIVE_SECS);
        int here = (lv_t[s] == t);
        for (int c = 0; c < n; c++) {
            int ch = ch0 + c;
            int o  = (here && ch >= 0 && ch < CH_TOTAL && lv_ok[ch][s]);
            ok[c * secs + k]  = (uint8_t)o;
            val[c * secs + k] = o ? lv_val[ch][s] : 0.0f;
        }
    }
    data_unlock();
}

typedef struct {
    const char *prefix;
    const char *unit;
    const char *sensor;
    float lo, hi, alm_hi;
} ch_profile_t;

/* 8 profiles, one per channel position on every card */
static const ch_profile_t profiles[CH_PER_GROUP] = {
    { "TT", "\xC2\xB0""C", "Pt-100",  -200.0f,  850.0f,  700.0f },
    { "TT", "\xC2\xB0""C", "Pt-100",  -200.0f,  850.0f,  700.0f },
    { "PT", "bar",   "4-20 mA",    0.0f,   10.0f,    6.5f },
    { "FT", "m3/h",  "4-20 mA",    0.0f,  100.0f,   90.0f },
    { "TT", "\xC2\xB0""C", "Type K",  -200.0f, 1300.0f, 1100.0f },
    { "TT", "\xC2\xB0""C", "Type K",  -200.0f, 1300.0f, 1100.0f },
    { "LT", "%",     "0-5 V",      0.0f,  100.0f,   95.0f },
    { "RH", "%RH",   "4-20 mA",    0.0f,  100.0f,   85.0f },
};

/* ---- realistic demo model (product video / showroom) ---------------------
 * Each channel position sits at a believable operating point with slow drift
 * and light measurement noise, instead of the old full-range sine sweep that
 * made a Pt-100 swing 60..590 C. base = nominal, amp = slow-drift amplitude,
 * period = drift period (s), noise = per-sample measurement noise. */
typedef struct { float base, amp, period, noise; } sim_shape_t;
static const sim_shape_t shp[CH_PER_GROUP] = {
    {  23.5f,  1.2f, 2400.0f, 0.10f },  /* Pt-100  inlet temp      C    */
    {  74.0f,  2.5f, 1800.0f, 0.20f },  /* Pt-100  jacket temp     C    */
    {   4.15f, 0.20f,1200.0f, 0.02f },  /* PT      line pressure   bar  */
    {  61.0f,  5.0f, 1500.0f, 0.50f },  /* FT      feed flow       m3/h */
    { 184.0f,  3.5f, 3000.0f, 0.40f },  /* Type-K  reactor temp    C    */
    { 236.0f,  4.0f, 2100.0f, 0.50f },  /* Type-K  preheater temp  C    */
    {  65.0f, 20.0f, 3600.0f, 0.15f },  /* LT      tank level      %  (triangle) */
    {  54.0f,  3.5f, 2700.0f, 0.30f },  /* RH      room humidity   %RH  */
};

static float phase[CH_TOTAL];
static uint32_t tick;

static float frand(void)
{
    return (float)rand() / (float)RAND_MAX;   /* 0..1 */
}

void data_model_init(void)
{
    for (int i = 0; i < CH_TOTAL; i++) {
        const ch_profile_t *p = &profiles[i % CH_PER_GROUP];
        channel_t *c = &g_ch[i];

        snprintf(c->tag, sizeof(c->tag), "%s-%d%02d",
                 p->prefix, (i / CH_PER_GROUP) + 1, (i % CH_PER_GROUP) + 1);
        strncpy(c->unit,   p->unit,   sizeof(c->unit) - 1);
        strncpy(c->sensor, p->sensor, sizeof(c->sensor) - 1);
        c->lo     = p->lo;
        c->hi     = p->hi;
        c->alm_hi = p->alm_hi;
        c->alm_lo = p->lo - 1.0f;   /* effectively disabled by default */
        c->div    = 10.0f;
        /* linear inputs (mA / V) arrive as raw ADC counts and must be scaled
         * to [lo,hi]; RTD/TC arrive pre-calculated from the card. */
        c->lin    = (strchr(p->sensor, 'A') || strchr(p->sensor, 'V')) ? 1 : 0;
        c->cnt_lo = -2000.0f;   /* ADC count at range low  (user zero) */
        c->cnt_hi = 20000.0f;   /* ADC count at range high (user span) */
        c->decimals = 1;        /* display decimals for linear inputs */
        c->offset   = 0.0f;     /* calibration offset (added to PV) */
        c->status = CH_OK;

        phase[i] = (float)(i / CH_PER_GROUP) * 0.7f + (float)(i % CH_PER_GROUP) * 1.3f;
        c->value = shp[i % CH_PER_GROUP].base;
    }
}

void data_sim_step(void)
{
    tick++;
    time_t now = time(NULL);
    /* seconds-of-day in DOUBLE. Never convert a full Unix timestamp to
     * float: float32 quantises ~1.75e9 to ~256 s steps, which freezes the
     * drift into a staircase and destroys the excursion timing. */
    double t = (double)(now % 86400);

    for (int i = 0; i < CH_TOTAL; i++) {
        channel_t *c    = &g_ch[i];
        int pos         = i % CH_PER_GROUP;
        int card        = i / CH_PER_GROUP;
        const sim_shape_t *s = &shp[pos];
        double v;

        if (pos == 6) {
            /* tank level: slow triangle 45..85 % (fill / drain) */
            double u = fmod(t / s->period + phase[i], 1.0);
            if (u < 0.0) u += 1.0;
            v = 45.0 + 40.0 * (u < 0.5 ? u * 2.0 : 2.0 - u * 2.0);
        } else {
            v = s->base + s->amp * sin(6.283185 * t / s->period + phase[i]);
        }

        /* small per-card spread so the 40 sensors read as distinct */
        v += (double)card * s->amp * 0.15;

        /* light measurement noise */
        v += s->noise * (frand() - 0.5f) * 2.0;

        /* Card 1 line pressure (CH3) makes a smooth ~90 s excursion into HI
         * alarm (>6.5 bar) once every 5 min - a repeatable live red-alarm
         * beat you can capture on camera. Integer modulo = exact timing. */
        if (i == 2) {
            long cyc = (long)(now % 300);
            if (cyc < 90)
                v += 3.4 * sin(3.141593 * (double)cyc / 90.0);   /* peak ~7.6 bar */
        }

        c->value = (float)v;
    }
}
