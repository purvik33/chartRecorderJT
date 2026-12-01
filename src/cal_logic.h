/* cal_logic.h - input-card calibration rules, free of any UI / bus code so
 * they can be unit-tested on the PC.
 *
 * The card (iAI_U8 / iUAI_8CH) calibrates ONE channel at a time and applies
 * the result to every channel of that card set to the SAME input type. The
 * type is always the channel's configured type - the type digits written to
 * the select register are ignored by the card - so to calibrate a type the
 * channel is first put on that type (see cal_type_set). References are written as
 * signed int16 x100, in the card's calibration unit:
 *   thermocouples and mV inputs -> mV      RTD -> deg C
 *   mA inputs -> mA    V inputs -> V       resistance -> ohm */
#ifndef CAL_LOGIC_H
#define CAL_LOGIC_H

#include <stdint.h>

#define CAL_REF_MAX   327.67f     /* int16 x100 limit of the card protocol */
#define CAL_TYPE_MAX  19

typedef struct {
    const char *ref_unit;    /* unit the reference is entered in (on screen)  */
    const char *read_unit;   /* unit of the card's live reading  (on screen)  */
    const char *ref_log;     /* same units, plain ASCII, for the audit trail  */
    const char *read_log;
    float       def_lo;      /* suggested LOW / HIGH reference points         */
    float       def_hi;
    const char *source;      /* what to connect                               */
} cal_type_t;

/* rules for an input type code (1..19); NULL for 0 (channel off) / invalid */
const cal_type_t *cal_type(int type);

/* 1 when the reference and the live reading use the same unit, so the
 * error "reading - reference" is meaningful (not the case for thermocouples:
 * reference in mV, reading in deg C) */
int cal_same_unit(int type);

/* Parse a reference typed by the user.
 * 0 = ok (ref and x100 filled), -1 = not a number, -2 = outside +/-327.67 */
int cal_ref_parse(const char *txt, float *ref, int16_t *x100);

/* decode the card's float PV (two input registers, high word first).
 * *ok = 0 when the value is not a usable number */
float cal_float_from_regs(uint16_t hi, uint16_t lo, int *ok);

/* ---- input stability: the card captures a point from the live signal, so
 * the signal must have settled first ---- */
#define CAL_STAB_N 6
typedef struct {
    int32_t s[CAL_STAB_N];
    int     n;        /* samples held (0..CAL_STAB_N) */
    int     head;
} cal_stab_t;

void cal_stab_reset(cal_stab_t *st);
void cal_stab_push(cal_stab_t *st, int32_t raw);
/* 1 = settled, 0 = still changing / not enough samples yet */
int  cal_stab_ok(const cal_stab_t *st);

/* Check the two points of a 2-point calibration before the second one is
 * sent (the card commits as soon as it has both, so this is the last chance
 * to stop a bad calibration):
 *  0 ok, -1 HIGH reference is not above the LOW one, -2 the input did not
 *  change between the points, -3 the input went DOWN from LOW to HIGH
 *  (references probably swapped) */
int cal_points_check(float ref_lo, int32_t raw_lo, float ref_hi, int32_t raw_hi);

/* ---- calibration session: the whole sequence against one card, through
 * two bus callbacks, so it runs unchanged on the recorder (Modbus) and in
 * the host tests (simulated card) ---- */
typedef struct {
    int (*rd)(void *ctx, int fc, int addr, int n, uint16_t *out);  /* 0 = ok */
    int (*wr)(void *ctx, int addr, uint16_t val);                  /* 0 = ok */
    void *ctx;
} cal_io_t;

enum { CAL_IDLE = 0, CAL_TWO = 1, CAL_TRIM = 2 };

typedef enum {
    CAL_R_OK    = 0,
    CAL_R_POINT = 1,          /* point captured - the other one is still needed */
    CAL_R_DONE  = 2,          /* calibration stored on the card                 */
    CAL_E_STATE     = -1,     /* not allowed in the current state               */
    CAL_E_REF_NAN   = -2,     /* reference is not a number                      */
    CAL_E_REF_RANGE = -3,     /* reference outside +/-327.67                    */
    CAL_E_NOSIGNAL  = -4,     /* input open / out of range / no reading         */
    CAL_E_REF_ORDER = -5,     /* HIGH reference not above LOW reference         */
    CAL_E_NOCHANGE  = -6,     /* input did not change between the two points    */
    CAL_E_WRITE     = -7,     /* card did not acknowledge the write             */
    CAL_E_NOTSTORED = -8,     /* card did not flag the type as calibrated       */
    CAL_E_CARD      = -9,     /* card not responding                            */
    CAL_E_OFF       = -10,    /* channel is switched off (type 0)               */
    CAL_W_UNSTABLE  = -20,    /* soft: input still changing                     */
    CAL_W_REVERSED  = -21     /* soft: input went down from LOW to HIGH         */
} cal_res_t;

/* soft warnings the operator has acknowledged (press again to go on) */
#define CAL_ACK_UNSTABLE 1
#define CAL_ACK_REVERSED 2

typedef struct {
    int      mode;            /* CAL_IDLE / CAL_TWO / CAL_TRIM                  */
    int      ch;              /* 0-based channel                                */
    int      type;            /* input type read from the card; 0 off, -1 unknown */
    int      cal_valid;       /* card's calibrated flag for the channel; -1 unknown */
    int      lo_done, hi_done;
    float    ref_lo, ref_hi;      /* references as sent                         */
    float    read_lo, read_hi;    /* card reading when each point was captured  */
    int32_t  raw_lo, raw_hi;
    /* live values, refreshed by cal_sess_poll() */
    float    reading;  int reading_ok;
    unsigned status;              /* card status flags of the channel           */
    int32_t  raw;      int raw_live;
    cal_stab_t stab;
    int      blk_fail;            /* consecutive failed raw/status block reads  */
    /* result of the last completed calibration (for the as-left check) */
    float    done_ref, done_before;
} cal_sess_t;

/* pick the channel: reads its input type and calibrated flag from the card */
cal_res_t cal_sess_select(cal_sess_t *s, const cal_io_t *io, int ch);
cal_res_t cal_sess_start(cal_sess_t *s, const cal_io_t *io, int mode);
/* refresh the live reading / raw count / status (call about twice a second) */
cal_res_t cal_sess_poll(cal_sess_t *s, const cal_io_t *io);
/* capture a point. hi: 0 = LOW (or the trim point in CAL_TRIM), 1 = HIGH.
 * ack = CAL_ACK_* bits of soft warnings already confirmed by the operator. */
cal_res_t cal_sess_capture(cal_sess_t *s, const cal_io_t *io, int hi,
                           const char *ref_txt, int ack);
/* abandon the session: the card keeps its previous calibration */
void      cal_sess_stop(cal_sess_t *s, const cal_io_t *io);
/* 1 when the channel has a usable live signal */
int       cal_sess_signal_ok(const cal_sess_t *s);

/* ---- calibrating every input type on ONE channel -------------------------
 * The card (iUAI_8CH app_main.c: cal_store_type) keeps one calibration per
 * input type in flash and every channel set to that type uses it. So the
 * factory procedure is: put CH1 on a type, calibrate, next type. Types that
 * share an amplifier path share one calibration (channel_cal.c: cal_group). */

/* sharing group of a type, 0 = none (off / invalid) */
int cal_group(int type);
/* the OTHER types covered by a calibration of `type`; returns how many */
int cal_group_others(int type, int *out, int max);

/* Does this card keep calibration per input type?
 *  CAL_MEM_YES     its calibrated-types bitmap (IR 24/25) is in use
 *  CAL_MEM_UNKNOWN nothing is calibrated yet, cannot tell
 *  CAL_MEM_NO      a channel is calibrated but the bitmap does not show its
 *                  type: older firmware that stores calibration per CHANNEL
 *                  and drops it when the channel's type is changed */
enum { CAL_MEM_UNKNOWN = 0, CAL_MEM_YES = 1, CAL_MEM_NO = 2 };
int cal_types_read(const cal_io_t *io, unsigned *bitmap);

/* The calibration channel's own (service) configuration. Changing a
 * channel's type makes the card reload the default zero / span, so all
 * three are remembered and put back afterwards. */
typedef struct {
    int      saved;
    int      ch;
    int      type;
    uint16_t zero, span;
} cal_home_t;

cal_res_t cal_home_save(cal_home_t *h, const cal_io_t *io, int ch);
/* put the channel on `type` (1..19) for calibration; read back to confirm */
cal_res_t cal_type_set(const cal_io_t *io, int ch, int type);
/* CAL_R_OK = the channel is (back) on its service configuration */
cal_res_t cal_home_restore(const cal_home_t *h, const cal_io_t *io);

/* The service configuration is also kept in a small file while the channel
 * is on another type, so a power cut in the middle of a calibration cannot
 * leave the channel on the wrong type. 0 = ok */
int cal_home_store(const char *path, int card, const cal_home_t *h);
int cal_home_load(const char *path, int *card, cal_home_t *h);

#endif
