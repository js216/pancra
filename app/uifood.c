// SPDX-License-Identifier: GPL-3.0
// uifood.c --- The FOOD TYPE picker
// Copyright 2026 Jakob Kastelic

/* THE PICKER IS A SCREEN OF ITS OWN, and it is the FIRST question rather than
 * a field inside the entry form.
 *
 * Logging food is two decisions -- which food, then how much -- and they are
 * not symmetric: the portion is a number you can always type, but the food is
 * a word you may not have entered yet. So the FOOD button opens this list
 * directly, and it returns to the entry form with the choice made. A form that
 * opened first and offered a TYPE field would put the one step that can fail
 * (the vocabulary does not have this food yet) behind the one that cannot.
 *
 * WHERE IT GOES BACK TO IS RECORDED, NEVER INFERRED. This screen is reached
 * from the main screen's FOOD button and from the entry form's TYPE row, and it
 * will be reached from elsewhere later; deciding the exit target here by
 * looking at the app's state is the mistake that has recurred about six times
 * in this codebase. The origin is written down on the way in -- see nav.h --
 * and read on the way out. */
#include "civil.h" /* civil_days, civil_ymd: the chart's months and weeks */
#include "colors.h"
#include "font.h" /* str_len: the page counter is centred on its width */
#include "food.h"
#include "uiact.h"
#include "uidraw.h"
#include "uifmt.h" /* fmt_date: the instant, split into YEAR / MM-DD / HH:MM */
#include "uikeypad.h" /* the letter keys the picker types with */
#include "uimodel.h"
#include "uipriv.h"
#include "util.h" /* str_snapshot */

#include "ndk.h"
#include <stdint.h>
#include <stdio.h>

/* The LOG FOOD entry form: which food, how much, and when.
 *
 * TYPE IS FIRST AND IT IS NOT A KEYPAD. Tapping it reopens the picker, which
 * returns here with the choice made -- the same screen the FOOD button opens
 * directly, so there is one way to choose a food rather than two. Everything
 * below it is a number, laid out in the order the other two forms use so the
 * three read alike. */
void render_food(struct ANativeWindow_Buffer *fb, const struct screen *m,
                 struct hits *h)
{
   uint32_t *px = fb->bits;
   int sc       = ui_fit_scale(fb->width, fb->height, 27);
   int tsc      = FONT_TITLE(sc);
   int lh       = 16 * sc;
   int x        = 4 * sc;
   int rx       = fb->width - (4 * sc);
   int y        = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, m->food.food_edit ? "EDIT FOOD" : "LOG FOOD",
            UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   /* X discards -- nothing is written before an explicit CONFIRM. The band is
    * 2*lh - 2*sc rather than 2*lh because value_row's target starts at its
    * y - 4*sc, and a full band reaches into the row below it. */
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, (2 * lh) - (2 * sc)),
              MA_FOOD_DISCARD, 0);
   y += 2 * lh;

   /* fmt_date renders "YYYY-MM-DD HH:MM"; split it into YEAR / MM-DD / HH:MM
    * exactly as the insulin and weight forms do. */
   char dt[20];
   fmt_date(m->food.food_t, m->tz_off, dt, sizeof dt);
   char yearp[8];
   char datep[8];
   char timep[8];
   str_snapshot(yearp, sizeof yearp, dt);
   if (str_len(yearp) > 4)
      yearp[4] = 0;
   str_snapshot(datep, sizeof datep, (str_len(dt) > 5) ? dt + 5 : "");
   if (str_len(datep) > 5)
      datep[5] = 0;
   str_snapshot(timep, sizeof timep, (str_len(dt) > 11) ? dt + 11 : "");

   /* NO FOOD CHOSEN READS AS A PROMPT, not as a blank. An empty value column
    * on the one row that must be filled looks like a rendering fault; the
    * word says what to do about it. */
   const char *tname = m->food.food_type != FOOD_TYPE_NONE
                           ? food_type_name(m->food.food_type)
                           : "CHOOSE...";
   uint32_t tcol     = m->food.food_type != FOOD_TYPE_NONE ? UI_TEXT : UI_MUTED;
   /* NINE VALUE ROWS: the entry's five, then what the food is made of in
    * two columns -- PER G, the food's own numbers, and TOTAL, what this
    * portion holds of them. Both are the food's, not this entry's; CONFIRM
    * writes them to the food (food.h). Calories lead them, in the FOOD
    * LOG's order, under a line naming the columns.
    *
    * THE GAP BETWEEN ROWS SPENDS THE HEIGHT THE SCREEN HAS. It is what is
    * left above the system gesture bar once the rows, the column names and
    * EDIT FOOD's three buttons are placed, shared out over ten gaps: one
    * after each row, and a second one above the column names, which sets
    * what the food is made of apart from when it was eaten. Never more than
    * a line, the other forms' spacing, and never less than a quarter of one,
    * which is what the 27 rows asked of ui_fit_scale pay for. Sized for EDIT
    * FOOD in both modes, so LOG FOOD and EDIT FOOD lay their rows out
    * alike. */
   const int vrow  = (7 * tsc) + (8 * sc);
   const int btn   = 25 * sc;
   const int fixed = (9 * vrow) + lh + (3 * btn) + (2 * ((3 * lh) / 2));
   int gap         = (fb->height - (fb->height / 24) - y - fixed) / 10;
   if (gap > lh)
      gap = lh;
   if (gap < lh / 4)
      gap = lh / 4;
   y = value_row_wide(fb, h, y, sc, "TYPE", tname, tcol, MA_FOOD_EDIT, 0);
   y += gap;
   char gval[16];
   (void)snprintf(gval, sizeof gval, "%d G", m->food.food_g);
   y = value_row_wide(fb, h, y, sc, "GRAMS", gval, UI_TEXT, MA_FOOD_EDIT, 1);
   y += gap;
   y = value_row_wide(fb, h, y, sc, "TIME", timep, UI_TEXT, MA_FOOD_EDIT, 2);
   y += gap;
   y = value_row_wide(fb, h, y, sc, "DATE", datep, UI_TEXT, MA_FOOD_EDIT, 3);
   y += gap;
   y = value_row_wide(fb, h, y, sc, "YEAR", yearp, UI_TEXT, MA_FOOD_EDIT, 4);
   y += 2 * gap;
   {
      /* TWO COLUMNS OF FIVE CHARACTERS at the value scale, one between
       * them: "9.999" per gram, "999.9" or "9989" for the portion. The
       * labels' seven characters at the label scale sit left of both within
       * the UI_COLS cells ui_fit_scale guarantees, with more than two label
       * cells to spare. */
      const int cell = 5 * 6 * tsc;
      const int pr   = rx - cell - (6 * tsc); /* PER G's right edge */
      const int mid  = pr + (3 * tsc);        /* where the two targets meet */
      draw_str(px, fb, pr - (((str_len("PER G") * 6) - 1) * sc), y, sc, "PER G",
               UI_MUTED);
      draw_str(px, fb, rx - (((str_len("TOTAL") * 6) - 1) * sc), y, sc, "TOTAL",
               UI_MUTED);
      y += lh;
      static const int order[FOOD_NMACRO]        = {FOOD_KCAL, FOOD_CARBS,
                                                    FOOD_PROTEIN, FOOD_FAT};
      static const char *const mlbl[FOOD_NMACRO] = {"CARBS", "PROTEIN", "FAT",
                                                    "KCAL"};
      const long g                               = m->food.food_g;
      for (int r = 0; r < FOOD_NMACRO; r++) {
         const int k    = order[r];
         const long per = m->food.food_macro[k];
         char pv[16];
         char tv[16];
         /* PER G TO THE THOUSANDTH, which is what the food stores. THE
          * TOTAL is per gram times the portion, rounded: grams to a tenth,
          * kcal whole, the resolution a label prints them at. With no
          * portion there is no total, and "--" says so. */
         (void)snprintf(pv, sizeof pv, "%ld.%03ld", per / 1000, per % 1000);
         if (g <= 0) {
            (void)snprintf(tv, sizeof tv, "--");
         } else if (k == FOOD_KCAL) {
            (void)snprintf(tv, sizeof tv, "%ld", ((per * g) + 500) / 1000);
         } else {
            const long t = ((per * g) + 50) / 100;
            (void)snprintf(tv, sizeof tv, "%ld.%ld", t / 10, t % 10);
         }
         draw_str(px, fb, x, y + (((7 * tsc) - (7 * sc)) / 2), sc, mlbl[k],
                  UI_TEXT_DIM);
         draw_str(px, fb, pr - (str_len(pv) * 6 * tsc), y, tsc, pv, UI_TEXT);
         draw_str(px, fb, rx - (str_len(tv) * 6 * tsc), y, tsc, tv,
                  g > 0 ? UI_TEXT : UI_MUTED);
         add_hit_ix(h, ui_rect(0, y - (4 * sc), mid, vrow), MA_FOOD_EDIT,
                    5 + k);
         add_hit_ix(h, ui_rect(mid, y - (4 * sc), fb->width - mid, vrow),
                    MA_FOOD_EDIT, 9 + k);
         y += vrow + gap;
      }
   }

   /* Cancel on TOP, the committing button on the BOTTOM -- the app-wide rule
    * the insulin and weight forms both follow. */
   int bw = fb->width - (2 * x);
   y = menu_button(fb, h, x, y, bw, sc, "CANCEL", UI_TEXT, MA_FOOD_DISCARD, 0);
   y += (3 * lh) / 2;
   /* Editing adds DELETE (red) between CANCEL and CONFIRM, mirroring EDIT
    * WEIGHT and EDIT INSULIN. It only opens a confirmation; it never deletes
    * on the tap itself. */
   if (m->food.food_edit) {
      y = menu_button(fb, h, x, y, bw, sc, "DELETE", UI_DANGER, MA_FOOD_DELETE,
                      0);
      y += (3 * lh) / 2;
   }
   (void)menu_button(fb, h, x, y, bw, sc, "CONFIRM", UI_OK, MA_FOOD_CONFIRM, 0);
}

/* THE FOOD LOG: what was eaten, when, and how much.
 *
 * The insulin log's shape, and deliberately so -- the two answer the same
 * question about different records, and a person who has read one should not
 * have to learn the other. Newest first, paginated, and the page count capped
 * by the HIT BUDGET as well as by height (render_inslog carries the argument:
 * add_hit drops targets past UI_MAX_HITS, and a dropped one draws perfectly
 * while being dead to touch).
 *
 * EVERY ROW OPENS ITS ENTRY, now that food_update exists to rewrite one by
 * content. Until it did, the rows were deliberately inert: a row that looks
 * tappable and silently appends a duplicate rather than amending the record is
 * worse than a row that does nothing. */
/* Confirm deleting one food entry. Mirrors the weight and insulin ones: the
 * record being destroyed is spelled out, CANCEL is first and DELETE below it.
 *
 * THE ORIGINAL ENTRY, not the form's current values. Editing the portion and
 * then tapping DELETE would otherwise show the edited number while
 * food_delete removes the row that is on disk -- a confirmation naming a
 * different record than the one it destroys is worse than none. */
void render_fooddel(struct ANativeWindow_Buffer *fb, const struct screen *m,
                    struct hits *h)
{
   uint32_t *px = fb->bits;
   int sc       = ui_fit_scale(fb->width, fb->height, 20);
   int tsc      = FONT_TITLE(sc);
   int lh       = 16 * sc;
   int x        = 4 * sc;
   int y        = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, "DELETE?", UI_DANGER);
   y += 3 * lh;
   char fv[40];
   char when[20];
   (void)snprintf(fv, sizeof fv, "%ld G %s", m->food.food_orig_g,
                  food_type_name(m->food.food_orig_type));
   fmt_date(m->food.food_orig_t, m->tz_off, when, sizeof when);
   draw_str(px, fb, x, y, sc, fv, UI_TEXT);
   y += lh;
   draw_str(px, fb, x, y, sc, when, UI_TEXT_DIM);
   y += 2 * lh;
   draw_str(px, fb, x, y, sc, "THIS CANNOT BE UNDONE.", UI_MUTED);
   y += 2 * lh;
   int bw = fb->width - (2 * x);
   y = menu_button(fb, h, x, y, bw, sc, "CANCEL", UI_TEXT, MA_FOODDEL_NO, 0);
   y += (3 * lh) / 2;
   (void)menu_button(fb, h, x, y, bw, sc, "DELETE", UI_DANGER, MA_FOODDEL_YES,
                     0);
}

/* TODAY RUNS FROM 03:00 LOCAL, not from midnight: a late supper belongs to
 * the day it ended, not to the one that starts while it is being digested.
 * Each total is the entries' grams times what their food is made of, now --
 * the numbers are the food's (food.h), so correcting a food corrects every
 * day it was eaten on. */
void ui_food_today(const struct screen *m, long *tot)
{
   long loc  = m->now + m->tz_off;
   long from = loc - (((loc % 86400) + 86400) % 86400) + (3L * 3600);
   if (loc < from)
      from -= 86400;
   from -= m->tz_off;
   for (int k = 0; k < FOOD_NMACRO; k++)
      tot[k] = 0;
   /* THE DAY'S ENTRIES ONLY: the log is oldest first, so they start at the
    * first one at or after `from`, found by halving -- this runs every frame
    * on the main screen, and the log is years long. */
   int lo = 0;
   int hi = m->food.nlog;
   while (lo < hi) {
      const int mid = lo + ((hi - lo) / 2);
      if (m->food.log[mid].t < from)
         lo = mid + 1;
      else
         hi = mid;
   }
   for (int i = lo; i < m->food.nlog; i++) {
      const struct food_rec *e = &m->food.log[i];
      if (e->t >= from + 86400)
         break;
      for (int j = 0; j < m->food.ntypes; j++)
         if (m->food.types[j].id == e->type)
            for (int k = 0; k < FOOD_NMACRO; k++)
               tot[k] += e->g * (long)m->food.types[j].macro[k];
   }
}

/* THE BAR IS TODAY'S CALORIES AGAINST THE KCAL GOAL: a dark track, green
 * filling towards the goal, amber once past it -- inset from the frame and
 * along the button's bottom edge, 2*sc tall, placed exactly as the EXERCISE
 * button's settling bar is. INSIDE the button's rectangle:
 * the caller's row pitch is fixed, and a bar below it would land on the next
 * control. No goal (0) is no bar. */
int ui_foodlog_button(struct ANativeWindow_Buffer *fb, struct hits *h, int x,
                      int y, int w, int sc, const struct screen *m,
                      const char *name, uint32_t col)
{
   uint32_t *px = fb->bits;
   const int below =
       menu_button(fb, h, x, y, w, sc, name, col, MA_FOODLOG_OPEN, 0);
   const int goal = m->food.goal[FOOD_KCAL];
   if (goal <= 0)
      return below;
   long tot[FOOD_NMACRO];
   ui_food_today(m, tot);
   const long v = (tot[FOOD_KCAL] + 500) / 1000;
   const int bx = x + (3 * sc);
   const int bw = w - (6 * sc);
   const int bh = 2 * sc;
   const int by = below - bh - (2 * sc);
   long fill    = (v * (long)bw) / goal;
   if (fill > bw)
      fill = bw;
   fill_rect(px, fb, bx, by, bw, bh, UI_FOOD_TRACK);
   if (fill > 0)
      fill_rect(px, fb, bx, by, (int)fill, bh,
                v > goal ? UI_FOOD_OVER : UI_FOOD_FILL);
   return below;
}

/* ---- THE FOOD LOG CHART: what each day or week was made of ----
 *
 * ONE BAR PER DAY OF A MONTH, OR PER WEEK OF A YEAR, always a whole calendar
 * month or year from its first day at the left edge, so a bar's place says
 * which day it is without reading the axis. A week bar is the week's DAILY
 * AVERAGE -- its total over the days it has had -- so the two spans share one
 * axis and a week reads against a day. The year's last week is one or two
 * days short of seven, and the current week has only had the days up to
 * today: each is averaged over the days it has, not over seven.
 *
 * A BAR STACKS THE MACROS IN KCAL, carbohydrate on top, then protein, then
 * fat at the base (4, 4 and 9 kcal a gram), and a white mark crosses it at
 * the calories the foods themselves state. The two need not meet: a food's
 * kcal is its label's, and the label's rounding, fibre and alcohol are not
 * in the three macros. Where they part is something to see, not to hide.
 *
 * THE DAY RUNS FROM 03:00, as TODAY's totals do (ui_food_today), so a late
 * supper is on the day it was eaten for. A bar in the future has no days and
 * is not drawn. */
#define FOOD_DAY_SHIFT  (3L * 3600)
#define FOOD_CHART_BARS 54 /* a year's 53 weeks, with one to spare */

struct food_chart {
   struct span_nav nav; /* the month or year shown, and the data's ends */
   long day0;           /* the first day of the span, as a civil day count */
   int nb;              /* bars */
   int days[FOOD_CHART_BARS]; /* days each bar has had up to today; 0 = none */
   long tot[FOOD_CHART_BARS][FOOD_NMACRO]; /* summed g * macro (food.h) */
};

/* The food day of instant `t`, as a civil day count. */
static long food_day(const struct screen *m, long t)
{
   return ex_civil_day(m, t - FOOD_DAY_SHIFT);
}

static void food_chart_of(const struct screen *m, struct food_chart *c)
{
   const long today = food_day(m, m->now);
   /* THE ENDS OF THE DATA: the log is oldest first, and an entry dated after
    * now (a mistyped year) is not data any span can show. */
   int first = -1;
   int last  = -1;
   if (m->food.nlog > 0)
      first = ui_month_of_day(food_day(m, m->food.log[0].t));
   for (int i = m->food.nlog - 1; i >= 0; i--) {
      if (m->food.log[i].t <= m->now) {
         last = ui_month_of_day(food_day(m, m->food.log[i].t));
         break;
      }
   }
   span_nav_of(&c->nav, m->food.chart_mon, m->food.chart_year,
               ui_month_of_day(today), first, last);
   const long len = span_nav_days(&c->nav, &c->day0);
   c->nb          = (int)(c->nav.year ? (len + 6) / 7 : len);
   if (c->nb > FOOD_CHART_BARS)
      c->nb = FOOD_CHART_BARS;
   const int per = c->nav.year ? 7 : 1;
   for (int k = 0; k < c->nb; k++) {
      const long b0 = c->day0 + ((long)k * per);
      long b1       = b0 + per;
      if (b1 > c->day0 + len)
         b1 = c->day0 + len;
      if (b1 > today + 1)
         b1 = today + 1;
      c->days[k] = b1 > b0 ? (int)(b1 - b0) : 0;
      for (int j = 0; j < FOOD_NMACRO; j++)
         c->tot[k][j] = 0;
   }
   /* THE SPAN'S ENTRIES ONLY, found by halving: two days of slack either
    * side covers any offset, and food_day decides each one exactly. */
   const long t0 = (c->day0 - 2) * 86400;
   const long t1 = (c->day0 + len + 2) * 86400;
   int lo        = 0;
   int hi        = m->food.nlog;
   while (lo < hi) {
      const int mid = lo + ((hi - lo) / 2);
      if (m->food.log[mid].t < t0)
         lo = mid + 1;
      else
         hi = mid;
   }
   for (int i = lo; i < m->food.nlog && m->food.log[i].t < t1; i++) {
      const struct food_rec *e = &m->food.log[i];
      if (e->t > m->now)
         continue;
      const long d = food_day(m, e->t) - c->day0;
      if (d < 0 || d >= len)
         continue;
      const int k = (int)(d / per);
      if (k >= c->nb)
         continue;
      for (int j = 0; j < m->food.ntypes; j++)
         if (m->food.types[j].id == e->type)
            for (int q = 0; q < FOOD_NMACRO; q++)
               c->tot[k][q] += e->g * (long)m->food.types[j].macro[q];
   }
}

/* A bar's daily value of macro `q`, in thousandths of a gram (or of a kcal). */
static long food_bar_v(const struct food_chart *c, int k, int q)
{
   return c->days[k] > 0 ? c->tot[k][q] / c->days[k] : 0;
}

/* The kcal a bar's macros carry, thousandths: 4, 4 and 9 a gram. */
static long food_bar_macro_kcal(const struct food_chart *c, int k)
{
   return (4 * food_bar_v(c, k, FOOD_CARBS)) +
          (4 * food_bar_v(c, k, FOOD_PROTEIN)) +
          (9 * food_bar_v(c, k, FOOD_FAT));
}

/* WHERE BAR k SITS, the renderer's and the picker's one answer: the span
 * inside the frame's side padding cut into nb equal slots. */
#define FOOD_PAD(sc) (4 * (sc))

static int food_slot_x(int k, int nb, int px0, int pw, int sc)
{
   const int inner = pw - (2 * FOOD_PAD(sc));
   return px0 + FOOD_PAD(sc) + (int)(((long)k * inner) / (nb > 0 ? nb : 1));
}

int food_chart_pick(const struct screen *m, int plot_x, int plot_w, int sc,
                    int x)
{
   struct food_chart c;
   food_chart_of(m, &c);
   if (c.nb <= 0)
      return -1;
   int k = 0;
   while (k + 1 < c.nb && x >= food_slot_x(k + 1, c.nb, plot_x, plot_w, sc))
      k++;
   /* A bar still to come has nothing to read, so the finger past today
    * reads today's. */
   while (k > 0 && c.days[k] <= 0)
      k--;
   return c.days[k] > 0 ? k : -1;
}

/* A daily value in thousandths of a kcal, as a height in pixels on a plot
 * `hgt` tall whose top is `ceil_k` kcal. */
static int food_h(long v, int hgt, long ceil_k)
{
   return (int)((v * (long)hgt) / (ceil_k * 1000));
}

/* The plot: a frame, a light grid, the kcal ceiling named at the top left,
 * the day of the month (or the month) along the bottom, the bars, and the
 * calorie goal as a thin white line across them all (none when `goal` is
 * 0). */
static void food_chart_plot(uint32_t *px, const struct ANativeWindow_Buffer *fb,
                            const struct food_chart *c, int px0, int py0,
                            int pw, int ph, int sc, int hilite, int goal)
{
   draw_frame(px, fb, px0, py0, pw, ph, UI_LOG_FRAME);
   long top = 0;
   for (int k = 0; k < c->nb; k++) {
      long v = food_bar_macro_kcal(c, k);
      if (food_bar_v(c, k, FOOD_KCAL) > v)
         v = food_bar_v(c, k, FOOD_KCAL);
      if (v > top)
         top = v;
   }
   /* The goal is on the scale too, so its line is always on the plot. */
   if ((long)goal * 1000 > top)
      top = (long)goal * 1000;
   /* A ROUND CEILING, in 250 kcal steps, so the grid's quarters are whole
    * numbers a reader can count up by. */
   long ceil_k = ((top / 1000) + 249) / 250 * 250;
   if (ceil_k < 250)
      ceil_k = 250;
   const int pad_t = 12 * sc;
   const int pad_b = 11 * sc;
   const int base  = py0 + ph - pad_b;
   const int hgt   = ph - pad_t - pad_b;
   for (int i = 1; i < 4; i++)
      fill_rect(px, fb, px0 + 1, py0 + pad_t + ((hgt * i) / 4), pw - 2, 1,
                UI_LOG_GRID);
   {
      char lab[24];
      (void)snprintf(lab, sizeof lab, "%ld KCAL/DAY", ceil_k);
      draw_str(px, fb, px0 + (4 * sc), py0 + (3 * sc), sc, lab, UI_MUTED);
   }
   for (int k = 0; k < c->nb; k++) {
      const int x0 = food_slot_x(k, c->nb, px0, pw, sc);
      const int x1 = food_slot_x(k + 1, c->nb, px0, pw, sc);
      int gap      = (x1 - x0) / 5;
      if (gap < 1)
         gap = 1;
      const int bw = (x1 - x0) - gap;
      const int bx = x0 + (gap / 2);
      if (k == hilite)
         fill_rect(px, fb, x0, py0 + 1, x1 - x0, ph - 2, UI_FOOD_TRACK);
      /* The bottom labels: every seventh day of a month from the 1st, and
       * the month's initial under the week its 1st falls in. */
      if (!c->nav.year && (k % 7) == 0) {
         char d[4];
         (void)snprintf(d, sizeof d, "%d", k + 1);
         draw_str(px, fb, bx, base + (3 * sc), sc, d, UI_MUTED);
      } else if (c->nav.year) {
         for (int q = 0; q < 12; q++) {
            const long d1 = civil_days(c->nav.mon / 12, q + 1, 1) - c->day0;
            if (d1 / 7 == k) {
               const char ini[2] = {ui_mon_abbr[q][0], 0};
               draw_str(px, fb, bx, base + (3 * sc), sc, ini, UI_MUTED);
            }
         }
      }
      if (c->days[k] <= 0)
         continue;
      /* FROM THE BASE UP: fat, protein, carbohydrate on top. */
      static const int order[3]    = {FOOD_FAT, FOOD_PROTEIN, FOOD_CARBS};
      static const int kcal_g[3]   = {9, 4, 4};
      static const uint32_t col[3] = {UI_FOOD_FAT, UI_FOOD_PROT, UI_FOOD_CARB};
      long below                   = 0;
      for (int s = 0; s < 3; s++) {
         const long v = kcal_g[s] * food_bar_v(c, k, order[s]);
         const int ya = base - food_h(below, hgt, ceil_k);
         const int yb = base - food_h(below + v, hgt, ceil_k);
         if (ya > yb)
            fill_rect(px, fb, bx, yb, bw, ya - yb, col[s]);
         below += v;
      }
      const long kc = food_bar_v(c, k, FOOD_KCAL);
      if (kc > 0) {
         const int t  = sc > 1 ? sc : 2;
         const int ky = base - food_h(kc, hgt, ceil_k);
         fill_rect(px, fb, bx, ky - (t / 2), bw, t, UI_FOOD_KCAL);
      }
   }
   if (goal > 0)
      fill_rect(px, fb, px0 + 1, base - food_h((long)goal * 1000, hgt, ceil_k),
                pw - 2, 1, UI_FOOD_KCAL);
}

/* THE ROW OVER THE PLOT: what span it is and which colour is which, or,
 * while a finger is on a bar, that bar's numbers -- the day (or the week's
 * first day), the three macros in grams in their own colours, and the
 * calories. Every field has a fixed width, so scrubbing moves digits, not
 * columns. */
static void food_chart_row(uint32_t *px, const struct ANativeWindow_Buffer *fb,
                           const struct food_chart *c, int x, int rx, int y,
                           int sc, int scrub)
{
   const int cw = 6 * sc;
   if (scrub >= 0 && scrub < c->nb && c->days[scrub] > 0) {
      long yy = 0;
      long mm = 0;
      long dd = 0;
      civil_ymd(c->day0 + ((long)scrub * (c->nav.year ? 7 : 1)), &yy, &mm, &dd);
      char when[8];
      (void)snprintf(when, sizeof when, "%02ld-%02ld", mm, dd);
      draw_str(px, fb, x, y, sc, when, UI_TEXT);
      static const int q[3]        = {FOOD_CARBS, FOOD_PROTEIN, FOOD_FAT};
      static const char tag[3]     = {'C', 'P', 'F'};
      static const uint32_t col[3] = {UI_FOOD_CARB, UI_FOOD_PROT, UI_FOOD_FAT};
      char kc[16];
      (void)snprintf(kc, sizeof kc, "%4ld KCAL",
                     (food_bar_v(c, scrub, FOOD_KCAL) + 500) / 1000);
      const int kx = rx - (str_len(kc) * cw);
      draw_str(px, fb, kx, y, sc, kc, UI_FOOD_KCAL);
      /* "C123 P123 F123", centred between the date and the calories */
      const int mid = x + (5 * cw);
      const int vx  = mid + (((kx - mid) - (14 * cw)) / 2);
      for (int s = 0; s < 3; s++) {
         char v[8];
         (void)snprintf(v, sizeof v, "%c%3ld", tag[s],
                        (food_bar_v(c, scrub, q[s]) + 500) / 1000);
         draw_str(px, fb, vx + (s * 5 * cw), y, sc, v, col[s]);
      }
      return;
   }
   char span[16];
   span_nav_name(&c->nav, span, (int)sizeof span);
   draw_str(px, fb, x, y, sc, span, UI_TEXT);
   static const char *const leg[4] = {"CARB", "PROT", "FAT", "KCAL"};
   static const uint32_t lcol[4]   = {UI_FOOD_CARB, UI_FOOD_PROT, UI_FOOD_FAT,
                                      UI_FOOD_KCAL};
   int lx                          = rx;
   for (int s = 3; s >= 0; s--) {
      lx -= str_len(leg[s]) * cw;
      draw_str(px, fb, lx, y, sc, leg[s], lcol[s]);
      lx -= cw;
   }
}

void render_foodlog(struct ANativeWindow_Buffer *fb, const struct screen *m,
                    struct hits *h)
{
   uint32_t *px = fb->bits;
   int sc       = ui_fit_scale(fb->width, fb->height, 22);
   int tsc      = FONT_TITLE(sc);
   int lh       = 16 * sc;
   int x        = 4 * sc;
   int rx       = fb->width - (4 * sc);
   int y        = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, "FOOD LOG", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), MA_FOODLOG_BACK,
              0);
   y += 2 * lh;

   /* TODAY'S CALORIES AGAINST THE GOAL, directly under the title: the label,
    * today's total (ui_food_today), a bar filling green towards the goal and
    * amber past it, and the goal at the margin. THE GOAL IS THE TARGET: a
    * tap on it opens the keypad for it. It is the goal the main screen's FOOD
    * button fills its own bar towards. */
   {
      const int cw = 6 * sc;
      long tot[FOOD_NMACRO];
      ui_food_today(m, tot);
      long v = (tot[FOOD_KCAL] + 500) / 1000;
      if (v > 9999)
         v = 9999;
      const int goal = m->food.goal[FOOD_KCAL];
      char vs[8];
      char gs[8];
      (void)snprintf(vs, sizeof vs, "%ld", v);
      (void)snprintf(gs, sizeof gs, "%d", goal);
      /* columns, in cells: the label's 4, the value's 4, the goal's 4 at the
       * margin, a cell of air between each, and the bar in what is left */
      const int vx1 = x + (9 * cw) - sc; /* the value's right edge */
      const int bx0 = x + (10 * cw);
      const int bx1 = rx - (5 * cw);
      draw_str(px, fb, x, y, sc, "KCAL", UI_TEXT_DIM);
      draw_str(px, fb, vx1 - (((str_len(vs) * 6) - 1) * sc), y, sc, vs,
               UI_TEXT);
      if (bx1 > bx0) {
         const int bh = 5 * sc;
         const int by = y + sc;
         fill_rect(px, fb, bx0, by, bx1 - bx0, bh, UI_FOOD_TRACK);
         long fill = goal > 0 ? (v * (long)(bx1 - bx0)) / goal : 0;
         if (fill > bx1 - bx0)
            fill = bx1 - bx0;
         if (fill > 0)
            fill_rect(px, fb, bx0, by, (int)fill, bh,
                      v > goal ? UI_FOOD_OVER : UI_FOOD_FILL);
      }
      draw_str(px, fb, rx - (((str_len(gs) * 6) - 1) * sc), y, sc, gs, UI_TEXT);
      add_hit_ix(h, ui_rect(bx1, y - (3 * sc), fb->width - bx1, lh + (3 * sc)),
                 MA_FOODGOAL, FOOD_KCAL);
   }
   y += lh + (lh / 2);

   if (m->food.nlog <= 0) {
      draw_str(px, fb, x, y, sc, "NOTHING LOGGED YET.", UI_MUTED);
      return;
   }

   /* THE CHART ON TOP, THE TABLE BELOW IT: the buttons, the row that names
    * the span or reads out a bar, and the plot, which takes two fifths of
    * what is left above the table's pager. */
   struct food_chart fc;
   food_chart_of(m, &fc);
   const int bh = 20 * sc;
   span_nav_row(fb, h, &fc.nav, x, rx, y, bh, sc, MA_FOODCHART_MON,
                MA_FOODCHART_SPAN, 0, 0);
   y += bh + (6 * sc);
   food_chart_row(px, fb, &fc, x, rx, y, sc, m->log_scrub);
   y += 7 * sc + (5 * sc);
   const int bottom = fb->height - (fb->height / 24);
   const int nav_y  = bottom - lh - (lh / 2) - (6 * sc);
   const int plot_x = 2 * sc;
   const int plot_w = fb->width - (4 * sc);
   const int plot_h = ((nav_y - y) * 2) / 5;
   food_chart_plot(px, fb, &fc, plot_x, y, plot_w, plot_h, sc, m->log_scrub,
                   m->food.goal[FOOD_KCAL]);
   /* arg carries sc, as the other log plots' do: the picker maps a finger
    * back to a bar at the scale the bars were drawn at. */
   add_hit(h, ui_rect(plot_x, y, plot_w, plot_h), ACT_SCRUB, sc);
   y += plot_h + lh;
   /* THE HEADER SITS OVER THE COLUMNS THE ROWS BELOW DRAW: 16 for the
    * instant, 2 of gap, 11 for the padded name -- and the grams right-aligned
    * at the margin, which is where its own column ends. */
   draw_str(px, fb, x, y, sc, "TIME              FOOD", UI_MUTED);
   draw_str(px, fb, rx - (str_len("G") * 6 * sc), y, sc, "G", UI_MUTED);
   y += lh;

   /* Rows between the header and the pager, and no more than the hit budget
    * leaves (see render_inslog: a target past UI_MAX_HITS is dropped,
    * silently). */
   int avail = nav_y - y;
   int per   = avail / lh;
   if (per > UI_MAX_HITS - UI_LOG_FIXED)
      per = UI_MAX_HITS - UI_LOG_FIXED;
   if (per < 1)
      per = 1;
   int npages = (m->food.nlog + per - 1) / per;
   int page   = m->food.log_page;
   if (page < 0)
      page = 0;
   if (page >= npages)
      page = npages - 1;
   /* THE NAME GETS WHAT THE ROW LEAVES, and is what gives way. fmt_date is
    * 16 characters, then 2 of gap, and the grams take the last 4 at the
    * margin; the name has the cells between, up to FOOD_NAME_MAX (20).
    * ui_fit_scale guarantees UI_COLS (33) cells, so the name always has at
    * least 11. draw_str clips silently past the edge, so a name padded past
    * its room would push the quantity -- the one number a food log is read
    * for -- off the screen without a mark; cut with an explicit precision,
    * the name loses its tail where the user can see it has one. Worked out
    * once per screen, so the column is the same on every row.
    *
    * THE GRAMS ARE DRAWN SEPARATELY, right-aligned at the margin, so their
    * column cannot be pushed anywhere by the name beside them. */
   int namew = ((rx - x) / (6 * sc)) - 16 - 2 - 4;
   if (namew > FOOD_NAME_MAX)
      namew = FOOD_NAME_MAX;
   if (namew < 0)
      namew = 0;
   for (int r = page * per; r < (page + 1) * per && r < m->food.nlog; r++) {
      /* the tail is oldest-first; the table shows newest first */
      int ti                   = m->food.nlog - 1 - r;
      const struct food_rec *e = &m->food.log[ti];
      char when[20];
      char row[56];
      char gp[8];
      fmt_date(e->t, m->tz_off, when, sizeof when);
      /* THE NAME, NOT THE ID. An entry whose type is missing renders as an
       * empty column rather than a number nobody can read -- food_type_name
       * answers "" for an id no type has, which is the honest look of a
       * record the vocabulary can no longer name. */
      (void)snprintf(row, sizeof row, "%s  %-*.*s", when, namew, namew,
                     food_type_name(e->type));
      draw_str(px, fb, x, y, sc, row, UI_TEXT_DIM);
      (void)snprintf(gp, sizeof gp, "%4ld", e->g);
      draw_str(px, fb, rx - (str_len(gp) * 6 * sc), y, sc, gp, UI_TEXT_DIM);
      /* THE WHOLE ROW is the target, carrying the TAIL INDEX -- which the
       * dispatcher immediately turns into a copy of the row itself, because
       * an index is only good for as long as the tail is. */
      add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, lh), MA_FOODLOG_EDIT,
                 ti);
      y += lh;
   }

   pager_row(fb, h, x, rx, nav_y, sc, lh, page, npages, MA_FOODLOG_PAGE);
}

/* ---- THE FOOD PICKER: a search over the vocabulary, and where a new food
 * is named ----
 *
 * WHERE `t` OCCURS IN `name`, ignoring case: at the start of the name if it
 * does there, else at the start of a later word, else anywhere -- the place
 * that reads as the match. The offset, or -1 when it does not occur. An empty
 * `t` occurs at the start of every name. */
static int food_match(const char *name, const char *t, int tl)
{
   int best  = -1;
   int brank = 3;
   for (int p = 0; name[p] && brank > 0; p++) {
      int i = 0;
      while (i < tl && name[p + i]) {
         char a = name[p + i];
         char b = t[i];
         if (a >= 'a' && a <= 'z')
            a = (char)(a - 'a' + 'A');
         if (b >= 'a' && b <= 'z')
            b = (char)(b - 'a' + 'A');
         if (a != b)
            break;
         i++;
      }
      if (i < tl)
         continue;
      int r = 2;
      if (p == 0)
         r = 0;
      else if (name[p - 1] == ' ' || name[p - 1] == '-')
         r = 1;
      if (r < brank) {
         brank = r;
         best  = p;
      }
   }
   return best;
}

/* A name in at most `cells` characters, the `ml` from `mo` in the entry's
 * green and the rest dim: the part that matches what is typed is the part
 * the eye compares. */
static void food_hl(uint32_t *px, const struct ANativeWindow_Buffer *fb, int x,
                    int y, int sc, const char *name, int cells, int mo, int ml)
{
   for (int i = 0; name[i] && i < cells; i++) {
      const char c[2] = {name[i], 0};
      draw_str(px, fb, x + (i * 6 * sc), y, sc, c,
               (i >= mo && i < mo + ml) ? UI_OK : UI_TEXT_DIM);
   }
}

/* A PAGE IS FIVE ROWS OF TWO. The screen's targets are the close band, a
 * page of foods, the four pager buttons and the keys -- fixed at every
 * geometry, so the total is checked here rather than measured. */
#define UI_FOODTYPE_ROWS 5
#define UI_FOODTYPE_PER  (2 * UI_FOODTYPE_ROWS)
_Static_assert(1 + UI_FOODTYPE_PER + 4 + UI_LABEL_KEY_HITS <= UI_MAX_HITS,
               "the food picker's close band, foods, pager and keys have "
               "outgrown UI_MAX_HITS");

/* THE PICKER: what is typed in the title bar, the foods containing it below,
 * most eaten first, and the letter keys under them.
 *
 * ONE SCREEN FOR CHOOSING AND FOR NAMING. Typing narrows the list until the
 * food is on it, and a tap picks it; a food the vocabulary does not have is
 * typed in full and OK adds it and picks it (label_commit). Nothing typed
 * lists every food. The order is the vocabulary's own, the one the FOOD LOG
 * makes by use, so filtering never reshuffles what remains. */
void render_foodtype(struct ANativeWindow_Buffer *fb, const struct screen *m,
                     struct hits *h)
{
   uint32_t *px = fb->bits;
   /* The rename editor's scale, so the keys are the same size on both. */
   int sc  = ui_fit_scale(fb->width, fb->height, 30);
   int tsc = FONT_TITLE(sc);
   int lh  = 16 * sc;
   int x   = 4 * sc;
   int rx  = fb->width - (4 * sc);
   int y   = (fb->height / 20) + (8 * sc);

   /* THE ENTRY RIDES IN THE TITLE BAR, after NAME and two cells of gap, in
    * the entry's green with a caret. A name longer than the room before the
    * X shows its end, which is where the typing is. */
   draw_str(px, fb, x, y, tsc, "NAME", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   const char *t = m->entry.entry ? m->entry.entry : "";
   const int tl  = str_len(t);
   {
      char shown[FOOD_NAME_MAX + 2];
      (void)snprintf(shown, sizeof shown, "%.*s_", FOOD_NAME_MAX, t);
      const int ex    = x + (6 * 6 * tsc);
      const int cells = (rx - (7 * tsc) - ex) / (6 * tsc);
      const int sl    = str_len(shown);
      const int from  = (cells > 0 && sl > cells) ? sl - cells : 0;
      draw_str(px, fb, ex, y, tsc, shown + from, UI_OK);
   }
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), MA_FOODTYPE_BACK,
              0);
   y += 2 * lh;

   /* TWO COLUMNS: half of what the margins leave, less one cell of gutter,
    * in cells of the label scale. ui_fit_scale guarantees UI_COLS (33), so
    * each column has at least 16: one for the mark, the rest for the name,
    * cut inside its own column rather than running into its neighbour. The
    * targets meet at the middle of the gutter and span the row's pitch. */
   const int cw    = 6 * sc;
   const int colc  = (((rx - x) / cw) - 1) / 2;
   const int namew = (colc - 1 > FOOD_NAME_MAX) ? FOOD_NAME_MAX : colc - 1;
   const int x2    = x + ((colc + 1) * cw);
   const int mid   = x + (colc * cw) + (cw / 2);
   const int pitch = (3 * lh) / 2;

   int nmatch = 0;
   for (int r = 0; r < m->food.ntypes; r++)
      if (food_match(m->food.types[r].name, t, tl) >= 0)
         nmatch++;
   int npages = (nmatch + UI_FOODTYPE_PER - 1) / UI_FOODTYPE_PER;
   if (npages < 1)
      npages = 1;
   int page = m->food.type_page;
   if (page < 0)
      page = 0;
   if (page >= npages)
      page = npages - 1;

   if (m->food.ntypes <= 0) {
      draw_str(px, fb, x, y, sc, "NO FOODS YET. TYPE ONE,", UI_MUTED);
      draw_str(px, fb, x, y + lh, sc, "THEN OK.", UI_MUTED);
   } else if (nmatch == 0) {
      draw_str(px, fb, x, y, sc, "NO SUCH FOOD YET.", UI_MUTED);
      draw_str(px, fb, x, y + lh, sc, "OK ADDS IT.", UI_MUTED);
   }
   /* ACROSS, THEN DOWN, as the vocabulary's order puts the most eaten in
    * the top rows of both columns. THE CELL CARRIES THE VOCABULARY INDEX,
    * which the dispatcher turns into an id before anything stores it. */
   int k = 0;
   for (int r = 0; r < m->food.ntypes && k < (page + 1) * UI_FOODTYPE_PER;
        r++) {
      const struct food_type *ft = &m->food.types[r];
      const int mo               = food_match(ft->name, t, tl);
      if (mo < 0)
         continue;
      if (k++ < page * UI_FOODTYPE_PER)
         continue;
      const int c     = (k - 1) - (page * UI_FOODTYPE_PER);
      const int right = c % 2;
      const int cx    = right ? x2 : x;
      const int ry    = y + ((c / 2) * pitch);
      /* The food the form holds carries a white mark ahead of its name:
       * coming here from the form's TYPE row, "which is chosen now" is the
       * question the screen answers at a glance. */
      if (ft->id == m->food.food_type)
         draw_str(px, fb, cx, ry, sc, "*", UI_TEXT);
      food_hl(px, fb, cx + cw, ry, sc, ft->name, namew < 0 ? 0 : namew, mo, tl);
      const int ty = ry - ((pitch - (7 * sc)) / 2);
      add_hit_ix(h,
                 right ? ui_rect(mid, ty, fb->width - mid, pitch)
                       : ui_rect(0, ty, mid, pitch),
                 MA_FOODTYPE_PICK, r);
   }
   y += UI_FOODTYPE_ROWS * pitch;

   pager_row(fb, h, x, rx, y, sc, lh, page, npages, MA_FOODPAGE);
   y += 2 * lh;

   ui_letter_grid(fb, h, y, sc);
}
