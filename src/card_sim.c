/* card_sim.c - see card_sim.h. PC simulator / host tests only. */
#include "card_sim.h"
#include "cal_logic.h"
#include <stdlib.h>
#include <string.h>

#define NCH    8
#define NTYPE  20

typedef struct {
    uint8_t type[NCH];
    uint16_t zero[NCH], span[NCH];
    float   input[NCH];        /* applied signal, calibration units */
    uint8_t open[NCH];
    float   p0[NTYPE], p1[NTYPE];
    uint8_t valid[NTYPE];
    int     cal_ch;            /* -1 = no session */
    int     lo_set, hi_set;
    float   lo_ref, lo_val, hi_ref, hi_val;
} card_t;

static card_t cards[CARD_SIM_CARDS];
static int    inited;
static int    noise = 150;
static int    fail_left;       /* bus transactions still to be "lost" */
static int    bitmap_on = 1;   /* 0 = model older firmware without IR 24/25 */

/* the card reloads these when a channel's type is changed */
static uint16_t def_zero(int type) { (void)type; return 0; }
static uint16_t def_span(int type) { return (uint16_t)(1000 + 10 * type); }

/* store a calibration for a type and every type sharing its group */
static void store_group(card_t *c, int ty, float p0, float p1)
{
    int g = cal_group(ty);
    for (int t = 1; t < NTYPE; t++)
        if (t == ty || (g && cal_group(t) == g)) {
            c->p0[t] = p0; c->p1[t] = p1; c->valid[t] = 1;
        }
}

/* an uncalibrated card reads a little high: +0.6 % gain, +0.2 % of span */
#define GAIN_ERR 1.006f

static float span_of(int type)
{
    const cal_type_t *t = cal_type(type);
    return t ? t->def_hi : 100.0f;
}

static float nominal(const card_t *c, int ch)       /* uncalibrated value */
{
    int ty = c->type[ch];
    return c->input[ch] * GAIN_ERR + 0.002f * span_of(ty);
}

static int32_t raw_of(const card_t *c, int ch)
{
    int ty = c->type[ch];
    float k = 6.0e6f / span_of(ty);                 /* def_hi ~ 72 % of span */
    int32_t n = noise ? (rand() % (2 * noise + 1)) - noise : 0;
    return (int32_t)(nominal(c, ch) * k) + n;
}

/* raw -> nominal value in calibration units (what the card computes) */
static float nominal_from_raw(const card_t *c, int ch, int32_t raw)
{
    return (float)raw / (6.0e6f / span_of(c->type[ch]));
}

static float reading_of(const card_t *c, int ch, int32_t raw)
{
    int ty = c->type[ch];
    float v = nominal_from_raw(c, ch, raw);
    if (c->valid[ty]) v = v * c->p0[ty] + c->p1[ty];
    if (ty >= 1 && ty <= 8) v = v / 0.041f + 25.0f; /* TC: mV -> deg C + CJC */
    return v;
}

void card_sim_reset(void)
{
    static const uint8_t def_type[NCH] = { 9, 9, 13, 13, 3, 3, 18, 13 };
    static const float   def_in[NCH]   = { 23.5f, 74.0f, 12.3f, 16.0f,
                                           7.4f, 9.6f, 3.25f, 11.2f };
    memset(cards, 0, sizeof(cards));
    bitmap_on = 1;
    fail_left = 0;
    for (int k = 0; k < CARD_SIM_CARDS; k++) {
        card_t *c = &cards[k];
        c->cal_ch = -1;
        for (int i = 0; i < NCH; i++) {
            c->type[i]  = def_type[i];
            c->input[i] = def_in[i];
            c->zero[i]  = (uint16_t)(100 + i);      /* "user" values */
            c->span[i]  = (uint16_t)(5000 + i);
        }
        for (int t = 0; t < NTYPE; t++) { c->p0[t] = 1.0f; c->p1[t] = 0.0f; }
    }
    inited = 1;
}

static card_t *get(int card)
{
    if (!inited) card_sim_reset();
    if (card < 0 || card >= CARD_SIM_CARDS) return NULL;
    return &cards[card];
}

static uint16_t status_of(const card_t *c, int ch)
{
    int ty = c->type[ch];
    uint16_t s = 0;
    if (ty == 0)        s |= 0x0020;
    else if (c->open[ch]) s |= 0x0002;
    if (ty && !c->valid[ty]) s |= 0x0010;
    return s;
}

int card_sim_read(int card, int fc, int addr, int n, uint16_t *out)
{
    card_t *c = get(card);
    if (!c || n < 1 || n > 32) return -1;
    if (fail_left > 0) { fail_left--; return -1; }

    /* one sample per channel for the whole request, as on the real card:
     * both words of a float (and the raw count) come from the same scan */
    int32_t raw[NCH];
    for (int i = 0; i < NCH; i++) raw[i] = raw_of(c, i);

    for (int i = 0; i < n; i++) {
        int a = addr + i;
        uint16_t v = 0;
        if (fc == 3) {
            if (a < NCH)                    v = c->type[a];
            else if (a >= 72 && a < 80)     v = c->zero[a - 72];
            else if (a >= 96 && a < 104)    v = c->span[a - 96];
            else if (a >= 152 && a < 160)   v = c->type[a - 152] ? c->valid[c->type[a - 152]] : 0;
            else if (a == 160)              v = c->cal_ch >= 0 ? (uint16_t)((c->cal_ch + 1) * 1000 + c->type[c->cal_ch]) : 0;
            else if (a == 161)              v = c->cal_ch >= 0 ? (uint16_t)(int16_t)(raw[c->cal_ch] / 1000) : 0;
        } else if (fc == 4) {
            if (a < NCH) {
                v = c->open[a] ? 32767 : (uint16_t)(int16_t)(reading_of(c, a, raw[a]) * 10.0f);
            } else if (a == 8) {
                v = 250;
            } else if (a == 9 || a == 10) {
                int32_t r = c->cal_ch >= 0 ? raw[c->cal_ch] : 0;
                v = (a == 9) ? (uint16_t)((uint32_t)r >> 16) : (uint16_t)((uint32_t)r & 0xFFFF);
            } else if (a >= 16 && a < 24) {
                v = status_of(c, a - 16);
            } else if (a == 24 || a == 25) {
                uint32_t m = 0;
                for (int t = 1; t < NTYPE; t++) if (c->valid[t]) m |= 1u << t;
                if (!bitmap_on) m = 0;
                v = (a == 24) ? (uint16_t)(m & 0xFFFF) : (uint16_t)(m >> 16);
            } else if (a >= 50 && a < 66) {
                int ch = (a - 50) / 2;
                union { uint32_t u; float f; } f;
                f.f = c->open[ch] ? 0.0f : reading_of(c, ch, raw[ch]);
                v = ((a - 50) & 1) ? (uint16_t)(f.u & 0xFFFF) : (uint16_t)(f.u >> 16);
            }
        } else {
            return -1;
        }
        out[i] = v;
    }
    return 0;
}

static void commit(card_t *c)
{
    if (!c->lo_set || !c->hi_set || c->cal_ch < 0) return;
    float den = c->hi_val - c->lo_val;
    if (den > -1e-9f && den < 1e-9f) return;
    int ty = c->type[c->cal_ch];
    float p0 = (c->hi_ref - c->lo_ref) / den;
    store_group(c, ty, p0, c->lo_ref - c->lo_val * p0);
    c->lo_set = c->hi_set = 0;
}

int card_sim_write(int card, int addr, uint16_t val)
{
    card_t *c = get(card);
    if (!c) return -1;
    if (fail_left > 0) { fail_left--; return -1; }

    if (addr < NCH) {
        if (val > CAL_TYPE_MAX) return 0;
        if (c->type[addr] != val) {
            if (c->cal_ch == addr) c->cal_ch = -1;
            c->type[addr] = (uint8_t)val;
            c->zero[addr] = def_zero((int)val);     /* like the card */
            c->span[addr] = def_span((int)val);
        }
        return 0;
    }
    if (addr >= 72 && addr < 80)  { c->zero[addr - 72] = val; return 0; }
    if (addr >= 96 && addr < 104) { c->span[addr - 96] = val; return 0; }
    if (addr == 160) {
        if (val == 0) c->cal_ch = -1;
        else {
            int ch = (int)(val / 1000) - 1;
            c->cal_ch = (ch >= 0 && ch < NCH) ? ch : -1;
            c->lo_set = c->hi_set = 0;
        }
        return 0;
    }
    if (addr == 162 || addr == 163) {
        if (c->cal_ch < 0) return 0;                 /* ignored, like the card */
        float ref = (float)(int16_t)val / 100.0f;
        float nom = nominal_from_raw(c, c->cal_ch, raw_of(c, c->cal_ch));
        if (addr == 163) { c->hi_ref = ref; c->hi_val = nom; c->hi_set = 1; }
        else             { c->lo_ref = ref; c->lo_val = nom; c->lo_set = 1; }
        commit(c);
        return 0;
    }
    if (addr == 165) {
        if (c->cal_ch < 0) return 0;
        int ty = c->type[c->cal_ch];
        float ref = (float)(int16_t)val / 100.0f;
        float nom = nominal_from_raw(c, c->cal_ch, raw_of(c, c->cal_ch));
        float g = c->valid[ty] ? c->p0[ty] : 1.0f;
        store_group(c, ty, g, ref - nom * g);
        return 0;
    }
    return 0;
}

void card_sim_set_type(int card, int ch, int type)
{
    card_t *c = get(card);
    if (c && ch >= 0 && ch < NCH && type >= 0 && type <= CAL_TYPE_MAX)
        c->type[ch] = (uint8_t)type;
}

void card_sim_set_input(int card, int ch, float value)
{
    card_t *c = get(card);
    if (c && ch >= 0 && ch < NCH) c->input[ch] = value;
}

void card_sim_set_open(int card, int ch, int open)
{
    card_t *c = get(card);
    if (c && ch >= 0 && ch < NCH) c->open[ch] = open ? 1 : 0;
}

void card_sim_set_noise(int counts) { noise = counts < 0 ? 0 : counts; }
void card_sim_set_bitmap(int on)    { bitmap_on = on ? 1 : 0; }
void card_sim_fail(int n)           { fail_left = n < 0 ? 0 : n; }

float card_sim_reading(int card, int ch)
{
    card_t *c = get(card);
    if (!c || ch < 0 || ch >= NCH) return 0.0f;
    int n = noise; noise = 0;
    float v = reading_of(c, ch, raw_of(c, ch));
    noise = n;
    return v;
}

int card_sim_cal_valid(int card, int type)
{
    card_t *c = get(card);
    return (c && type > 0 && type < NTYPE) ? c->valid[type] : 0;
}

int card_sim_selected(int card)
{
    card_t *c = get(card);
    return c ? c->cal_ch : -1;
}
