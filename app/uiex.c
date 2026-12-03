// SPDX-License-Identifier: GPL-3.0
// uiex.c --- The EXERCISE LOG: the table, the correction form, the delete
// Copyright 2026 Jakob Kastelic

/* WHY THE EXERCISE LOG HAS A FORM AT ALL, when nothing here can create a row.
 *
 * Every other log in this app is fed by a form: you open LOG INSULIN, you type
 * the units, you confirm. Exercise is not -- its entries are made by a button
 * that cycles 0-1-2-3 and commits whatever it is left showing (exercise.h).
 * So there is no NEW EXERCISE screen and there must not be one: a second way
 * in would be a second definition of what an exercise record means, and the
 * settling rule is the definition.
 *
 * What this file is for is the other half, which the button cannot do:
 * CORRECTING what it wrote. A level cycled one press too far and left alone
 * for ten seconds is a row nobody meant; a walk logged at the wrong hour is a
 * row in the wrong place. Those are exactly the mistakes the insulin, weight
 * and food logs already let the user fix, and there is no reason this one
 * should be the exception.
 *
 * THE LEVEL IS CYCLED HERE TOO, not typed. Tapping the LEVEL row advances it
 * 1-2-3-1, the same three values the button offers, in the same colours
 * (ui_ex_color). A keypad would accept 0, 4 and 97, all of which
 * exercise_update refuses -- so it would be a control whose whole job is to
 * collect answers that get rejected. */
#include "colors.h"
#include "exercise.h"
#include "font.h" /* str_len: the page counter is centred on its width */
#include "uiact.h"
#include "uidraw.h"
#include "uifmt.h" /* fmt_date: the instant, split into YEAR / MM-DD / HH:MM */
#include "uimodel.h"
#include "uipriv.h"
#include "util.h" /* str_snapshot */

#include "ndk.h"
#include <stdint.h>
#include <stdio.h>

/* The word for a level, which is the user's own judgement and not a
 * measurement -- exrow.h is deliberate about that. The number is shown
 * beside it because the number is what the button shows and what the file
 * holds; the word is what makes a table of bare 1s and 3s readable. */
static const char *ex_level_word(int level)
{
   switch (level) {
      case 1: return "LIGHT";
      case 2: return "MODERATE";
      case 3: return "HARD";
      default:
         /* Not reachable from a loaded record -- ex_row_decode refuses anything
          * outside the domain -- but a form field is a live value and this is
          * what an out-of-range one should look like: obviously wrong, not
          * plausibly something. */
         return "?";
   }
}

void render_exedit(struct ANativeWindow_Buffer *fb, const struct screen *m,
                   struct hits *h)
{
   uint32_t *px = fb->bits;
   int sc       = ui_fit_scale(fb->width, fb->height, 26);
   int tsc      = FONT_TITLE(sc);
   int lh       = 16 * sc;
   int x        = 4 * sc;
   int rx       = fb->width - (4 * sc);
   int y        = (fb->height / 20) + (8 * sc);

   /* ALWAYS "EDIT": this form is only ever reached from a row of the log.
    * There is no logging counterpart to be confused with -- see the top of
    * this file. */
   draw_str(px, fb, x, y, tsc, "EDIT EXERCISE", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   /* X discards -- nothing is written before an explicit CONFIRM. The band is
    * 2*lh - 2*sc rather than 2*lh because value_row's target starts at its
    * y - 4*sc, and a full band reaches into the row below it. */
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, (2 * lh) - (2 * sc)),
              MA_EX_DISCARD, 0);
   y += 2 * lh;

   /* fmt_date renders "YYYY-MM-DD HH:MM"; split it into YEAR / MM-DD / HH:MM
    * exactly as the insulin, weight and food forms do. */
   char dt[20];
   fmt_date(m->food.ex_t, m->tz_off, dt, sizeof dt);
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

   char lv[24];
   (void)snprintf(lv, sizeof lv, "%s %d", ex_level_word(m->food.ex_form_level),
                  m->food.ex_form_level);
   /* IN ITS LEVEL'S COLOUR, so the field says the same thing the main
    * screen's EXERCISE button says about the same number. */
   y = value_row(fb, h, y, sc, "LEVEL", lv,
                 ui_ex_color(m->food.ex_form_level, UI_TEXT), MA_EX_EDIT, 0);
   y += lh;
   y = value_row(fb, h, y, sc, "YEAR", yearp, UI_TEXT, MA_EX_EDIT, 1);
   y += lh;
   y = value_row(fb, h, y, sc, "DATE", datep, UI_TEXT, MA_EX_EDIT, 2);
   y += lh;
   y = value_row(fb, h, y, sc, "START", timep, UI_TEXT, MA_EX_EDIT, 3);
   y += lh;
   /* STOP AND MINUTES ARE ONE FACT, start + duration, shown both ways: the
    * stop is derived, so editing the start or the minutes moves it, and
    * typing a stop sets the minutes.
    *
    * HOW LONG IT LASTED, in minutes, and "--" when the log does not know.
    * A row is written when the level SETTLES, which is its start, so nothing
    * knows the length until the session ends -- 0 is the column's own "not
    * known" (exrow.h) and it has to read as that rather than as a
    * zero-minute session, with no stop either. These are the fields on this
    * form the button cannot supply, which is why they are here. */
   char durp[12];
   char stopp[8];
   /* CLAMPED FOR THE RENDERER ONLY. exercise_update refuses anything past
    * EX_DUR_MAX, so a row this large cannot be written -- but the frame is
    * built from whatever the file held, and a screen must not be the place a
    * corrupted column is discovered. */
   long dur = m->food.ex_form_dur;
   if (dur > EX_DUR_MAX)
      dur = EX_DUR_MAX;
   /* WHOLE MINUTES BETWEEN THE TWO TIMES SHOWN: START and STOP are drawn to
    * the minute, and a start the button wrote carries seconds, so the count is
    * the difference between the two minutes drawn. A session that ends inside
    * the minute it started in reads "<1", never as zero minutes, which would
    * read as unknown. */
   const long end  = m->food.ex_t + dur;
   const long durm = (dur > 0) ? (end / 60) - (m->food.ex_t / 60) : 0;
   if (dur > 0) {
      if (durm > 0)
         (void)snprintf(durp, sizeof durp, "%ld", durm);
      else
         (void)snprintf(durp, sizeof durp, "<1");
      char st[20];
      fmt_date(end, m->tz_off, st, sizeof st);
      str_snapshot(stopp, sizeof stopp, (str_len(st) > 11) ? st + 11 : "");
   } else {
      (void)snprintf(durp, sizeof durp, "--");
      (void)snprintf(stopp, sizeof stopp, "--");
   }
   /* A RUNNING SESSION HAS NO LENGTH YET, and these rows say so instead of
    * offering to collect one. The end press is what writes it -- so neither
    * field is a control here (action -1, no tap target) and both read ACTIVE
    * in the colour the rest of the app uses for something in progress. They
    * become ordinary editable values the moment the button goes back to
    * zero. */
   if (m->food.ex_running) {
      y = value_row(fb, h, y, sc, "STOP", "ACTIVE", UI_BUSY, -1, 0);
      y += lh;
      y = value_row(fb, h, y, sc, "MINUTES", "ACTIVE", UI_BUSY, -1, 0);
   } else {
      y = value_row(fb, h, y, sc, "STOP", stopp, UI_TEXT, MA_EX_EDIT, 4);
      y += lh;
      y = value_row(fb, h, y, sc, "MINUTES", durp, UI_TEXT, MA_EX_EDIT, 5);
   }
   /* WHY THE LAST CONFIRM WAS REFUSED, in the air that already separates the
    * fields from the buttons -- it COSTS NO ROW, so the budget above stands
    * unchanged and no label on this screen gets smaller for it.
    *
    * It has to be here at all because the global status line is drawn on the
    * main screen only: a refusal announced there while this form is open is
    * one nobody sees, and CONFIRM's only other feedback is the screen NOT
    * closing, which is indistinguishable from a tap that missed. */
   if (m->food.ex_err[0])
      draw_str(px, fb, x, y, sc, m->food.ex_err, UI_DANGER);
   y += 2 * lh;

   /* Cancel on TOP, the committing button on the BOTTOM -- the app-wide rule
    * every other form here follows. DELETE (red) sits between them, and only
    * opens a confirmation; it never deletes on the tap itself. */
   int bw = fb->width - (2 * x);
   y = menu_button(fb, h, x, y, bw, sc, "CANCEL", UI_TEXT, MA_EX_DISCARD, 0);
   y += (3 * lh) / 2;
   y = menu_button(fb, h, x, y, bw, sc, "DELETE", UI_DANGER, MA_EX_DELETE, 0);
   y += (3 * lh) / 2;
   (void)menu_button(fb, h, x, y, bw, sc, "CONFIRM", UI_OK, MA_EX_CONFIRM, 0);
}

void render_exdel(struct ANativeWindow_Buffer *fb, const struct screen *m,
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
   /* THE ORIGINAL ROW, not the form's current values. This names what
    * exercise_delete will actually remove, and the two differ the moment the
    * user edits a field and then reaches for DELETE. */
   char ev[40];
   char when[20];
   (void)snprintf(ev, sizeof ev, "%s %d", ex_level_word(m->food.ex_orig_level),
                  m->food.ex_orig_level);
   fmt_date(m->food.ex_orig_t, m->tz_off, when, sizeof when);
   draw_str(px, fb, x, y, sc, ev, ui_ex_color(m->food.ex_orig_level, UI_TEXT));
   y += lh;
   draw_str(px, fb, x, y, sc, when, UI_TEXT_DIM);
   y += 2 * lh;
   draw_str(px, fb, x, y, sc, "THIS CANNOT BE UNDONE.", UI_MUTED);
   y += 2 * lh;
   int bw = fb->width - (2 * x);
   y      = menu_button(fb, h, x, y, bw, sc, "CANCEL", UI_TEXT, MA_EXDEL_NO, 0);
   y += (3 * lh) / 2;
   (void)menu_button(fb, h, x, y, bw, sc, "DELETE", UI_DANGER, MA_EXDEL_YES, 0);
}

void render_exlog(struct ANativeWindow_Buffer *fb, const struct screen *m,
                  struct hits *h)
{
   uint32_t *px = fb->bits;
   int sc       = ui_fit_scale(fb->width, fb->height, 22);
   int tsc      = FONT_TITLE(sc);
   int lh       = 16 * sc;
   int x        = 4 * sc;
   int rx       = fb->width - (4 * sc);
   int y        = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, "EXERCISE LOG", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), MA_EXLOG_BACK, 0);
   y += 2 * lh;

   /* THE STEP COUNT'S ONE LINE, directly under the title.
    *
    * The steps are drawn on this screen's plot, so this is where the feature
    * has to account for itself: the day's total when it is running, and when
    * it is not, why the second curve is missing and how to get it. The
    * sentence is the switch -- naming a screen the user then has to go and
    * find is a direction rather than an answer, and the words promise the tap
    * turns counting on, so anything less makes the line a liar.
    *
    * THE LINE IS THE SPAN'S DAILY AVERAGES of both series (ex_min_avg,
    * ex_step_avg), each in its trace's colour: the plot below is a month or a
    * year of days, and one day's total says nothing about them. */
   /* THE SPAN AND ITS TWO SERIES -- see ex_points, which is the only
    * definition of them and is shared with the scrub picker so the two
    * cannot resolve against different points. */
   struct span_nav nav;
   ex_span_of(m, &nav);
   struct log_pt pts[UI_LOG_PTS];
   long from = 0;
   long to   = 0;
   int npt   = ex_points(m, &nav, pts, UI_LOG_PTS, &from, &to);
   if (!m->food.steps_on) {
      draw_str(px, fb, x, y, sc, "STEPS OFF, PRESS HERE TO ENABLE", UI_MUTED);
      add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, lh + (3 * sc)),
                 MA_STEPS_TOGGLE, 0);
   } else {
      const int cw = 6 * sc;
      long avg     = 0;
      char mins[16];
      char steps[20];
      if (nav.isday) {
         /* A DAY'S OWN TOTALS: the sum of its hours. */
         long tm = 0;
         long ts = 0;
         for (int i = 0; i < npt / 2; i++) {
            tm += pts[i].v;
            ts += pts[(npt / 2) + i].v;
         }
         (void)snprintf(mins, sizeof mins, "%ld MIN", tm);
         (void)snprintf(steps, sizeof steps, "%ld STEPS", ts);
      } else {
         if (ex_min_avg(pts, npt, &avg))
            (void)snprintf(mins, sizeof mins, "%ld MIN", avg);
         else
            (void)snprintf(mins, sizeof mins, "-- MIN");
         if (ex_step_avg(pts, npt, &avg))
            (void)snprintf(steps, sizeof steps, "%ld STEPS", avg);
         else
            (void)snprintf(steps, sizeof steps, "-- STEPS");
      }
      int lx = x;
      draw_str(px, fb, lx, y, sc, nav.isday ? "TOTAL" : "AVG/DAY", UI_MUTED);
      lx += (nav.isday ? 6 : 8) * cw;
      draw_str(px, fb, lx, y, sc, mins, UI_EX_MOD);
      lx += (str_len(mins) + 2) * cw;
      draw_str(px, fb, lx, y, sc, steps, UI_MUTED);
   }
   y += 2 * lh;

   if (m->food.nexlog <= 0) {
      draw_str(px, fb, x, y, sc, "NOTHING LOGGED YET.", UI_MUTED);
      return;
   }
   /* THE PLOT ON TOP, THE TABLE BELOW IT: the span's buttons, the row that
    * names the span or reads out a day, and the plot, a fixed two fifths of
    * the screen as the weight log's is, so neither the plot nor the table
    * can crowd the other out on a tall or a short screen. The buttons sit
    * where the line after the steps line would be, as the FOOD LOG's do. */
   y -= lh / 2;
   const int bh = 20 * sc;
   span_nav_row(fb, h, &nav, x, rx, y, bh, sc, MA_EXCHART_MON, MA_EXCHART_SPAN,
                0, MA_EXCHART_DAY);
   y += bh + (6 * sc);
   const int row_y    = y;
   const int plot_top = y + (12 * sc);
   const int plot_h   = (fb->height * 2) / 5;
   const int nav_y = fb->height - (fb->height / 24) - lh - (lh / 2) - (6 * sc);
   y               = plot_top + plot_h + lh;

   /* THREE COLUMNS, and the header spaces them to where the rows put them:
    * the instant is 16 characters, the level word and its number take 11 with
    * the padding below, and the length follows. */
   /* MIN OVER ITS OWN COLUMN, at the margin. A fixed column offset for it has
    * to be wide enough for ACTIVE, and 29 columns of instant and level plus six
    * of word is 35 -- past the 33 the layout targets, so on a screen where the
    * width is what bounds the scale (1440x3200) the word is cut off with
    * nothing to say it was. */
   draw_str(px, fb, x, y, sc, "TIME              LEVEL", UI_MUTED);
   draw_str(px, fb, rx - (str_len("MIN") * 6 * sc), y, sc, "MIN", UI_MUTED);
   y += lh;

   int avail = nav_y - y;
   int per   = (avail > 0) ? avail / lh : 1;
   if (per > UI_MAX_HITS - UI_LOG_FIXED)
      per = UI_MAX_HITS - UI_LOG_FIXED;
   if (per < 1)
      per = 1;
   int npages = (m->food.nexlog + per - 1) / per;
   int page   = m->food.exlog_page;
   if (page < 0)
      page = 0;
   if (page >= npages)
      page = npages - 1;
   for (int r = page * per; r < (page + 1) * per && r < m->food.nexlog; r++) {
      /* the tail is oldest-first; the table shows newest first */
      int ti                 = m->food.nexlog - 1 - r;
      const struct ex_rec *e = &m->food.exlog[ti];
      char when[20];
      char row[56];
      char durp[12];
      fmt_date(e->t, m->tz_off, when, sizeof when);
      /* HOW LONG IT LASTED, and the running session is not a number.
       *
       * Its length is `now` minus a start that is still moving, so printing
       * one would be a figure that is wrong a second later and that no edit
       * can correct -- the same reason the edit form refuses the field. It
       * says ACTIVE instead, in the colour the rest of the app uses for
       * something in progress.
       *
       * "--" IS NOT THE SAME ANSWER. A row that is open and is NOT the
       * running one never got an end recorded (struct ex_rec) -- the app was
       * killed, or the log predates the column -- and its length is simply
       * unknown. Showing 0 would claim a session that took no time. */
      /* Counted as EDIT EXERCISE counts it: whole minutes between the start
       * and the stop as drawn, "<1" inside one minute. */
      const int running = (ti == m->food.exlog_act);
      long ed           = e->dur;
      if (ed > EX_DUR_MAX)
         ed = EX_DUR_MAX;
      const long durm = (ed > 0) ? ((e->t + ed) / 60) - (e->t / 60) : 0;
      if (running)
         (void)snprintf(durp, sizeof durp, "ACTIVE");
      else if (durm > 0)
         (void)snprintf(durp, sizeof durp, "%ld", durm);
      else if (ed > 0)
         (void)snprintf(durp, sizeof durp, "<1");
      else
         (void)snprintf(durp, sizeof durp, "--");
      /* THE LEVEL IS CLIPPED TO WHAT THE MIN COLUMN LEAVES. Both are drawn on
       * one line -- the instant and the level from the left margin, the length
       * right-aligned at the right -- so the only thing that keeps them apart
       * is the room actually between them. A fixed column width cannot: the
       * scale comes from a floor divide, so the gap in whole character cells
       * varies with the geometry, and at 828x1792 and 1440x3200 a padded level
       * reaches under ACTIVE and the two overprint. */
      int lvlroom =
          ((rx - (str_len(durp) * 6 * sc)) - (x + (18 * 6 * sc))) / (6 * sc);
      if (lvlroom < 0)
         lvlroom = 0;
      if (lvlroom > 11)
         lvlroom = 11;
      /* THE WORD GIVES WAY, NEVER THE NUMBER. The number is what the shortcut
       * button shows and what the file holds, so it is the half that has to
       * match the record; the word is only there to make a column of bare 1s
       * and 3s readable. Clipping the pair as one string cuts from the right
       * and takes the number first, which is the wrong end. */
      int wordroom = lvlroom - 2; /* the space and the digit */
      if (wordroom < 0)
         wordroom = 0;
      /* AND A CUT WORD SAYS IT WAS CUT. draw_str drops what does not fit
       * without a mark, so "MODERATE" arriving as "MODERA" reads as a word this
       * app uses rather than one it shortened. A trailing '>' costs the column
       * it replaces and makes the difference visible -- the same reason
       * draw_title_fit steps a title down a size rather than letting it run off
       * the edge. */
      const char *word = ex_level_word(e->level);
      char lvlw[16];
      if (str_len(word) > wordroom && wordroom >= 2)
         (void)snprintf(lvlw, sizeof lvlw, "%.*s>", wordroom - 1, word);
      else
         (void)snprintf(lvlw, sizeof lvlw, "%.*s", wordroom, word);
      (void)snprintf(row, sizeof row, "%s  %s %d", when, lvlw, e->level);
      /* THE WHOLE ROW IN ITS LEVEL'S COLOUR. A log of exercise is read for
       * its shape -- when the hard days were -- and the colour is what makes
       * that visible in a column of near-identical timestamps. */
      draw_str(px, fb, x, y, sc, row, ui_ex_color(e->level, UI_TEXT_DIM));
      /* THE LENGTH IS DRAWN SEPARATELY so ACTIVE can carry its own colour --
       * the running session is the one row here whose state, not just its
       * value, is worth seeing from across the table. Every other row keeps
       * the level colour the rest of its line has. RIGHT-ALIGNED AT THE MARGIN,
       * under the header's own MIN: the longest value here is ACTIVE, and a
       * column offset wide enough for it runs past the width the layout
       * targets. */
      draw_str(px, fb, rx - (str_len(durp) * 6 * sc), y, sc, durp,
               running ? UI_BUSY : ui_ex_color(e->level, UI_TEXT_DIM));
      /* THE WHOLE ROW is the target, carrying the TAIL INDEX -- which the
       * dispatcher immediately turns into a copy of the row itself, because
       * an index is only good for as long as the tail is. */
      add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, lh), MA_EXLOG_EDIT, ti);
      y += lh;
   }

   pager_row(fb, h, x, rx, nav_y, sc, lh, page, npages, MA_EXLOG_PAGE);

   /* THE ROW OVER THE PLOT: the span and which colour is which, or, while a
    * finger is on the plot, the day under it -- the same swap the weight
    * trend and the glucose plot both make. */
   int scrub = m->log_scrub;
   if (scrub >= 0 && scrub < npt) {
      char when[24];
      char val[24];
      char rhs[24];
      fmt_date(pts[scrub].t, m->tz_off, when, sizeof when);
      /* THE DATE ALONE, AND WITHOUT ITS YEAR: a point is a whole day, not an
       * instant, so the midnight it carries is not a time worth printing, and
       * the span's name says the year. On a day, a point is an hour, and its
       * clock time is what names it. */
      char *lhs = when;
      if (nav.isday) {
         if (str_len(when) > 11)
            lhs = when + 11; /* "HH:MM" */
      } else {
         if (str_len(when) > 5)
            lhs = when + 5;
         if (str_len(lhs) > 5)
            lhs[5] = 0; /* "MM-DD" */
      }
      /* BOTH SERIES FOR THE PICKED DAY, whichever curve the finger landed on.
       * They are the same day and the plot exists to be read across, so
       * answering with only the trace that was nearest would make the reader
       * scrub twice for one question. The day's index within its series is
       * what pairs them: series 0 fills the first half of the array and
       * series 1 the second, so the partner sits exactly npt/2 away.
       *
       * Exercise is what the screen is about and takes the middle; the steps
       * beside it are the comparison it is there to invite. */
      const int half   = npt / 2;
      const int di     = (scrub >= half) ? scrub - half : scrub;
      const long mins  = (di < half) ? pts[di].v : 0;
      const long steps = (half + di < npt) ? pts[half + di].v : 0;
      /* BOTH FIELDS PADDED TO A CONSTANT WIDTH. The right-hand one is
       * anchored by its end, so its own digits keep their columns either
       * way -- but the middle field is centred in what the outer two leave,
       * so anything that changes THEIR width moves it. A day's step count
       * crossing from three digits to four would otherwise nudge the minutes
       * along with it. */
      (void)snprintf(val, sizeof val, "%3ld MIN", mins);
      (void)snprintf(rhs, sizeof rhs, "%5ld %s", steps, ui_steps_word(steps));
      log_scrub_row(px, fb, x, row_y, fb->width - (2 * x), sc, 2 * sc, lhs, val,
                    rhs);
   } else {
      char span[16];
      span_nav_name(&nav, span, (int)sizeof span);
      draw_str(px, fb, x, row_y, sc, span, UI_TEXT);
      const int cw = 6 * sc;
      draw_str(px, fb, rx - (str_len("STEPS") * cw), row_y, sc, "STEPS",
               UI_MUTED);
      draw_str(px, fb, rx - (str_len("MIN STEPS") * cw), row_y, sc, "MIN",
               UI_EX_MOD);
   }

   int pw = fb->width - (2 * x);
   exlog_plot(px, fb, pts, npt, from, to, x, plot_top, pw, plot_h, sc,
              m->tz_off, scrub, nav.isday);
   /* arg carries sc: the shell needs the SAME scale the plot was drawn at to
    * map a finger x back to an entry, and re-deriving it there would be a
    * second copy of the layout that can drift. */
   add_hit(h, ui_rect(x, plot_top, pw, plot_h), ACT_SCRUB, sc);
}

/* ================= STEP COUNT ==================================
 *
 * One control and one plot. The control is the whole feature's switch --
 * sampling is off until it is on, and the permission is requested at the
 * moment it is switched on rather than at launch, because a glucose app
 * asking for activity data on first run has no visible reason to.
 */
