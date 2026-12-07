/* ui_fast.h - change-only setters for the periodic screen refresh.
 *
 * LVGL redraws an object whenever its text, colour, font or hidden flag is
 * SET, even to the value it already has. The views refresh every 500 ms, so
 * without these checks the whole screen was re-rendered twice a second while
 * nothing changed - wasted CPU that made touch and scrolling feel sluggish.
 * These helpers touch LVGL only when the value really differs. */
#ifndef UI_FAST_H
#define UI_FAST_H

#include "lvgl.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* set a label's text only if it changed; returns 1 when it was set */
static inline int ui_lbl(lv_obj_t *l, const char *s)
{
    if (!l) return 0;
    const char *o = lv_label_get_text(l);
    if (s && o && !strcmp(o, s)) return 0;
    lv_label_set_text(l, s);
    return 1;
}

static inline int ui_lblf(lv_obj_t *l, const char *fmt, ...)
{
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    return ui_lbl(l, b);
}

static inline void ui_text_color(lv_obj_t *o, lv_color_t c)
{
    if (!lv_color_eq(lv_obj_get_style_text_color(o, 0), c))
        lv_obj_set_style_text_color(o, c, 0);
}

static inline void ui_bg_color(lv_obj_t *o, lv_color_t c)
{
    if (!lv_color_eq(lv_obj_get_style_bg_color(o, 0), c))
        lv_obj_set_style_bg_color(o, c, 0);
}

static inline void ui_border_color(lv_obj_t *o, lv_color_t c)
{
    if (!lv_color_eq(lv_obj_get_style_border_color(o, 0), c))
        lv_obj_set_style_border_color(o, c, 0);
}

static inline void ui_text_font(lv_obj_t *o, const lv_font_t *f)
{
    if (lv_obj_get_style_text_font(o, 0) != f)
        lv_obj_set_style_text_font(o, f, 0);
}

static inline void ui_hidden(lv_obj_t *o, int hide)
{
    int is = lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN);
    if (hide && !is)       lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    else if (!hide && is)  lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static inline void ui_opa(lv_obj_t *o, lv_opa_t a)
{
    if (lv_obj_get_style_opa(o, 0) != a) lv_obj_set_style_opa(o, a, 0);
}

#endif
