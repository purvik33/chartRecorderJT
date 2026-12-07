/* scr_digital.c - home screen: 4x2 grid of channel value tiles.
 *
 * Double tap a tile: that channel goes BIG and the other seven shrink and
 * arrange themselves round it, the way a camera viewer shows one camera
 * large with the rest beside and below it:
 *
 *     +-----------------------+-------+
 *     |                       |  s0   |
 *     |         BIG           +-------+
 *     |      (3 x 3 cells)    |  s1   |
 *     |                       +-------+
 *     |                       |  s2   |
 *     +-------+-------+-------+-------+
 *     |  s3   |  s4   |  s5   |  s6   |
 *     +-------+-------+-------+-------+
 *
 * Double tap a small tile: it becomes the big one. Double tap the big
 * tile (or press its close button): back to the normal 4x2 screen.
 * A single tap does nothing. */
#include "ui.h"
#include "data_model.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    lv_obj_t *tile;
    lv_obj_t *lbl_tag;
    lv_obj_t *lbl_sensor;
    lv_obj_t *lbl_value;
    lv_obj_t *lbl_unit;
    lv_obj_t *lbl_sp_l;    /* alarm setpoint L: bottom left  */
    lv_obj_t *lbl_sp_h;    /* alarm setpoint H: bottom right */
    lv_obj_t *btn_back;    /* "back to all channels", big tile only */
} tile_t;

static tile_t tiles[CH_PER_GROUP];
static bool built;

/* ---- one channel enlarged ---------------------------------------------- */

enum { TM_NORMAL = 0, TM_BIG, TM_SMALL };

#define TILE_W   188           /* normal 4x2 tile */
#define TILE_H   178
#define GRID_GAP 8
#define DTAP_MS  500           /* two taps on one tile within this = double */

/* position in the group (0..7) of the enlarged tile, -1 = normal screen.
 * Kept while the operator looks at other screens or groups; not stored. */
static int focus = -1;

static int      tap_tile = -1; /* last tapped tile and when */
static uint32_t tap_tick;

static int tile_mode(int i)
{
    if (focus < 0) return TM_NORMAL;
    return i == focus ? TM_BIG : TM_SMALL;
}

/* fonts, paddings and label places for one tile in the given mode */
static void tile_style(tile_t *t, int mode)
{
    const lv_font_t *f_small = mode == TM_BIG ? &font_units_16 : &font_units_12;

    lv_obj_set_style_pad_all(t->tile, mode == TM_BIG ? 14 :
                                      mode == TM_SMALL ? 6 : 10, 0);
    lv_obj_set_style_text_font(t->lbl_tag, f_small, 0);
    lv_obj_set_style_text_font(t->lbl_sensor, f_small, 0);
    lv_obj_set_style_text_font(t->lbl_sp_l, f_small, 0);
    lv_obj_set_style_text_font(t->lbl_sp_h, f_small, 0);
    lv_obj_align(t->lbl_tag, LV_ALIGN_TOP_LEFT, 0, 0);
    /* the big tile keeps its top right corner for the back button */
    lv_obj_align(t->lbl_sensor, LV_ALIGN_TOP_RIGHT,
                 mode == TM_BIG ? -56 : 0, mode == TM_BIG ? 6 : 0);

    switch (mode) {
    case TM_BIG:
        lv_obj_set_style_text_font(t->lbl_value, &font_value_96, 0);
        lv_obj_set_style_text_font(t->lbl_unit, &font_units_28, 0);
        lv_obj_align(t->lbl_value, LV_ALIGN_CENTER, 0, -8);
        break;
    case TM_SMALL:
        lv_obj_set_style_text_font(t->lbl_value, &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_font(t->lbl_unit, &font_units_12, 0);
        lv_obj_align(t->lbl_value, LV_ALIGN_CENTER, -8, 9);
        break;
    default:
        lv_obj_set_style_text_font(t->lbl_value, &lv_font_montserrat_40, 0);
        lv_obj_set_style_text_font(t->lbl_unit, &font_units_14, 0);
        lv_obj_align(t->lbl_value, LV_ALIGN_CENTER, 0, -2);
        break;
    }

    /* the small tiles have no room for the setpoints */
    if (mode == TM_SMALL) {
        lv_obj_add_flag(t->lbl_sp_l, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(t->lbl_sp_h, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(t->lbl_sp_l, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(t->lbl_sp_h, LV_OBJ_FLAG_HIDDEN);
    }
    if (mode == TM_BIG) lv_obj_remove_flag(t->btn_back, LV_OBJ_FLAG_HIDDEN);
    else                lv_obj_add_flag(t->btn_back, LV_OBJ_FLAG_HIDDEN);
}

/* place every tile for the current `focus` */
static void layout_apply(void)
{
    if (!built || !lv_obj_is_valid(tiles[0].tile)) return;
    lv_obj_t *parent = lv_obj_get_parent(tiles[0].tile);

    if (focus < 0) {
        /* normal screen: the parent's flex layout places the eight tiles */
        for (int i = 0; i < CH_PER_GROUP; i++) {
            lv_obj_remove_flag(tiles[i].tile, LV_OBJ_FLAG_IGNORE_LAYOUT);
            lv_obj_set_size(tiles[i].tile, TILE_W, TILE_H);
            tile_style(&tiles[i], TM_NORMAL);
        }
        return;
    }

    /* one big + seven small on a 4 x 4 cell grid over the whole area */
    lv_obj_update_layout(parent);
    int W = lv_obj_get_content_width(parent);
    int H = lv_obj_get_content_height(parent);
    if (W < 400 || H < 200) { W = 788; H = 372; }    /* not laid out yet */
    int cw = (W - 3 * GRID_GAP) / 4;
    int ch = (H - 3 * GRID_GAP) / 4;

    int k = 0;                 /* running number of the small tiles */
    for (int i = 0; i < CH_PER_GROUP; i++) {
        tile_t *t = &tiles[i];
        lv_obj_add_flag(t->tile, LV_OBJ_FLAG_IGNORE_LAYOUT);
        if (i == focus) {
            lv_obj_set_size(t->tile, 3 * cw + 2 * GRID_GAP,
                                     3 * ch + 2 * GRID_GAP);
            lv_obj_set_pos(t->tile, 0, 0);
            tile_style(t, TM_BIG);
        } else {
            int x, y;
            if (k < 3) {                       /* right column, top down */
                x = 3 * (cw + GRID_GAP);
                y = k * (ch + GRID_GAP);
            } else {                           /* bottom row, left to right */
                x = (k - 3) * (cw + GRID_GAP);
                y = 3 * (ch + GRID_GAP);
            }
            lv_obj_set_size(t->tile, cw, ch);
            lv_obj_set_pos(t->tile, x, y);
            tile_style(t, TM_SMALL);
            k++;
        }
    }
}

static void focus_set(int f)
{
    if (f < -1 || f >= CH_PER_GROUP) f = -1;
    if (f == focus) return;
    focus = f;
    layout_apply();
    scr_digital_refresh();
}

/* two taps on the same tile within DTAP_MS: enlarge it, or - on the tile
 * that is already big - go back to the normal screen */
static void tile_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    uint32_t now = lv_tick_get();
    if (tap_tile == i && lv_tick_elaps(tap_tick) <= DTAP_MS) {
        tap_tile = -1;                  /* a third tap starts a new pair */
        focus_set(i == focus ? -1 : i);
        return;
    }
    tap_tile = i;
    tap_tick = now;
}

static void back_cb(lv_event_t *e)
{
    LV_UNUSED(e);
    tap_tile = -1;
    focus_set(-1);
}

#ifdef RECORDER_SIM
/* scripted check: "dfocus N" enlarges tile N (0..7), "dfocus -1" = normal,
 * "dtap N" = one tap on tile N, "ddtap N" = a double tap on it */
void scr_digital_debug(const char *cmd)
{
    int n;
    if (sscanf(cmd, "dfocus %d", &n) == 1) { focus_set(n); return; }
    int twice = (sscanf(cmd, "ddtap %d", &n) == 1);   /* a double tap */
    if ((twice || sscanf(cmd, "dtap %d", &n) == 1) &&
        n >= 0 && n < CH_PER_GROUP && built &&
        lv_obj_is_valid(tiles[n].tile)) {
        lv_obj_send_event(tiles[n].tile, LV_EVENT_CLICKED, NULL);
        if (twice) lv_obj_send_event(tiles[n].tile, LV_EVENT_CLICKED, NULL);
    }
}
#endif

void scr_digital_build(lv_obj_t *parent)
{
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(parent, LV_FLEX_ALIGN_SPACE_EVENLY,
                          LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(parent, 6, 0);
    lv_obj_set_style_pad_row(parent, 8, 0);
    lv_obj_set_style_pad_column(parent, 8, 0);

    for (int i = 0; i < CH_PER_GROUP; i++) {
        tile_t *t = &tiles[i];

        t->tile = lv_obj_create(parent);
        lv_obj_set_size(t->tile, TILE_W, TILE_H);
        lv_obj_set_style_bg_color(t->tile, COL_PANEL, 0);
        lv_obj_set_style_border_color(t->tile, COL_BORDER, 0);
        lv_obj_set_style_border_width(t->tile, 1, 0);
        lv_obj_set_style_radius(t->tile, 6, 0);
        lv_obj_set_style_pad_all(t->tile, 10, 0);
        lv_obj_remove_flag(t->tile, LV_OBJ_FLAG_SCROLLABLE);
        /* double tap: enlarge this channel / back to all channels */
        lv_obj_add_flag(t->tile, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(t->tile, tile_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        t->lbl_tag = lv_label_create(t->tile);
        lv_obj_set_style_text_color(t->lbl_tag, COL_MUTED, 0);
        lv_obj_set_style_text_font(t->lbl_tag, &font_units_12, 0);
        lv_obj_align(t->lbl_tag, LV_ALIGN_TOP_LEFT, 0, 0);

        t->lbl_sensor = lv_label_create(t->tile);
        lv_obj_set_style_text_color(t->lbl_sensor, COL_MUTED, 0);
        lv_obj_set_style_text_font(t->lbl_sensor, &font_units_12, 0);
        lv_obj_align(t->lbl_sensor, LV_ALIGN_TOP_RIGHT, 0, 0);

        t->lbl_value = lv_label_create(t->tile);
        lv_obj_set_style_text_color(t->lbl_value, COL_TEXT, 0);
        lv_obj_set_style_text_font(t->lbl_value, &lv_font_montserrat_40, 0);
        lv_obj_align(t->lbl_value, LV_ALIGN_CENTER, 0, -2);

        /* unit sits beside the value (aligned in refresh) */
        t->lbl_unit = lv_label_create(t->tile);
        lv_obj_set_style_text_color(t->lbl_unit, COL_MUTED, 0);
        lv_obj_set_style_text_font(t->lbl_unit, &font_units_14, 0);

        /* alarm setpoints in the bottom corners */
        t->lbl_sp_l = lv_label_create(t->tile);
        lv_obj_set_style_text_color(t->lbl_sp_l, COL_MUTED, 0);
        lv_obj_set_style_text_font(t->lbl_sp_l, &font_units_12, 0);
        lv_obj_align(t->lbl_sp_l, LV_ALIGN_BOTTOM_LEFT, 0, 0);

        t->lbl_sp_h = lv_label_create(t->tile);
        lv_obj_set_style_text_color(t->lbl_sp_h, COL_MUTED, 0);
        lv_obj_set_style_text_font(t->lbl_sp_h, &font_units_12, 0);
        lv_obj_align(t->lbl_sp_h, LV_ALIGN_BOTTOM_RIGHT, 0, 0);

        /* back to all channels: shown on the enlarged tile only */
        t->btn_back = lv_button_create(t->tile);
        lv_obj_set_size(t->btn_back, 46, 38);
        lv_obj_align(t->btn_back, LV_ALIGN_TOP_RIGHT, 0, 0);
        lv_obj_set_style_bg_color(t->btn_back, COL_BG, 0);
        lv_obj_set_style_bg_opa(t->btn_back, LV_OPA_70, 0);
        lv_obj_set_style_border_color(t->btn_back, COL_BORDER, 0);
        lv_obj_set_style_border_width(t->btn_back, 1, 0);
        lv_obj_set_style_shadow_width(t->btn_back, 0, 0);
        lv_obj_add_event_cb(t->btn_back, back_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_t *bl = lv_label_create(t->btn_back);
        lv_label_set_text(bl, LV_SYMBOL_CLOSE);
        lv_obj_set_style_text_color(bl, COL_TEXT, 0);
        lv_obj_center(bl);
        lv_obj_add_flag(t->btn_back, LV_OBJ_FLAG_HIDDEN);
    }
    built = true;
    tap_tile = -1;
    layout_apply();            /* a channel left enlarged stays enlarged */
    scr_digital_refresh();
}

/* the big value font has digits and capitals only and is wide: when the
 * text would not fit the tile, fall back to the normal 40 px font */
static void big_value_font(tile_t *t, const char *txt)
{
    const lv_font_t *f = &font_value_96;
    lv_point_t sz;
    lv_text_get_size(&sz, txt, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (sz.x > lv_obj_get_content_width(t->tile) - 8)
        f = &lv_font_montserrat_40;
    if (lv_obj_get_style_text_font(t->lbl_value, LV_PART_MAIN) != f)
        lv_obj_set_style_text_font(t->lbl_value, f, 0);
}

void scr_digital_refresh(void)
{
    if (!built) return;
    int base = ui_group() * CH_PER_GROUP;

    for (int i = 0; i < CH_PER_GROUP; i++) {
        tile_t *t = &tiles[i];
        if (!lv_obj_is_valid(t->tile)) { built = false; return; }
        /* snapshot the channel under the lock; the acquisition thread
         * writes g_ch concurrently. Copy, unlock, then do LVGL work. */
        channel_t snap;
        data_lock();
        snap = g_ch[base + i];
        data_unlock();
        channel_t *c = &snap;

        ui_lblf(t->lbl_tag, "CH%d  %s", base + i + 1, c->tag);
        /* show a setpoint only when it is enabled (inside the range); the
         * default alm_lo = lo-1 means "disabled". Use the channel's decimals
         * so it matches the value above (bar hides disabled markers too). */
        {
            char b[24];
            if (c->alm_lo > c->lo && c->alm_lo < c->hi) {
                disp_str(b, sizeof(b), (double)c->alm_lo, ch_dec(c));
                ui_lblf(t->lbl_sp_l, "L: %s", b);
            } else {
                ui_lbl(t->lbl_sp_l, "L: --");
            }
            if (c->alm_hi > c->lo && c->alm_hi < c->hi) {
                disp_str(b, sizeof(b), (double)c->alm_hi, ch_dec(c));
                ui_lblf(t->lbl_sp_h, "H: %s", b);
            } else {
                ui_lbl(t->lbl_sp_h, "H: --");
            }
        }

        if (c->status != CH_OK && c->status != CH_ALM_HI &&
            c->status != CH_ALM_LO) {
            const char *vtxt = "----", *stxt = "COMM";
            lv_color_t vcol = COL_MUTED, scol = COL_ALARM_TXT;
            switch (c->status) {
            case CH_SKIP:  vtxt = "----";  stxt = "SKIP";
                           scol = COL_MUTED;                       break;
            case CH_UNDER: vtxt = "UNDER"; stxt = "RANGE";
                           vcol = COL_ALARM_TXT;                   break;
            case CH_OVER:  vtxt = "OVER";  stxt = "RANGE";
                           vcol = COL_ALARM_TXT;                   break;
            case CH_OPEN:  vtxt = "OPEN";  stxt = "BURNOUT";
                           vcol = COL_ALARM_TXT;                   break;
            default:                                              break;
            }
            ui_lbl(t->lbl_value, vtxt);
            if (tile_mode(i) == TM_BIG) big_value_font(t, vtxt);
            ui_bg_color(t->tile, COL_PANEL);
            ui_border_color(t->tile, COL_BORDER);
            ui_text_color(t->lbl_value, vcol);
            ui_lbl(t->lbl_sensor, stxt);
            ui_text_color(t->lbl_sensor, scol);
            /* no unit while the value shows a status word */
            ui_lbl(t->lbl_unit, "");
            continue;
        }
        ui_lbl(t->lbl_unit, c->unit);
        {   char vb[16];
            ui_lbl(t->lbl_value,
                disp_str(vb, sizeof vb, (double)c->value, ch_dec(c)));
            if (tile_mode(i) == TM_BIG) big_value_font(t, vb);
        }

        if (c->status == CH_ALM_HI || c->status == CH_ALM_LO) {
            ui_bg_color(t->tile, COL_ALARM_BG);
            ui_border_color(t->tile, COL_ALARM);
            ui_text_color(t->lbl_value, COL_ALARM_TXT);
            ui_lbl(t->lbl_sensor,
                              c->status == CH_ALM_HI
                              ? LV_SYMBOL_BELL "  HI"
                              : LV_SYMBOL_BELL "  LO");
            ui_text_color(t->lbl_sensor, COL_ALARM_TXT);
        } else {
            /* channel colour: tinted tile background, coloured value */
            lv_color_t cc = ui_ch_color(base + i);
            ui_bg_color(t->tile,
                lv_color_mix(cc, COL_PANEL, 40));
            ui_border_color(t->tile,
                lv_color_mix(cc, COL_BORDER, 90));
            ui_text_color(t->lbl_value, cc);
            ui_lbl(t->lbl_sensor, c->sensor);
            ui_text_color(t->lbl_sensor, COL_MUTED);
        }
        /* unit below the value, right-aligned to it; a small tile has no
         * room below, so there it follows the value on the same line */
        if (tile_mode(i) == TM_SMALL)
            lv_obj_align_to(t->lbl_unit, t->lbl_value,
                            LV_ALIGN_OUT_RIGHT_BOTTOM, 4, -3);
        else
            lv_obj_align_to(t->lbl_unit, t->lbl_value,
                            LV_ALIGN_OUT_BOTTOM_RIGHT, 0, 2);
    }
}
