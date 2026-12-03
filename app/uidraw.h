// SPDX-License-Identifier: GPL-3.0
// uidraw.h --- turning a value into the characters that show it
// Copyright 2026 Jakob Kastelic
/*
 * DECLARED WHERE THEY ARE IMPLEMENTED (uidraw.c). Collected instead into
 * uifmt.h -- a header of presentation constants -- alongside the helpers of
 * three other renderers, a file that wants one number depends on all of them,
 * and nothing in the module graph can tell the pile from an interface.
 *
 * Pure functions of their arguments: no state, no screen, no allocation.
 * Every one writes into a caller's buffer of `n` bytes and always terminates.
 */
#ifndef PANCRA_UIDRAW_H
#define PANCRA_UIDRAW_H

#include "ndk.h"     /* struct ANativeWindow_Buffer: what these draw into */
#include "uiact.h"   /* struct hits: the touch targets add_hit fills */
#include "uimodel.h" /* struct screen: what the row helpers read */
#include <stdint.h>

/* ---- the two glyph routines ---- */
/* Draw a string at (ox,oy) scaled by `sc`, in ARGB colour. */
void draw_str(uint32_t *px, const struct ANativeWindow_Buffer *buf, int ox,
              int oy, int sc, const char *s, uint32_t color);
/* Draw a 1px rectangle outline (x,y,w,h) in ARGB colour; no-op if
 * off-buffer. */
void draw_frame(uint32_t *px, const struct ANativeWindow_Buffer *buf, int x,
                int y, int w, int h, uint32_t c);

/* ---- the formatters ---- */

/* Format glucose for display; units: 0 = mg/dL, 1 = mmol/L. Pure. */
void fmt_glu(int mgdl, int units, char *out, int n);
/* Format a trend (tenths of mg/dL per minute; 127 = unknown -> "--"). Pure. */
void fmt_trend(int tr, char *out, int n);
/* Format epoch seconds as HH:MM:SS local time (tz = offset seconds). Pure. */
void fmt_hms(long epoch, long tz, char *out, int n);
/* Where fmt_date and fmt_date_md find the offset in force at an instant:
 * set by ui_render for each frame, from the frame. Without one they read
 * every instant in the `tz` passed, the current offset. */
void ui_tz_source(long (*at)(long t));
/* "YYYY-MM-DD HH:MM", in the offset in force at `epoch` (ui_tz_source). */
void fmt_date(long epoch, long tz, char *out, int n);
/* The same instant without the year, "MM-DD HH:MM": for a table that has to
 * give up five columns on a narrow screen. */
void fmt_date_md(long epoch, long tz, char *out, int n);
/* "N S" / "N M" / "N H" / "N D": how long ago `then` was, from `now`. The
 * unit changes as the gap grows, so a row never widens. "NEVER" for no
 * instant, "--" for one more than two minutes ahead of `now`. Pure. */
void fmt_ago(long now, long then, char *out, int n);
/* A duration as "N D N H" / "N H N M" / "N M". Pure. */
void fmt_dur(long seconds, char *out, int n);
/* An elapsed time to the MINUTE, "45M" under an hour and "1H30" from there,
 * the minutes always two digits so "1H05" cannot read as "1H5" misplaced.
 * Negative is taken as 0 and anything past 99H59 as 99H59, so the answer is
 * never wider than five characters. Pure. */
void fmt_ago_hm(long secs, char *out, int n);

/* ---- the framebuffer and hit-list primitives ------------------------
 *
 * Also uidraw.c's, and declared here rather than in uipriv.h: a header the
 * whole ui family shares should speak for the family, not for eight modules at
 * once. What uipriv.h holds is the family's dispatch table -- the render_*
 * screens -- which is one contract; these are one module's. */
/* WHAT add_hit ANSWERS: the slot it filled, or that it filled none.
 *
 * Not a zero-valued "OK" on purpose. Slot 0 is the first real box of every
 * frame, so an outcome enum in the shape of enum csv_field -- where
 * CSV_FIELD_OK == 0 -- would collide with a legitimate index and invert every
 * `if (slot)` written against it. The failure gets the out-of-range value and
 * the success stays an index, which is the only thing a decorator can use. */
/* A FRAME WITH NOWHERE TO PUT THE PIXELS.
 *
 * Every primitive here answers a NULL `bits` (or a NULL pixel pointer) by
 * doing everything EXCEPT the stores: the geometry is computed, the clip
 * counter is bumped exactly as it would have been, and hit boxes are recorded
 * by the callers as usual. What is skipped is the writing.
 *
 * TWO THINGS WANT THAT. A layout can be checked without being painted: whether
 * anything lands off-screen and whether every touch target was recorded are
 * assertions about WHERE things are, and answering them off the phone costs
 * only the geometry, not the memory traffic of filling a surface. And on the
 * phone, ANativeWindow_lock can hand back a buffer it failed to map, which a
 * primitive that does not check writes through.
 *
 * THE CLIP COUNT IS THE ONLY RECORD that a glyph was cut off, so it is computed
 * before the pixels are skipped, not after. */
enum { UI_HIT_DROPPED = -1 };

/* ---- A RECTANGLE IS ONE VALUE ----------------------------------------
 *
 * These four numbers travelled as four positional arguments through every
 * touch target in the app -- `add_hit(h, x, y, w, hgt, kind, arg)`, seven
 * arguments, four of which are one thing. Two of them are coordinates and two
 * are extents, they are all `int`, and every call site writes them in the
 * same order out of habit rather than because anything checks: a transposed
 * pair compiles, draws nothing wrong (the drawing is separate code), and
 * leaves a control whose tappable area is somewhere the control is not. The
 * only symptom is a button that does not respond, or one that responds when
 * the user meant its neighbour.
 *
 * As one value it can be BUILT ONCE and used twice, which is the other half
 * of this: the glow rect a pressed control lights is the hit rect in all but
 * a handful of cases, and those cases now narrow a copy of a named rectangle
 * rather than repeating four expressions.
 *
 * A CONSTRUCTOR RATHER THAN A COMPOUND LITERAL AT EVERY CALL SITE, because a
 * literal is four positional numbers again -- this at least has a name, one
 * place to read the order from, and one place a bound could ever go. */
struct ui_rect {
   int x, y, w, h;
};

static inline struct ui_rect ui_rect(int x, int y, int w, int h)
{
   struct ui_rect r;
   r.x = x;
   r.y = y;
   r.w = w;
   r.h = h;
   return r;
}

void add_glow(struct hits *h, int slot, struct ui_rect r);

int add_hit(struct hits *h, struct ui_rect r, int kind, int arg);

int add_hit_ix(struct hits *h, struct ui_rect r, int code, int ix);

void chk_row(struct ANativeWindow_Buffer *fb, struct hits *h, int y, int sc,
             int lh, const char *name, int on, int code);

void clear_fb(struct ANativeWindow_Buffer *fb, uint32_t c);

void draw_checkbox(uint32_t *px, const struct ANativeWindow_Buffer *buf, int x,
                   int y, int side, int th, int on, uint32_t c);

/* ---- the rest of uidraw.c's surface ---------------------------------- */
void fmt_thresh(int mgdl, int units, int ishigh, char *out, int n);

/* A rescale factor (per mille) as the percentage the user set. */
void fmt_rescale_pct(int pm, char *out, int n);

int draw_title_fit(uint32_t *px, const struct ANativeWindow_Buffer *fb, int x,
                   int y, int tsc, const char *s, uint32_t col, int maxw);

/* The EXERCISE control on the main screen: level, colour and the settling
 * countdown. See uidraw.c. */
/* `rest_col` is what the button is drawn in at level 0 -- pass whatever the
 * neighbouring buttons use, so an inactive EXERCISE is indistinguishable from
 * any other control. Only levels 1..3 take the blue. */
/* The colour a level is drawn in, everywhere it is drawn. Levels outside
 * EX_MIN_LEVEL..EX_MAX_LEVEL -- including the resting 0 -- take `rest_col`,
 * the caller's ordinary text colour. See the definition. */
uint32_t ui_text_on(uint32_t bg);
uint32_t ui_ex_color(int level, uint32_t rest_col);

int ui_exercise_button(struct ANativeWindow_Buffer *fb, struct hits *h, int x,
                       int y, int w, int sc, int level, int remaining,
                       int settle_s, const char *name, uint32_t rest_col);

/* TODAY'S TOTALS, in thousandths, indexed FOOD_CARBS... (food.h): each
 * entry since 03:00 local, its grams times what its food is made of. The
 * FOOD LOG's pane and the FOOD LOG buttons' bar read the same numbers from
 * here. See uifood.c. */
void ui_food_today(const struct screen *m, long *tot);

/* The main screen's FOOD LOG button: an ordinary button, and while a calorie
 * goal is set, a miniature of the FOOD LOG's calorie bar along its bottom
 * edge. See uifood.c. */
int ui_foodlog_button(struct ANativeWindow_Buffer *fb, struct hits *h, int x,
                      int y, int w, int sc, const struct screen *m,
                      const char *name, uint32_t col);

/* The same, with the user's configured alarm and nudge bands applied on top --
 * only ever in the direction of MORE alarm, and inclusive at every limit so
 * the number, the banner and the alarm agree. See uidraw.c. */
uint32_t glu_color_band(int g, int alarm_low, int alarm_high, int nudge_low,
                        int nudge_high);

void draw_icon(uint32_t *px, const struct ANativeWindow_Buffer *buf, int ox,
               int oy, int sc, const uint8_t g[7], uint32_t c);

void fill_rect(uint32_t *px, const struct ANativeWindow_Buffer *buf, int x,
               int y, int w, int h, uint32_t c);

/* ---- the menu row vocabulary, also uidraw.c's ------------------------ */
const char *sensor_disp_name(int type);

/* THE SCRUB READOUT EVERY PLOT DRAWS: `when` left-aligned at x, `unit` right
 * -aligned at x+w, `val` centred between them. Each field is anchored to
 * something fixed, so reading along a trace moves the value alone. */
void log_scrub_row(uint32_t *px, const struct ANativeWindow_Buffer *fb, int x,
                   int y, int w, int lo, int hi, const char *when,
                   const char *val, const char *unit);

/* "STEPS", or "STEP " for exactly one -- the same width either way, because
 * the readouts that print it keep fixed columns. */
const char *ui_steps_word(long n);

int menu_button(struct ANativeWindow_Buffer *fb, struct hits *h, int x, int y,
                int w, int sc, const char *label, uint32_t col, int action,
                int ix);

/* menu_button, with a BULLET drawn before the label in `mcol`: the button is
 * asking to be pressed. The mark and the label are centred as one unit, so
 * the two cannot collide however narrow the button is. */
int menu_button_mark(struct ANativeWindow_Buffer *fb, struct hits *h, int x,
                     int y, int w, int sc, const char *label, uint32_t col,
                     uint32_t mcol, int action, int ix);

/* 1 when a weighing is DUE: none on record, or the most recent one is a day
 * old or more. The WEIGHT buttons carry the bullet when it is. */
/* How many registered, live CGMs the OS has no bond with -- see the
 * definition. Nonzero is an error condition the user must act on. */
int ui_unpaired_count(const struct screen *m);

int ui_weight_due(const struct screen *m);

/* 1 when the once-daily SLOW dose is due: none on record, or the most recent
 * one is a day old or more. FAST is deliberately not asked about -- see the
 * definition. */
int ui_slow_ins_due(const struct screen *m);

void menu_head(struct ANativeWindow_Buffer *fb, struct hits *h, int y, int sc,
               int lh, const char *name);

void menu_row(struct ANativeWindow_Buffer *fb, struct hits *h, int y, int sc,
              int lh, const char *name, const char *value, uint32_t valcol,
              int code, int ix);

void menu_row_at(struct ANativeWindow_Buffer *fb, struct hits *h, int y, int sc,
                 int lh, int rx, const char *name, const char *value,
                 uint32_t valcol, int code, int ix);

void thresh_menu_row(struct ANativeWindow_Buffer *fb, struct hits *h, int y,
                     int sc, int lh, const char *name, int mgdl, int units,
                     int ishigh, int code);

/* THE PAGER: |< < n/m > >|, drawn across [x, rx] at `y`.
 *
 * `code` is the ONE action all four buttons carry; the destination page rides
 * in the hit's index, so the handler is `page = ix` and nothing about
 * stepping, ends or bounds lives in it. A button with nowhere to go is drawn
 * greyed and records no target.
 *
 * Returns nothing: the row's height is the caller's `lh`, which it had to
 * reserve before calling. */
void pager_row(struct ANativeWindow_Buffer *fb, struct hits *h, int x, int rx,
               int y, int sc, int lh, int page, int npages, int code);

/* THE LOG SCREENS' SPLIT: the pane on top, the table below it, the pager at
 * the bottom.
 *
 * The pane is the screen's summary -- span tabs over a plot, or the FOOD
 * LOG's totals -- and starts just under the title's close band: a plot's tab
 * labels sit there, a pane without tabs starts there itself. The table's
 * column header follows the pane after a gap that sets the two apart, its
 * rows run down to the pager, and the pager sits half a line above the
 * system gesture bar, which is reserved because these screens reach the
 * bottom edge.
 *
 * THE PANE'S TARGETS START AT `hit_top`, the close band's lower edge: a
 * target reaching above it would take the taps meant for X. So the tab
 * band's target runs from `tabs_y` to `plot_top` -- the tab labels' own row
 * and a little air.
 *
 * `tabs_h` is the tab band's drawn height (0 for a pane without tabs),
 * `pane_h` the plot's or the totals'. The table is what is left: `hdr_y` for
 * the column header, rows from hdr_y + lh while they stay above `nav_y`, the
 * pager's line. */
struct log_split {
   int hit_top;  /* the highest y a pane target may start at */
   int tabs_y;   /* the tab band's target top */
   int plot_top; /* the pane's top, just under the tabs */
   int hdr_y;    /* the table's column header */
   int nav_y;    /* the pager */
};

void log_split_of(int height, int y0, int sc, int tabs_h, int pane_h,
                  struct log_split *out);

uint32_t white_color(int g);
/* The big number's colour for `g`, by the fixed medical range. */
uint32_t glu_color(int g);
/* The main screen's threshold row: all four values on ONE line, low to high,
 * marked with arrows. lx0/rx1 are its exact ink edges. */
int thresh_row(struct ANativeWindow_Buffer *fb, const struct screen *m,
               struct hits *h, int lx0, int rx1, int y, int sc, int pad);
/* Is this threshold at the end of its range, where it switches the alarm
 * off? `ishigh` picks which end. */
int thresh_off(int mgdl, int ishigh);

/* WHY THE LOW ALARM MAY NOT BE HEARD, the first cause found: its sound
 * switched off, the low threshold under 70 mg/dL, the phone's alarm volume
 * at zero or muted, or Do Not Disturb silencing alarms (or on, with rules
 * that could not be read). AOFF_NONE when it will sound. */
enum alarm_off_why {
   AOFF_NONE,
   AOFF_SOUND,
   AOFF_LOW,
   AOFF_VOLUME,
   AOFF_DND,
   AOFF_DND_MAYBE,
};
enum alarm_off_why alarm_off(const struct screen *m);
/* What is wrong and how to put it right, in one line of the ALARM submenu;
 * "" for AOFF_NONE. `units` picks the threshold's unit. */
const char *alarm_off_text(enum alarm_off_why why, int units);
const char *ui_bucket_label(int b);
/* One "NAME   <big value>" row; the right half -- the value's side -- is
 * the target. Returns the y below the row. */
int value_row(struct ANativeWindow_Buffer *fb, struct hits *h, int y, int sc,
              const char *name, const char *val, uint32_t vcol, int code,
              int ix);
/* The same row with the WHOLE width as its target, for a form where every
 * row opens its value and nothing else shares the line. */
int value_row_wide(struct ANativeWindow_Buffer *fb, struct hits *h, int y,
                   int sc, const char *name, const char *val, uint32_t vcol,
                   int code, int ix);

/* ---- A CALENDAR SPAN AND ITS BUTTON ROW (struct span_nav, uimodel.h) ---- */

extern const char *const ui_mon_abbr[12]; /* "JAN" .. "DEC" */

/* The month a civil day count is in. */
int ui_month_of_day(long day);

/* Resolve a stored month (-1 = the current one) and an enum span_kind
 * against the current month and the data's ends (-1 = no data), clamped so
 * the window still holds some data. */
void span_nav_of(struct span_nav *n, int stored, int span, int cur, int first,
                 int last);

/* THE DAY SPAN: `isday` set beforehand says it is the one shown. Resolves a
 * stored day (-1 = today) against today and the data's first and last days
 * (-1 = no data), clamped so the day still holds data, and puts `mon` on the
 * day's month. Civil day counts throughout. */
void span_nav_day(struct span_nav *n, long stored, long today, long first,
                  long last);

/* The span's first day as a civil day count into *day0, and its length in
 * days (1 for the day span). */
long span_nav_days(const struct span_nav *n, long *day0);

/* "DEC 2026", "OCT-DEC 2026" for three months, "2026" for a year, or
 * "2026-12-02" for a day. */
void span_nav_name(const struct span_nav *n, char *out, int cap);

/* |< -M MONTH YEAR +M >| (-Y and +Y on a year), y to y + bh, with a 3M
 * button between MONTH and YEAR when `with_3m`, and a DAY button before
 * MONTH when `code_day` is not 0 (-D and +D on a day). Each target carries
 * its destination: `code_mon` with the month to show, `code_span` with an
 * enum span_kind, `code_day` with the civil day to show. A button with
 * nowhere to go is dim and takes no tap. */
void span_nav_row(struct ANativeWindow_Buffer *fb, struct hits *h,
                  const struct span_nav *n, int x, int rx, int y, int bh,
                  int sc, int code_mon, int code_span, int with_3m,
                  int code_day);

#endif
