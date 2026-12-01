/* cal_logic.c - see cal_logic.h */
#include "cal_logic.h"
#include "comm.h"      /* card register numbers */
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define DEG "\xC2\xB0""C"
#define OHM "\xCE\xA9"

/* Suggested points stay inside each range's amplifier span (thermocouple
 * ranges differ: B is 16 mV full scale, K/N 64 mV, E/J 128 mV) and inside
 * the +/-327.67 limit of the protocol. */
static const cal_type_t types[CAL_TYPE_MAX + 1] = {
    /* 0  off      */ { 0 },
    /* 1  TC E     */ { "mV", DEG, "mV", "degC", 0, 60,  "mV source (thermocouple input)" },
    /* 2  TC J     */ { "mV", DEG, "mV", "degC", 0, 60,  "mV source (thermocouple input)" },
    /* 3  TC K     */ { "mV", DEG, "mV", "degC", 0, 50,  "mV source (thermocouple input)" },
    /* 4  TC T     */ { "mV", DEG, "mV", "degC", 0, 20,  "mV source (thermocouple input)" },
    /* 5  TC B     */ { "mV", DEG, "mV", "degC", 0, 12,  "mV source (thermocouple input)" },
    /* 6  TC R     */ { "mV", DEG, "mV", "degC", 0, 20,  "mV source (thermocouple input)" },
    /* 7  TC S     */ { "mV", DEG, "mV", "degC", 0, 18,  "mV source (thermocouple input)" },
    /* 8  TC N     */ { "mV", DEG, "mV", "degC", 0, 45,  "mV source (thermocouple input)" },
    /* 9  Pt-100   */ { DEG, DEG, "degC", "degC", 0, 300, "RTD simulator or decade box (0 " DEG " = 100.00 " OHM ")" },
    /* 10 Cu-53    */ { DEG, DEG, "degC", "degC", 0, 150, "RTD simulator or decade box" },
    /* 11 Ni-120   */ { DEG, DEG, "degC", "degC", 0, 150, "RTD simulator or decade box" },
    /* 12 0-20 mA  */ { "mA", "mA", "mA", "mA", 0, 20,   "mA source" },
    /* 13 4-20 mA  */ { "mA", "mA", "mA", "mA", 4, 20,   "mA source" },
    /* 14 ohm      */ { OHM, OHM, "ohm", "ohm", 0, 300,  "decade resistance box" },
    /* 15 50 mV    */ { "mV", "mV", "mV", "mV", 0, 50,   "mV source" },
    /* 16 100 mV   */ { "mV", "mV", "mV", "mV", 0, 100,  "mV source" },
    /* 17 250 mV   */ { "mV", "mV", "mV", "mV", 0, 250,  "mV source" },
    /* 18 0-5 V    */ { "V",  "V",  "V",  "V",  0, 5,    "voltage source" },
    /* 19 0-10 V   */ { "V",  "V",  "V",  "V",  0, 10,   "voltage source" },
};

const cal_type_t *cal_type(int type)
{
    if (type < 1 || type > CAL_TYPE_MAX) return NULL;
    return &types[type];
}

int cal_same_unit(int type)
{
    const cal_type_t *t = cal_type(type);
    return t && !strcmp(t->ref_log, t->read_log);
}

int cal_ref_parse(const char *txt, float *ref, int16_t *x100)
{
    if (!txt) return -1;
    while (*txt == ' ') txt++;
    if (!*txt) return -1;

    char *end = NULL;
    double v = strtod(txt, &end);
    if (end == txt) return -1;
    while (*end == ' ') end++;
    if (*end) return -1;                       /* trailing junk ("12.3.4") */
    if (!isfinite(v)) return -1;
    if (v > (double)CAL_REF_MAX + 1e-6 || v < -(double)CAL_REF_MAX - 1e-6)
        return -2;

    long r = lround(v * 100.0);
    if (r >  32767) r =  32767;
    if (r < -32767) r = -32767;
    if (ref)  *ref  = (float)r / 100.0f;       /* what the card will use */
    if (x100) *x100 = (int16_t)r;
    return 0;
}

float cal_float_from_regs(uint16_t hi, uint16_t lo, int *ok)
{
    union { uint32_t u; float f; } v;
    v.u = ((uint32_t)hi << 16) | lo;
    int good = isfinite(v.f) && fabsf(v.f) < 1.0e6f;
    if (ok) *ok = good;
    return good ? v.f : 0.0f;
}

void cal_stab_reset(cal_stab_t *st)
{
    st->n = 0;
    st->head = 0;
}

void cal_stab_push(cal_stab_t *st, int32_t raw)
{
    st->s[st->head] = raw;
    st->head = (st->head + 1) % CAL_STAB_N;
    if (st->n < CAL_STAB_N) st->n++;
}

int cal_stab_ok(const cal_stab_t *st)
{
    if (st->n < 4) return 0;                   /* about 2 s of samples first */
    int32_t mn = st->s[0], mx = st->s[0];
    double  sum = 0;
    for (int i = 0; i < st->n; i++) {
        if (st->s[i] < mn) mn = st->s[i];
        if (st->s[i] > mx) mx = st->s[i];
        sum += st->s[i];
    }
    double mean = fabs(sum / st->n);
    /* 0.01 % of the 24-bit span, plus 0.02 % of the reading */
    double lim = 840.0 + mean / 5000.0;
    return (double)(mx - mn) <= lim;
}

int cal_points_check(float ref_lo, int32_t raw_lo, float ref_hi, int32_t raw_hi)
{
    if (ref_hi - ref_lo < 0.05f) return -1;          /* HIGH must be above LOW */
    int64_t draw = (int64_t)raw_hi - (int64_t)raw_lo;
    if (draw > -83886 && draw < 83886) return -2;    /* < 1 % of the span */
    if (draw < 0) return -3;
    return 0;
}

/* ---- session ------------------------------------------------------------ */

#define ST_BAD (CARD_ST_OPEN | CARD_ST_OVER | CARD_ST_UNDER | CARD_ST_OFF)

int cal_sess_signal_ok(const cal_sess_t *s)
{
    return s->reading_ok && !(s->status & ST_BAD);
}

cal_res_t cal_sess_select(cal_sess_t *s, const cal_io_t *io, int ch)
{
    uint16_t v;
    memset(s, 0, sizeof(*s));
    s->ch = ch;
    s->type = -1;
    s->cal_valid = -1;
    if (ch < 0 || ch > 7) return CAL_E_STATE;

    if (io->rd(io->ctx, 3, REG_TYPE + ch, 1, &v) != 0) return CAL_E_CARD;
    s->type = (v <= CAL_TYPE_MAX) ? (int)v : 0;
    if (io->rd(io->ctx, 3, REG_CAL_VALID + ch, 1, &v) == 0)
        s->cal_valid = v ? 1 : 0;
    return s->type == 0 ? CAL_E_OFF : CAL_R_OK;
}

cal_res_t cal_sess_start(cal_sess_t *s, const cal_io_t *io, int mode)
{
    uint16_t v;
    if (s->mode != CAL_IDLE || (mode != CAL_TWO && mode != CAL_TRIM))
        return CAL_E_STATE;

    /* the type may have been changed since the channel was picked */
    if (io->rd(io->ctx, 3, REG_TYPE + s->ch, 1, &v) != 0) return CAL_E_CARD;
    s->type = (v <= CAL_TYPE_MAX) ? (int)v : 0;
    if (s->type == 0) return CAL_E_OFF;

    if (io->wr(io->ctx, REG_CAL_SELECT,
               (uint16_t)((s->ch + 1) * 1000 + s->type)) != 0)
        return CAL_E_WRITE;

    s->mode = mode;
    s->lo_done = s->hi_done = 0;
    s->raw_live = 0;
    s->blk_fail = 0;
    cal_stab_reset(&s->stab);
    return CAL_R_OK;
}

cal_res_t cal_sess_poll(cal_sess_t *s, const cal_io_t *io)
{
    uint16_t r[16];
    if (s->type <= 0) return CAL_E_STATE;

    if (io->rd(io->ctx, 4, IR_PV_FLOAT + 2 * s->ch, 2, r) != 0) {
        s->reading_ok = 0;
        return CAL_E_CARD;
    }
    s->reading = cal_float_from_regs(r[0], r[1], &s->reading_ok);

    /* one block gives the cal channel's raw count (9,10) and every status
     * word (16..23). Older card firmware may refuse it: give up after a few
     * tries so the page does not stall on time-outs. */
    if (s->blk_fail < 3) {
        if (io->rd(io->ctx, 4, IR_CAL_RAW, 15, r) == 0) {
            s->blk_fail = 0;
            s->status = r[IR_STATUS - IR_CAL_RAW + s->ch];
            if (s->mode != CAL_IDLE) {
                s->raw = (int32_t)(((uint32_t)r[0] << 16) | r[1]);
                if (s->raw != 0) s->raw_live = 1;
                if (s->raw_live) cal_stab_push(&s->stab, s->raw);
            }
        } else {
            s->blk_fail++;
        }
    }
    return CAL_R_OK;
}

static void end_session(cal_sess_t *s, const cal_io_t *io)
{
    io->wr(io->ctx, REG_CAL_SELECT, 0);
    s->mode = CAL_IDLE;
}

void cal_sess_stop(cal_sess_t *s, const cal_io_t *io)
{
    end_session(s, io);
    s->lo_done = s->hi_done = 0;
}

cal_res_t cal_sess_capture(cal_sess_t *s, const cal_io_t *io, int hi,
                           const char *ref_txt, int ack)
{
    float    ref;
    int16_t  x100;
    uint16_t v;

    if (s->mode == CAL_IDLE) return CAL_E_STATE;
    if (s->mode == CAL_TRIM) hi = 0;

    int pr = cal_ref_parse(ref_txt, &ref, &x100);
    if (pr == -1) return CAL_E_REF_NAN;
    if (pr == -2) return CAL_E_REF_RANGE;

    /* fresh reading / raw count for this point */
    if (cal_sess_poll(s, io) != CAL_R_OK) return CAL_E_CARD;
    if (!cal_sess_signal_ok(s)) return CAL_E_NOSIGNAL;

    if (s->mode == CAL_TWO) {
        int   other = hi ? s->lo_done : s->hi_done;
        float rl = hi ? s->ref_lo : ref, rh = hi ? ref : s->ref_hi;
        if (other) {
            if (rh - rl < 0.05f) return CAL_E_REF_ORDER;
            if (s->raw_live) {
                int32_t wl = hi ? s->raw_lo : s->raw;
                int32_t wh = hi ? s->raw : s->raw_hi;
                int c = cal_points_check(rl, wl, rh, wh);
                if (c == -2) return CAL_E_NOCHANGE;
                if (c == -3 && !(ack & CAL_ACK_REVERSED)) return CAL_W_REVERSED;
            } else {
                /* no raw count from this card: fall back to its reading,
                 * which must have moved by a fair part of the reference
                 * step (thermocouples read in deg C: at least 1 deg) */
                float d = hi ? s->reading - s->read_lo : s->read_hi - s->reading;
                float need = cal_same_unit(s->type) ? 0.2f * (rh - rl) : 1.0f;
                if (fabsf(d) < need) return CAL_E_NOCHANGE;
            }
        }
    }
    if (s->raw_live && !cal_stab_ok(&s->stab) && !(ack & CAL_ACK_UNSTABLE))
        return CAL_W_UNSTABLE;

    int reg = (s->mode == CAL_TRIM) ? REG_CAL_OFFSET
            : hi ? REG_CAL_HI : REG_CAL_LO;
    if (io->wr(io->ctx, reg, (uint16_t)x100) != 0) return CAL_E_WRITE;

    if (hi) {
        s->ref_hi = ref; s->read_hi = s->reading; s->raw_hi = s->raw; s->hi_done = 1;
    } else {
        s->ref_lo = ref; s->read_lo = s->reading; s->raw_lo = s->raw; s->lo_done = 1;
    }
    if (s->mode == CAL_TWO && !(s->lo_done && s->hi_done))
        return CAL_R_POINT;

    /* finished: the card has committed. Close the session and confirm that
     * the card now flags this channel's type as calibrated. */
    s->done_ref    = ref;
    s->done_before = s->reading;
    end_session(s, io);
    s->cal_valid = -1;
    if (io->rd(io->ctx, 3, REG_CAL_VALID + s->ch, 1, &v) == 0)
        s->cal_valid = v ? 1 : 0;
    if (s->cal_valid != 1) return CAL_E_NOTSTORED;
    return CAL_R_DONE;
}
