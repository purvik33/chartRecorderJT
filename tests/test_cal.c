/* test_cal.c - host tests for the input calibration logic.
 * Runs the recorder's real calibration sequence (src/cal_logic.c) against a
 * software model of the input card (src/card_sim.c).
 *
 *   gcc -Isrc tests/test_cal.c src/cal_logic.c src/card_sim.c -lm -o test_cal
 */
#include "cal_logic.h"
#include "card_sim.h"
#include "comm.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

static int n_ok, n_fail;
#define CHECK(c) do { if (c) n_ok++; else { n_fail++; \
    printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define NEAR(a, b, tol) (fabs((double)(a) - (double)(b)) <= (tol))

/* ---- bus glue: card 0 of the simulator, with fault injection ---- */
static int fail_rd, fail_wr, fail_blk;
static int last_wr_addr, last_wr_val, n_wr;

static int io_rd(void *ctx, int fc, int addr, int n, uint16_t *out)
{
    (void)ctx;
    if (fail_rd) return -1;
    if (fail_blk && fc == 4 && addr == IR_CAL_RAW) return -1;
    return card_sim_read(0, fc, addr, n, out);
}
static int io_wr(void *ctx, int addr, uint16_t val)
{
    (void)ctx;
    if (fail_wr) return -1;
    last_wr_addr = addr; last_wr_val = (int16_t)val; n_wr++;
    return card_sim_write(0, addr, val);
}
static const cal_io_t io = { io_rd, io_wr, NULL };

static void settle(cal_sess_t *s) { for (int i = 0; i < 8; i++) cal_sess_poll(s, &io); }

static void fresh(void)
{
    card_sim_reset();
    card_sim_set_noise(100);
    fail_rd = fail_wr = fail_blk = 0;
    n_wr = 0;
}

/* ---- units, references, helpers ---- */
static void test_tables(void)
{
    CHECK(cal_type(0) == NULL);
    CHECK(cal_type(20) == NULL);
    CHECK(cal_type(-1) == NULL);
    for (int t = 1; t <= CAL_TYPE_MAX; t++) {
        const cal_type_t *c = cal_type(t);
        CHECK(c != NULL);
        if (!c) continue;
        CHECK(c->ref_unit && c->read_unit && c->ref_log && c->read_log && c->source);
        CHECK(c->def_hi > c->def_lo);
        CHECK(c->def_hi <= CAL_REF_MAX && c->def_lo >= -CAL_REF_MAX);
    }
    /* thermocouples are calibrated in mV but read in deg C */
    for (int t = 1; t <= 8; t++) {
        CHECK(!strcmp(cal_type(t)->ref_log, "mV"));
        CHECK(!strcmp(cal_type(t)->read_log, "degC"));
        CHECK(!cal_same_unit(t));
    }
    for (int t = 9; t <= 11; t++)  CHECK(!strcmp(cal_type(t)->ref_log, "degC"));
    CHECK(!strcmp(cal_type(12)->ref_log, "mA") && !strcmp(cal_type(13)->ref_log, "mA"));
    CHECK(!strcmp(cal_type(14)->ref_log, "ohm"));
    for (int t = 15; t <= 17; t++) CHECK(!strcmp(cal_type(t)->ref_log, "mV"));
    CHECK(!strcmp(cal_type(18)->ref_log, "V") && !strcmp(cal_type(19)->ref_log, "V"));
    for (int t = 9; t <= 19; t++)  CHECK(cal_same_unit(t));
    /* thermocouple suggestions stay inside each range's amplifier span */
    CHECK(cal_type(5)->def_hi <= 16);    /* B: 16 mV  */
    CHECK(cal_type(4)->def_hi <= 32);    /* T: 32 mV  */
    CHECK(cal_type(3)->def_hi <= 64);    /* K: 64 mV  */
}

static void test_ref_parse(void)
{
    float r; int16_t x;
    CHECK(cal_ref_parse("0", &r, &x) == 0 && x == 0);
    CHECK(cal_ref_parse("300", &r, &x) == 0 && x == 30000 && NEAR(r, 300, 1e-4));
    CHECK(cal_ref_parse("20.00", &r, &x) == 0 && x == 2000);
    CHECK(cal_ref_parse("-10.5", &r, &x) == 0 && x == -1050);
    CHECK(cal_ref_parse("4.005", &r, &x) == 0 && (x == 400 || x == 401));
    CHECK(cal_ref_parse(" 12.5 ", &r, &x) == 0 && x == 1250);
    CHECK(cal_ref_parse("327.67", &r, &x) == 0 && x == 32767);
    CHECK(cal_ref_parse("-327.67", &r, &x) == 0 && x == -32767);
    /* the old page sent these as a wrapped int16 - they must be refused */
    CHECK(cal_ref_parse("327.68", &r, &x) == -2);
    CHECK(cal_ref_parse("400", &r, &x) == -2);
    CHECK(cal_ref_parse("1000", &r, &x) == -2);
    CHECK(cal_ref_parse("-500", &r, &x) == -2);
    CHECK(cal_ref_parse("", &r, &x) == -1);
    CHECK(cal_ref_parse(NULL, &r, &x) == -1);
    CHECK(cal_ref_parse("-", &r, &x) == -1);
    CHECK(cal_ref_parse(".", &r, &x) == -1);
    CHECK(cal_ref_parse("1.2.3", &r, &x) == -1);
    CHECK(cal_ref_parse("12a", &r, &x) == -1);
    CHECK(cal_ref_parse("nan", &r, &x) == -1);
    CHECK(cal_ref_parse("inf", &r, &x) == -1);
}

static void test_helpers(void)
{
    int ok;
    union { uint32_t u; float f; } v;
    v.f = 123.456f;
    CHECK(NEAR(cal_float_from_regs((uint16_t)(v.u >> 16), (uint16_t)v.u, &ok), 123.456, 1e-3) && ok);
    v.f = -0.25f;
    CHECK(NEAR(cal_float_from_regs((uint16_t)(v.u >> 16), (uint16_t)v.u, &ok), -0.25, 1e-6) && ok);
    cal_float_from_regs(0x7FC0, 0x0000, &ok);  CHECK(!ok);      /* NaN  */
    cal_float_from_regs(0x7F80, 0x0000, &ok);  CHECK(!ok);      /* +inf */
    cal_float_from_regs(0x4A00, 0x0000, &ok);  CHECK(!ok);      /* 2e6: absurd */

    cal_stab_t st;
    cal_stab_reset(&st);
    CHECK(!cal_stab_ok(&st));
    for (int i = 0; i < 3; i++) cal_stab_push(&st, 1000000 + i);
    CHECK(!cal_stab_ok(&st));                       /* too few samples */
    cal_stab_push(&st, 1000100);
    CHECK(cal_stab_ok(&st));
    cal_stab_push(&st, 1050000);                    /* input stepped */
    CHECK(!cal_stab_ok(&st));
    for (int i = 0; i < CAL_STAB_N; i++) cal_stab_push(&st, 1050000 + 10 * i);
    CHECK(cal_stab_ok(&st));                        /* settled again */

    CHECK(cal_points_check(0, 100000, 100, 6000000) == 0);
    CHECK(cal_points_check(100, 100000, 100, 6000000) == -1);
    CHECK(cal_points_check(100, 100000, 0, 6000000) == -1);
    CHECK(cal_points_check(0, 100000, 100, 100500) == -2);
    CHECK(cal_points_check(0, 6000000, 100, 100000) == -3);
}

/* ---- full sequences against the simulated card ---- */
static void run_two_point(int ch, int type, float lo, float hi, const char *slo,
                          const char *shi, int hi_first)
{
    cal_sess_t s;
    fresh();
    card_sim_set_type(0, ch, type);
    CHECK(cal_sess_select(&s, &io, ch) == CAL_R_OK);
    CHECK(s.type == type && s.cal_valid == 0);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    CHECK(card_sim_selected(0) == ch);
    CHECK(last_wr_addr == REG_CAL_SELECT && last_wr_val == (ch + 1) * 1000 + type);

    if (!hi_first) {
        card_sim_set_input(0, ch, lo); settle(&s);
        CHECK(cal_sess_capture(&s, &io, 0, slo, 0) == CAL_R_POINT);
        CHECK(!card_sim_cal_valid(0, type));        /* one point changes nothing */
        card_sim_set_input(0, ch, hi); settle(&s);
        CHECK(cal_sess_capture(&s, &io, 1, shi, 0) == CAL_R_DONE);
    } else {
        card_sim_set_input(0, ch, hi); settle(&s);
        CHECK(cal_sess_capture(&s, &io, 1, shi, 0) == CAL_R_POINT);
        CHECK(!card_sim_cal_valid(0, type));
        card_sim_set_input(0, ch, lo); settle(&s);
        CHECK(cal_sess_capture(&s, &io, 0, slo, 0) == CAL_R_DONE);
    }
    CHECK(card_sim_cal_valid(0, type) == 1);
    CHECK(s.cal_valid == 1 && s.mode == CAL_IDLE);
    CHECK(card_sim_selected(0) == -1);              /* session closed on the card */

    /* the card now reads the references (cal units; thermocouples in mV are
     * checked through the model's mV -> deg C mapping) */
    float tol = (hi - lo) * 0.0005f + 0.01f;
    float k = (type >= 1 && type <= 8) ? 1.0f / 0.041f : 1.0f;
    float o = (type >= 1 && type <= 8) ? 25.0f : 0.0f;
    card_sim_set_input(0, ch, lo);
    CHECK(NEAR(card_sim_reading(0, ch), lo * k + o, tol * k));
    card_sim_set_input(0, ch, hi);
    CHECK(NEAR(card_sim_reading(0, ch), hi * k + o, tol * k));
    card_sim_set_input(0, ch, (lo + hi) / 2);
    CHECK(NEAR(card_sim_reading(0, ch), (lo + hi) / 2 * k + o, tol * k));
}

static void test_two_point(void)
{
    run_two_point(0, 9,  0, 300, "0", "300", 0);        /* Pt-100, deg C  */
    run_two_point(2, 13, 4, 20,  "4", "20", 0);         /* 4-20 mA        */
    run_two_point(4, 3,  0, 50,  "0", "50", 0);         /* TC K in mV     */
    run_two_point(5, 5,  0, 12,  "0", "12", 0);         /* TC B in mV     */
    run_two_point(6, 19, 0, 10,  "0.00", "10.00", 0);   /* 0-10 V         */
    run_two_point(7, 14, 0, 300, "0", "300", 0);        /* resistance     */
    run_two_point(1, 15, -10, 50, "-10", "50", 0);      /* mV, negative   */
    run_two_point(3, 9,  0, 300, "0", "300", 1);        /* HIGH first     */
}

/* the type typed into the select register is never trusted: the channel's
 * own type is calibrated, and only channels of that same type follow */
static void test_sharing(void)
{
    cal_sess_t s;
    fresh();
    /* card default: CH1,CH2 Pt-100; CH3,CH4 4-20 mA; CH5,CH6 TC K */
    card_sim_set_input(0, 1, 100.0f);
    card_sim_set_input(0, 2, 12.0f);
    float mA_before = card_sim_reading(0, 2);
    CHECK(!NEAR(card_sim_reading(0, 1), 100.0, 0.05));  /* uncalibrated error */

    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    card_sim_set_input(0, 0, 0);   settle(&s);
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_R_POINT);
    card_sim_set_input(0, 0, 300); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_R_DONE);

    CHECK(NEAR(card_sim_reading(0, 1), 100.0, 0.2));    /* CH2, same type: fixed */
    CHECK(NEAR(card_sim_reading(0, 2), mA_before, 1e-6)); /* mA channel untouched */
    CHECK(card_sim_cal_valid(0, 9) && !card_sim_cal_valid(0, 13));

    /* the card reports CH2 calibrated too, CH3 not */
    CHECK(cal_sess_select(&s, &io, 1) == CAL_R_OK && s.cal_valid == 1);
    CHECK(cal_sess_select(&s, &io, 2) == CAL_R_OK && s.cal_valid == 0);
}

static void test_trim(void)
{
    cal_sess_t s;
    fresh();
    card_sim_set_input(0, 0, 0.0f);
    CHECK(!NEAR(card_sim_reading(0, 0), 0.0, 0.05));
    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    CHECK(cal_sess_start(&s, &io, CAL_TRIM) == CAL_R_OK);
    settle(&s);
    float before = s.reading;
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_R_DONE);
    CHECK(last_wr_addr == REG_CAL_SELECT);              /* session closed */
    CHECK(NEAR(s.done_before, before, 0.05) && NEAR(s.done_ref, 0, 1e-6));
    CHECK(NEAR(card_sim_reading(0, 0), 0.0, 0.02));
    CHECK(s.mode == CAL_IDLE && s.cal_valid == 1 && card_sim_selected(0) == -1);

    /* a trim after a 2-point calibration keeps the gain */
    fresh();
    CHECK(cal_sess_select(&s, &io, 2) == CAL_R_OK);     /* 4-20 mA */
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    card_sim_set_input(0, 2, 4);  settle(&s);
    CHECK(cal_sess_capture(&s, &io, 0, "4", 0) == CAL_R_POINT);
    card_sim_set_input(0, 2, 20); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 1, "20", 0) == CAL_R_DONE);
    CHECK(cal_sess_start(&s, &io, CAL_TRIM) == CAL_R_OK);
    card_sim_set_input(0, 2, 12); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 1, "12.10", 0) == CAL_R_DONE);  /* hi flag ignored */
    CHECK(last_wr_addr == REG_CAL_SELECT);
    card_sim_set_input(0, 2, 12);
    CHECK(NEAR(card_sim_reading(0, 2), 12.10, 0.02));
    card_sim_set_input(0, 2, 20);
    CHECK(NEAR(card_sim_reading(0, 2), 20.10, 0.03));   /* same shift, gain kept */
}

static void test_refusals(void)
{
    cal_sess_t s;

    /* nothing may be written before a session is started */
    fresh();
    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    n_wr = 0;
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_E_STATE);
    CHECK(n_wr == 0);

    /* bad references never reach the card */
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    settle(&s);
    n_wr = 0;
    CHECK(cal_sess_capture(&s, &io, 0, "", 0) == CAL_E_REF_NAN);
    CHECK(cal_sess_capture(&s, &io, 0, "abc", 0) == CAL_E_REF_NAN);
    CHECK(cal_sess_capture(&s, &io, 0, "400", 0) == CAL_E_REF_RANGE);
    CHECK(cal_sess_capture(&s, &io, 1, "850", 0) == CAL_E_REF_RANGE);
    CHECK(n_wr == 0 && !s.lo_done && !s.hi_done);

    /* open sensor: no capture */
    card_sim_set_open(0, 0, 1); settle(&s);
    CHECK(!cal_sess_signal_ok(&s));
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_E_NOSIGNAL);
    CHECK(n_wr == 0);
    card_sim_set_open(0, 0, 0);

    /* same input left connected for both points -> refused, card unchanged */
    card_sim_set_input(0, 0, 0); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_R_POINT);
    settle(&s);
    n_wr = 0;
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_E_NOCHANGE);
    CHECK(n_wr == 0 && !card_sim_cal_valid(0, 9) && !s.hi_done);

    /* HIGH reference not above LOW */
    card_sim_set_input(0, 0, 300); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 1, "0", 0) == CAL_E_REF_ORDER);
    CHECK(cal_sess_capture(&s, &io, 1, "-5", 0) == CAL_E_REF_ORDER);
    CHECK(n_wr == 0 && !card_sim_cal_valid(0, 9));
    /* ...and it still completes once the reference is right */
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_R_DONE);

    /* references swapped at the terminals: warned, goes on only if confirmed */
    fresh();
    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    card_sim_set_input(0, 0, 300); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_R_POINT);
    card_sim_set_input(0, 0, 0); settle(&s);
    n_wr = 0;
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_W_REVERSED);
    CHECK(n_wr == 0 && !card_sim_cal_valid(0, 9));
    CHECK(cal_sess_capture(&s, &io, 1, "300", CAL_ACK_REVERSED) == CAL_R_DONE);

    /* input still moving: warned, goes on only if confirmed */
    fresh();
    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    card_sim_set_input(0, 0, 0); settle(&s);
    card_sim_set_input(0, 0, 5);                    /* just stepped */
    n_wr = 0;
    CHECK(cal_sess_capture(&s, &io, 0, "5", 0) == CAL_W_UNSTABLE);
    CHECK(n_wr == 0 && !s.lo_done);
    CHECK(cal_sess_capture(&s, &io, 0, "5", CAL_ACK_UNSTABLE) == CAL_R_POINT);

    /* stopping half way leaves the card as it was */
    cal_sess_stop(&s, &io);
    CHECK(s.mode == CAL_IDLE && card_sim_selected(0) == -1);
    CHECK(!card_sim_cal_valid(0, 9) && !s.lo_done);
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_E_STATE);

    /* channel switched off */
    fresh();
    card_sim_set_type(0, 3, 0);
    CHECK(cal_sess_select(&s, &io, 3) == CAL_E_OFF);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_E_OFF);
    CHECK(card_sim_selected(0) == -1);
    CHECK(cal_sess_select(&s, &io, 8) == CAL_E_STATE);
    CHECK(cal_sess_select(&s, &io, -1) == CAL_E_STATE);
}

/* the old page reported "COMPLETE" after a lone HIGH capture whenever the
 * card had been calibrated before */
static void test_no_false_complete(void)
{
    cal_sess_t s;
    fresh();
    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    card_sim_set_input(0, 0, 0);   settle(&s);
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_R_POINT);
    card_sim_set_input(0, 0, 300); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_R_DONE);

    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK && s.cal_valid == 1);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    settle(&s);
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_R_POINT);   /* not DONE */
    CHECK(s.mode == CAL_TWO && card_sim_selected(0) == 0);
}

static void test_bus_faults(void)
{
    cal_sess_t s;
    fresh();
    fail_rd = 1;
    CHECK(cal_sess_select(&s, &io, 0) == CAL_E_CARD && s.type == -1);
    CHECK(cal_sess_poll(&s, &io) == CAL_E_STATE);
    fail_rd = 0;

    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    fail_wr = 1;
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_E_WRITE && s.mode == CAL_IDLE);
    fail_wr = 0;
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_E_STATE);  /* already running */
    settle(&s);

    fail_rd = 1;
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_E_CARD && !s.lo_done);
    fail_rd = 0;
    settle(&s);
    fail_wr = 1;
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_E_WRITE && !s.lo_done);
    fail_wr = 0;
    CHECK(!card_sim_cal_valid(0, 9));

    /* a card that cannot give the raw count still calibrates; the page just
     * loses the stability indicator and stops asking after 3 failures */
    fresh();
    fail_blk = 1;
    CHECK(cal_sess_select(&s, &io, 0) == CAL_R_OK);
    CHECK(cal_sess_start(&s, &io, CAL_TWO) == CAL_R_OK);
    card_sim_set_input(0, 0, 0); settle(&s);
    CHECK(s.blk_fail == 3 && !s.raw_live && s.reading_ok);
    CHECK(cal_sess_capture(&s, &io, 0, "0", 0) == CAL_R_POINT);
    /* same input again: still refused, from the reading instead of the count */
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_E_NOCHANGE);
    CHECK(!card_sim_cal_valid(0, 9));
    card_sim_set_input(0, 0, 300); settle(&s);
    CHECK(cal_sess_capture(&s, &io, 1, "300", 0) == CAL_R_DONE);
    card_sim_set_input(0, 0, 150);
    CHECK(NEAR(card_sim_reading(0, 0), 150.0, 0.2));
}

int main(void)
{
    test_tables();
    test_ref_parse();
    test_helpers();
    test_two_point();
    test_sharing();
    test_trim();
    test_refusals();
    test_no_false_complete();
    test_bus_faults();
    printf("\n%d checks passed, %d failed\n", n_ok, n_fail);
    return n_fail ? 1 : 0;
}
