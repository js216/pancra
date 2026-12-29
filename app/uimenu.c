// SPDX-License-Identifier: GPL-3.0
// uimenu.c --- Settings, and the modal screens reached from them (see uipriv.h)
// Copyright 2026 Jakob Kastelic

#include "uimenu.h"
#include "alarmlogic.h" /* ND_MODE_N: how many labels the mode row has */
#include "colors.h"
#include "exercise.h"
#include "font.h"
#include "insrow.h"  /* INS_SLOW / INS_FAST: which kind a dose row names */
#include "insulin.h" /* struct ins_rec: the doses the INSULIN LOG table draws */
#include "menuview.h"
#include "ndk.h"
#include "plot.h"
#include "sensors.h"  /* sensor types, kinds, marker enum */
#include "settings.h" /* SET_NCOLORS: checked against the palette below */
#include "style.h"
#include "syncstat.h"
#include "uiact.h"
#include "uidraw.h"
#include "uifmt.h"
#include "uimodel.h"
#include "uipriv.h"
#include "weight.h" /* wt_unit_name / wt_to_tenths: the weight rows */
#include <stdint.h>
#include <stdio.h> /* snprintf */

void render_settings(struct ANativeWindow_Buffer *fb, const struct screen *m,
                     struct hits *h)
{
   uint32_t *px = fb->bits;
   /* Bounded by height as well as width -- see ui_fit_scale. Worst case is
    * title (2) + FIVE submenu rows at the pitch below + the separator and the
    * EXPORT DATA button (1 + 25/16), which the 15 below covers with room.
    *
    * Landscape is where this screen is tightest -- 1920x1080, 2340x1080 and
    * 2400x1080 are the geometries that bite -- so the budget is measured
    * there rather than at the portrait size a glance is taken at.
    *
    * WHITESPACE IS WHAT GIVES WAY when the budget is tight, never the font:
    * ui_fit_scale's row count is a cliff, and one more row makes every label
    * on the screen smaller. Three quarters of a blank line between rows still
    * reads as a calm block. */
   int sc  = ui_fit_scale(fb->width, fb->height, 15);
   int tsc = FONT_TITLE(sc);
   int lh  = 16 * sc; /* generous pitch: a blank line between rows */
   /* THREE QUARTERS of a blank line between submenu rows -- see the budget
    * above for what forced it and why it is whitespace that gave way. */
   int rowpitch = (7 * lh) / 4;
   int x        = 4 * sc;
   int rx       = fb->width - (4 * sc);
   int y        = (fb->height / 20) + (8 * sc);

   /* title with a right-aligned X to close */
   draw_str(px, fb, x, y, tsc, "SETTINGS", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   /* generous close target: title + blank line + DISPLAY header */
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 3 * lh), MA_CLOSE, 0);
   /* The same 3*lh title gap as every submenu this screen leads to. SETTINGS
    * was itself the odd one out at 2*lh, so the gap CHANGED as you stepped
    * from it into DISPLAY or DEVICES -- the inconsistency was most visible on
    * exactly the screen the others are entered from. */
   y += 3 * lh;

   /* DISPLAY / ALARM / PERMISSIONS / STEP COUNTING / DEVICES / REMOTE, spaced
    * apart so the doors read as one calm block.
    *
    * THE ORDER IS HOW OFTEN A ROW IS THE REASON SOMEBODY CAME HERE. The three
    * that decide whether the app can do its job at all -- what it shows, how
    * it shouts, and what the OS is letting it do -- come first, because a
    * missed alarm is what sends a user to this screen. What it additionally
    * collects, and the hardware and server it talks to, follow.
    * (The alarm settings live on their own submenu, render_alarm.)
    *
    * NO ELLIPSIS on any of them. "DISPLAY ..." was the only row carrying one,
    * and it said nothing the row did not: every entry here is a door, so an
    * ellipsis on one of five marks nothing and just reads as ragged.
    *
    * DEVICES is a door, not a list: the registry inlined here ties the
    * settings screen's height to how many sensors are paired and pushes
    * EXPORT DATA off the bottom. It has its own screen -- the same one the
    * main screen's big number opens. Its value is the live device
    * count, so the common question ("is everything still connected?") is
    * answered without opening it. */
   menu_row(fb, h, y, sc, lh, "DISPLAY", "", UI_TEXT, MA_DISPLAY_OPEN, 0);
   y += rowpitch;
   menu_row(fb, h, y, sc, lh, "ALARM", "", UI_TEXT, MA_ALARM_OPEN, 0);
   /* HOW THE MAIN ALARM WOULD REACH YOU, and nothing else: speaker, vibrate,
    * in two fixed equally spaced cells, each symbol always in its own place
    * with an empty cell when that output is off.
    *
    * THE ALARM'S OUTPUTS ONLY. Two speakers side by side, one for the alarm
    * and one for the nudge, is a puzzle rather than a legend -- nothing on
    * the row says which is which, so a muted alarm beside an unmuted nudge
    * reads as "sound is on". The alarm is the alert worth knowing about at a
    * glance; the nudge, the stale-data alarm and the new-datapoint dot are
    * all one tap away behind this row, and none of them answers the question
    * this row exists to answer -- if it goes off, will I hear it?
    *
    * RIGHT-ALIGNED ON THE SECOND CELL: 6*sc of pitch and 5*sc of glyph, so
    * 11*sc back from rx puts the vibrate symbol's last column on the margin
    * every other row's value ends at. */
   {
      int iax = rx - (11 * sc);
      if (m->prefs.sound_on)
         draw_icon(px, fb, iax, y, sc, icon_speaker, UI_MUTED);
      if (m->prefs.vib_on)
         draw_icon(px, fb, iax + (6 * sc), y, sc, icon_vibrate, UI_MUTED);
   }
   y += rowpitch;
   /* PERMISSIONS: one summary row -- green OK when everything a CGM needs
    * is granted, red CHECK otherwise -- opening the full submenu. */
   {
      /* WHAT THE APP NEEDS FOR THE JOB IT HAS BEEN GIVEN. The CGM
       * permissions are needed always; the step counter's is needed only
       * while step counting is switched on, so a user who has never wanted it
       * is not shown a standing red CHECK for a permission that would buy
       * them nothing. */
      int ok = 1;
      for (int i = 0; i < NPERMS; i++)
         if (!m->sys.perm[i] && (i != PERM_STEPS || m->food.steps_on))
            ok = 0;
      ok = ok && m->sys.batt_ok && !m->sys.bg_restricted;
      menu_row(fb, h, y, sc, lh, "PERMISSIONS", ok ? "OK" : "CHECK",
               ok ? UI_OK : UI_DANGER, MA_PERMS_OPEN, 0);
      y += rowpitch;
   }
   /* THE ROW IS THE SWITCH. Every other entry on this screen is a door, and
    * this one is not -- there is exactly one thing to decide about step
    * counting and a whole submenu to hold it would be a screen with one
    * control on it. The PLOT has its own way in, the main screen's EX LOG,
    * because looking at the data and deciding whether to collect it are
    * different errands. */
   menu_row(fb, h, y, sc, lh, "STEP COUNTING", m->food.steps_on ? "ON" : "OFF",
            m->food.steps_on ? UI_OK : UI_MUTED, MA_STEPS_TOGGLE, 0);
   y += rowpitch;
   {
      int nlive = 0;
      int nconn = 0;
      for (int i = 0; i < m->dev.nsensors; i++)
         if (!m->dev.sensors[i].old) {
            nlive++;
            nconn += (m->dev.sensors[i].connected != 0);
         }
      /* Bounded by the rows a frame carries, but the compiler only sees an int:
       * clamp so the format cannot be truncated. BOTH ENDS -- only the upper
       * one was clamped, and gcc's range for the value was therefore
       * [INT_MIN, 99], which is 11 characters, not 2. It said so at -O1 (the
       * sanitizer build's optimisation level) and not at -O2, so the gate
       * that runs at -O2 never saw it. */
      if (nlive > 99)
         nlive = 99;
      if (nlive < 0)
         nlive = 0;
      if (nconn > 99)
         nconn = 99;
      if (nconn < 0)
         nconn = 0;
      char dv[24];
      (void)snprintf(dv, sizeof dv, "%d OF %d ON", nconn, nlive);
      menu_row(fb, h, y, sc, lh, "DEVICES", dv,
               (nlive > 0 && nconn == nlive) ? UI_OK : UI_FAINT,
               MA_DEVICES_OPEN, 0);
      y += rowpitch;
   }
   /* REMOTE: the value is the push state -- and, when ON, the age of the
    * last push the server actually acknowledged (2xx) -- so whether
    * datapoints are leaving the phone AND arriving is visible without
    * opening the submenu. */
   char rmv[16] = "OFF";
   if (m->sync.remote_on) {
      if (m->sync.remote_last_ok > 0) {
         char rago[12];
         fmt_ago(m->now, m->sync.remote_last_ok, rago, sizeof rago);
         (void)snprintf(rmv, sizeof rmv, "ON %s", rago);
      } else {
         /* no acknowledged push yet this launch: a bare ON ("ON NEVER"
          * read as if the feature had never worked) */
         (void)snprintf(rmv, sizeof rmv, "ON");
      }
   }
   menu_row(fb, h, y, sc, lh, "REMOTE", rmv,
            m->sync.remote_on ? UI_OK : UI_TEXT, MA_REMOTE_OPEN, 0);

   /* EXPORT DATA closes the screen out: build the combined CSV and open the
    * system share sheet. The device registry is NOT here, inline: it lives on
    * its own screen (render_devices, the DEVICES row above), so this screen's
    * height does not grow with the sensor count.
    *
    * THREE gaps: the button is the one thing on this screen that is not a
    * door into a submenu, and it writes a file and opens a share sheet, so it
    * gets visibly more air than the rows above have between them.
    *
    * ...FALLING BACK TO TWO when the window cannot afford the third. The
    * alternative was raising this screen's row budget, and that drops
    * ui_fit_scale a whole step on a 1080-tall landscape window -- shrinking
    * every label on the screen to buy one blank line. Giving the line up on
    * exactly the geometries that cannot hold it costs nothing anywhere else:
    * every portrait phone keeps the full gap AND its font size. Measured
    * against the button's real height (25*sc, see menu_button). */
   {
      /* STEPPED DOWN AS FAR AS IT TAKES, not once. A single step leaves the
       * button below the surface on the windows where two lines of air is still
       * one too many (1080x784, 1080x1048, 1080x1312, 1200x1568, 1440x1856):
       * menu_button's frame then does not fit, draw_frame drops the whole
       * outline, and the label is drawn with no box around it. */
      int air = 3 * lh;
      while (air > 0 && y + air + (25 * sc) > fb->height)
         air -= lh;
      if (air < 0)
         air = 0;
      y += air;
   }
   menu_button(fb, h, x, y, fb->width - (2 * x), sc, "EXPORT DATA", UI_TEXT,
               MA_EXPORT, 0);
}

/* ---- DEVICES: the whole registry on one screen -- the LIVE devices, a door
 * to the OLD (disconnected) ones, and ADD NEW DEVICE. Reached from the main
 * screen's big number and from the SETTINGS row; both record their origin, so
 * the X returns exactly where the user came from. Never scrolls -- see
 * ui_sensor_capacity(). ---- */

/* Is this CGM's session over for good? The sensor's own verdict outranks
 * arithmetic (same rule as the main screen); otherwise it is over once the
 * session has run past the wear budget AND the grace window on top of it -- a
 * sensor still inside grace keeps streaming, so it is still a legitimate owner
 * of the big number. A sensor with no budget or no session yet is not
 * expired: it has not had its chance. */
int cgm_expired(const struct ui_sensor *s)
{
   if (s->sess_state == SENSOR_STATE_ENDED)
      return 1;
   if (s->wear_len <= 0 || s->session_seconds <= 0)
      return 0;
   return s->session_seconds > s->wear_len + SENSOR_GRACE_S;
}

/* THE LIST'S STATE COLUMN, ABBREVIATED TO FOUR CHARACTERS.
 *
 * Every state a device can report is spelled here at one fixed width, so the
 * column is a column: the eye reads down it rather than re-measuring each row,
 * and the width it does NOT vary by is width the PRIM column can have. The
 * long forms ran from three characters ("OFF") to fifteen ("CONFIRM PAIRING"),
 * and the longest of them decided how far left everything else had to start.
 *
 * The full wording is not lost -- the per-device screen's STATE row still
 * prints s->status verbatim, and that is the screen you open when a state
 * needs explaining. This one is an overview.
 *
 * Mapped from the string rather than from a code because the string is what
 * the model carries: main.c composes CGM states itself and passes the meter's
 * through from the driver's own phase text. An unrecognised state falls back
 * to its first four characters, so a new one is truncated, never blank.
 *
 * PAIR covers both "the bond dialog is waiting" (CGM) and "this meter is not
 * bonded" (meter): in each case nothing proceeds until the user pairs it. */
const char *dev_state_abbrev(const char *st, char *out, int n)
{
   static const struct {
      const char *full, *ab;
   } tab[] = {
       /* CGM */
       {"CONFIRM PAIRING", "PAIR"},
       {"PAIRING",         "PAIR"},
       {"CONNECTED",       "CONN"},
       {"WAITING",         "WAIT"},
       {"WARMUP",          "WARM"},
       {"ENDED",           "OVER"},
       /* meter: the driver's phase text, then its resting states */
       {"HELLO",           "BUSY"},
       {"COUNT",           "BUSY"},
       {"SYNCING",         "BUSY"},
       {"SYNCED",          "SYNC"},
       {"NOTHING NEW",     "SYNC"},
       {"NOT PAIRED",      "PAIR"},
       {"REFUSED",         "DENY"},
       {"BAD DATA",        "JUNK"},
       {"OFF",             "OFF" },
   };

   for (int i = 0; i < (int)(sizeof tab / sizeof tab[0]); i++) {
      const char *a = st;
      const char *b = tab[i].full;
      while (*a && *a == *b) {
         a++;
         b++;
      }
      if (*a == 0 && *b == 0)
         return tab[i].ab;
   }
   int k = 0;
   while (k < 4 && k < n - 1 && st[k]) {
      out[k] = st[k];
      k++;
   }
   out[k] = 0;
   return out;
}

void render_alarm(struct ANativeWindow_Buffer *fb, const struct screen *m,
                  struct hits *h)
{
   uint32_t *px = fb->bits;
   /* 30 rows: three sections of rows, their captions and the blank lines
    * between them, on a screen with no scrolling to recover anything the
    * budget under-counts. Measured bottom is 28.5 rows below the title's
    * start plus the last row's hit box, i.e. 469 sc units against the 480
    * that 30 buys; 29 buys 464 and is NOT enough. Re-measure this number
    * whenever a row is added -- it is not a round guess. */
   int sc  = ui_fit_scale(fb->width, fb->height, 30);
   int tsc = FONT_TITLE(sc);
   int lh  = 16 * sc;
   int x   = 4 * sc;
   int rx  = fb->width - (4 * sc);
   int y   = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, "ALARM", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), MA_ALARM_BACK, 0);
   /* WHY THE LOW ALARM MAY NOT BE HEARD, and how to put it right, in the
    * alarm's red on the line above the ALARM section: the main screen's
    * flashing OFF opens this screen, and this is the answer it is opened
    * for. In the gap the title leaves, so no row below it moves. */
   {
      const enum alarm_off_why why = alarm_off(m);
      if (why != AOFF_NONE)
         draw_str(px, fb, x, y + (2 * lh) - (2 * sc), sc,
                  alarm_off_text(why, m->prefs.units), UI_ALERT);
   }
   y += 3 * lh;

   /* THREE SECTIONS, and the order is the point.
    *
    * ALARM first: the persistent, wake-you-up band, and the one that should
    * be set once to a conservative value and then left alone. NUDGE second:
    * the wider band that fires once, quietly, and is meant to be ignorable.
    * Keeping them visibly separate is what stops the alarm being edited as a
    * stand-in for the nudge -- the habit whose failure mode is an alarm left
    * parked somewhere it can no longer help. See alarmlogic.h.
    *
    * BEEP last: sounds that only inform, about the data's timing rather than
    * its value -- one as each reading arrives, one on a 5-minute clock just
    * before the next is due. */
   menu_head(fb, h, y, sc, lh, "ALARM");
   y += (3 * lh) / 2;
   thresh_menu_row(fb, h, y, sc, lh, "LOW", m->prefs.alarm_low, m->prefs.units,
                   0, MA_ALARM_LOW);
   y += 2 * lh;
   thresh_menu_row(fb, h, y, sc, lh, "HIGH", m->prefs.alarm_high,
                   m->prefs.units, 1, MA_ALARM_HIGH);
   y += 2 * lh;
   /* An enabled state reads GREEN, off stays white -- on/off is visible
    * from the colour alone, before reading a word. */
   menu_row(fb, h, y, sc, lh, "SOUND", m->prefs.sound_on ? "ON" : "OFF",
            m->prefs.sound_on ? UI_OK : UI_TEXT, MA_SOUND, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "VIBRATION", m->prefs.vib_on ? "ON" : "OFF",
            m->prefs.vib_on ? UI_OK : UI_TEXT, MA_VIB, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "DISCONNECT",
            ui_disc_lbl[(unsigned)m->prefs.disc & 3U],
            m->prefs.disc ? UI_OK : UI_TEXT, MA_DISC, 0);
   y += (5 * lh) / 2; /* two rows' worth, i.e. a blank line between sections */

   menu_head(fb, h, y, sc, lh, "NUDGE");
   y += (3 * lh) / 2;
   thresh_menu_row(fb, h, y, sc, lh, "LOW", m->prefs.nudge_low, m->prefs.units,
                   0, MA_NUDGE_LOW);
   y += 2 * lh;
   thresh_menu_row(fb, h, y, sc, lh, "HIGH", m->prefs.nudge_high,
                   m->prefs.units, 1, MA_NUDGE_HIGH);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "SOUND", m->prefs.nudge_sound ? "ON" : "OFF",
            m->prefs.nudge_sound ? UI_OK : UI_TEXT, MA_NUDGE_SOUND, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "VIBRATION", m->prefs.nudge_vib ? "ON" : "OFF",
            m->prefs.nudge_vib ? UI_OK : UI_TEXT, MA_NUDGE_VIB, 0);
   y += (5 * lh) / 2;

   menu_head(fb, h, y, sc, lh, "BEEP");
   y += (3 * lh) / 2;
   menu_row(
       fb, h, y, sc, lh, "NEW DATAPOINT",
       ui_newdata_lbl[(unsigned)m->prefs.newdata_mode % (unsigned)ND_MODE_N],
       m->prefs.newdata_mode ? UI_OK : UI_TEXT, MA_NEWDATA, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "5 MIN",
            ui_beep5_lbl[(unsigned)m->prefs.beep5 % (unsigned)BEEP5_MODE_N],
            m->prefs.beep5 ? UI_OK : UI_TEXT, MA_BEEP5, 0);
}

/* ---- EXPORT DATA menu (opened from SETTINGS' EXPORT DATA button) ---- */

void render_export(struct ANativeWindow_Buffer *fb, const struct screen *m,
                   struct hits *h)
{
   uint32_t *px = fb->bits;
   int sc       = ui_fit_scale(fb->width, fb->height, 16);
   int tsc      = FONT_TITLE(sc);
   int lh       = 16 * sc;
   int x        = 4 * sc;
   int rx       = fb->width - (4 * sc);
   int y        = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, "EXPORT DATA", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), MA_EXP_BACK, 0);
   y += 3 * lh;

   static const char *const rng[3] = {"30 D", "1 Y", "ALL"};
   menu_row(
       fb, h, y, sc, lh, "RANGE",
       rng[(m->sys.exp_range >= 0 && m->sys.exp_range < 3) ? m->sys.exp_range
                                                           : 2],
       UI_TEXT, MA_EXP_RANGE, 0);
   y += 2 * lh;
   chk_row(fb, h, y, sc, lh, "GLUCOSE", m->sys.exp_glu, MA_EXP_GLU);
   y += 2 * lh;
   chk_row(fb, h, y, sc, lh, "DEVICES", m->sys.exp_dev, MA_EXP_DEV);
   y += 2 * lh;
   chk_row(fb, h, y, sc, lh, "INSULIN", m->sys.exp_ins, MA_EXP_INS);
   y += lh;
   chk_row(fb, h, y, sc, lh, "WEIGHT", m->sys.exp_wt, MA_EXP_WT);
   y += 3 * lh;

   /* The one acting control. With every section unticked there is nothing
    * to build, so the button greys out and records no target. */
   /* ALL FOUR SECTIONS, matching what the handler actually builds. A section
    * missing from this test is a ticked checkbox over the words NOTHING
    * SELECTED, with no target recorded -- the screen contradicting itself and
    * that section unexportable on its own. */
   int any =
       m->sys.exp_glu || m->sys.exp_dev || m->sys.exp_ins || m->sys.exp_wt;
   int bw = fb->width - (2 * x);
   if (any)
      menu_button(fb, h, x, y, bw, sc, "EXPORT", UI_OK, MA_EXP_GO, 0);
   else
      draw_str(px, fb, x, y, sc, "NOTHING SELECTED", UI_MUTED);
   /* THE REFUSAL, WHERE THE TAP WAS. Under the button, so the eye
    * that is still on it sees why nothing opened. It says TRY AGAIN because
    * that is the honest instruction: the failure is a bridge that was not
    * there this time (a share sheet dismissed as the activity went away, a
    * method that could not be resolved), and the next tap usually works. */
   if (m->sys.exp_failed) {
      y += 2 * lh;
      /* WRAPPED, because it is 33 characters and ink starts at 4*sc: the
       * layout guarantees 33 COLUMNS of width, so the last character of a
       * 33-character line drawn at the margin falls outside it. */
      draw_str(px, fb, x, y, sc, "EXPORT DID NOT START", UI_DANGER);
      y += lh;
      draw_str(px, fb, x, y, sc, "-- TRY AGAIN", UI_DANGER);
   }
}

/* ---- DISPLAY submenu (opened from SETTINGS) ---- */

void render_display(struct ANativeWindow_Buffer *fb, const struct screen *m,
                    struct hits *h)
{
   uint32_t *px = fb->bits;
   /* 24 ROWS: the title's 3, ten settings at two each, and the last one's
    * own line. */
   int sc  = ui_fit_scale(fb->width, fb->height, 24);
   int tsc = FONT_TITLE(sc);
   int lh  = 16 * sc;
   int x   = 4 * sc;
   int rx  = fb->width - (4 * sc);
   int y   = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, "DISPLAY", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), MA_DISPLAY_BACK,
              0);
   y += 3 * lh;

   menu_row(fb, h, y, sc, lh, "ORIENTATION",
            ui_orient_lbl[(unsigned)m->prefs.orient & 3U], UI_TEXT, MA_ORIENT,
            0);
   y += 2 * lh;
   /* "GLUCOSE UNITS", not "UNITS": with a weight unit directly below it, a
    * bare "UNITS" is the row that does not say what it governs. */
   menu_row(fb, h, y, sc, lh, "GLUCOSE UNITS",
            m->prefs.units ? "MMOL/L" : "MG/DL", UI_TEXT, MA_UNITS, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "WEIGHT UNITS", wt_unit_name(m->prefs.wunits),
            UI_TEXT, MA_WUNITS, 0);
   y += 2 * lh;
   /* ALWAYS ON holds the screen awake while the app is open (the historical
    * behaviour); SYSTEM lets the normal display timeout apply. */
   menu_row(fb, h, y, sc, lh, "SCREEN",
            m->prefs.screen_on ? "ALWAYS ON" : "SYSTEM", UI_TEXT, MA_SCREEN, 0);
   y += 2 * lh;
   char pmv[20];
   char pmvv[8];
   fmt_glu(m->plot.plot_max, m->prefs.units, pmvv, sizeof pmvv);
   (void)snprintf(pmv, sizeof pmv, "%s %s", pmvv, UI_LBL(m->prefs.units));
   menu_row(fb, h, y, sc, lh, "PLOT MAX", pmv, UI_TEXT, MA_PLOTMAX, 0);
   y += 2 * lh;
   /* Insulin plot styling, one row PER TYPE -- each opens the full marker
    * picker (shape, colour, size) for that type. The value is the ACTUAL
    * glyph at its configured shape/colour/size, exactly like the
    * per-device MARKER row -- a preview, not a name. */
   static const char *const ins_lbl[2] = {"SLOW INSULIN MARKER",
                                          "FAST INSULIN MARKER"};
   for (int k = 0; k < 2; k++) {
      draw_str(px, fb, x, y, sc, ins_lbl[k], UI_TEXT_DIM);
      if (m->ins.ins_marker[k] == MARK_HIDE) {
         int lw = str_len("OFF") * 6 * sc;
         draw_str(px, fb, rx - lw, y, sc, "OFF", UI_FAINT);
      } else {
         /* glyph reflects the configured SIZE too (plot scaling) */
         int gr = (2 * sc * m->ins.ins_size[k]) / MARK_SIZE_DEF;
         if (gr < sc)
            gr = sc;
         if (gr > 5 * sc)
            gr = 5 * sc;
         plot_marker_glyph(
             (struct plot_fb){px, fb->stride, fb->width, fb->height},
             rx - (6 * sc), y + (3 * sc), gr, m->ins.ins_marker[k],
             ui_sensor_color(m->ins.ins_color[k]));
      }
      add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, lh), MA_INSMARK_OPEN,
                 k);
      y += 2 * lh;
   }
   /* The plot's change points: a shape and a size, each sensor's in its own
    * colour; OFF turns the change band off and gives the plot back its plain
    * scale. */
   draw_str(px, fb, x, y, sc, "DELTA MARKER", UI_TEXT_DIM);
   if (m->prefs.chg_marker == MARK_HIDE) {
      int lw = str_len("OFF") * 6 * sc;
      draw_str(px, fb, rx - lw, y, sc, "OFF", UI_FAINT);
   } else {
      int gr = (2 * sc * m->prefs.chg_size) / MARK_SIZE_DEF;
      if (gr < sc)
         gr = sc;
      if (gr > 5 * sc)
         gr = 5 * sc;
      plot_marker_glyph((struct plot_fb){px, fb->stride, fb->width, fb->height},
                        rx - (6 * sc), y + (3 * sc), gr, m->prefs.chg_marker,
                        UI_TEXT);
   }
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, lh), MA_INSMARK_OPEN,
              MARKPICK_CHG);
   y += 2 * lh;
   /* Status bar value vs plain app icon; lock-screen visibility; and a
    * way back for a swiped-away notification (it also reappears by
    * itself on the next reading). */
   menu_row(fb, h, y, sc, lh, "STATUS BAR",
            m->prefs.statbar_val ? "NUMBER" : "ICON", UI_TEXT, MA_STATBAR, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "LOCK SCREEN",
            m->prefs.lockscr_val ? "SHOW" : "HIDE", UI_TEXT, MA_LOCKSCR, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "NOTIFICATION", "REOPEN", UI_TEXT,
            MA_NOTIF_REOPEN, 0);
}

/* ---- remote push (opened from SETTINGS) ---- */

void render_remote(struct ANativeWindow_Buffer *fb, const struct screen *m,
                   struct hits *h)
{
   uint32_t *px = fb->bits;
   /* 28 rows: title (3, the DISPLAY menu's gap) + three double-pitch setting
    * rows (6) + the two report rows now at double pitch too (4) + the
    * transport note (4) + the API reference (10) + margin. This number only
    * sizes the FONT (ui_fit_scale divides the height by it), and it falls off
    * a cliff -- 31 rows still renders at scale 3 on a 720x1600 phone, 32 drops
    * to 2 and the whole screen goes tiny. Claim what the content actually
    * needs, not more.
    *
    * It was 26 before the spacing was normalised; the two rows that added
    * (one at the title, one between LAST SYNC and LAST STATUS) clipped 3584
    * glyph cells at 828x1792 until this followed them. */
   int sc  = ui_fit_scale(fb->width, fb->height, 28);
   int tsc = FONT_TITLE(sc);
   int lh  = 16 * sc;
   int x   = 4 * sc;
   int rx  = fb->width - (4 * sc);
   int y   = (fb->height / 20) + (8 * sc);

   draw_str(px, fb, x, y, tsc, "REMOTE", UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), MA_REMOTE_BACK,
              0);
   y += 3 * lh; /* the DISPLAY menu's title gap -- the house style */

   const char *sv = (m->sync.remote_server && m->sync.remote_server[0])
                        ? m->sync.remote_server
                        : 0;
   /* PUSH reflects what will actually happen: enabling without a server set
    * shows NO SERVER (amber), not ON -- nothing leaves the phone until one
    * exists, and pretending otherwise would be a silent lie. */
   const char *pv = "OFF";
   uint32_t pc    = UI_TEXT;
   if (m->sync.remote_on && sv) {
      pv = "ON";
      pc = UI_OK;
   } else if (m->sync.remote_on) {
      pv = "NO SERVER";
      pc = UI_SYNC_STALE;
   }
   /* Double pitch between the three setting rows: the blank line makes each
    * an easier touch target (menu_row's hit box spans its own row only). */
   menu_row(fb, h, y, sc, lh, "PUSH", pv, pc, MA_REMOTE_TOGGLE, 0);
   y += 2 * lh;
   menu_row(fb, h, y, sc, lh, "SERVER", sv ? sv : "NOT SET",
            sv ? UI_TEXT : UI_FAINT, MA_REMOTE_IP, 0);
   y += 2 * lh;
   char pt[8];
   (void)snprintf(pt, sizeof pt, "%d", m->sync.remote_port);
   menu_row(fb, h, y, sc, lh, "PORT", pt, UI_TEXT, MA_REMOTE_PORT, 0);
   y += 2 * lh;
   /* The account this phone syncs into, and whether it has been paired with
    * it yet. Both are needed before anything can be sent, so both are shown
    * whether or not they are set -- a missing one must not be invisible. */
   const char *em =
       (m->sync.sync_email && m->sync.sync_email[0]) ? m->sync.sync_email : 0;
   menu_row(fb, h, y, sc, lh, "EMAIL", em ? em : "NOT SET",
            em ? UI_TEXT : UI_FAINT, MA_SYNC_EMAIL, 0);
   y += 2 * lh;
   if (m->sync.sync_paired) {
      menu_row(fb, h, y, sc, lh, "PAIRED", "YES", UI_OK, MA_SYNC_UNPAIR, 0);
      y += 2 * lh;
      /* Only when paired: a restore needs the key, and offering it otherwise
       * would be a row that can only ever fail. */
      menu_row(fb, h, y, sc, lh, "RESTORE", "FROM SERVER", UI_TEXT,
               MA_SYNC_RESTORE, 0);
   } else if (!sv) {
      /* Name the ONE thing standing in the way, top to bottom, rather than
       * "SET BOTH" -- which says something is missing without saying what,
       * and is exactly as unhelpful when only one of them is. */
      menu_row(fb, h, y, sc, lh, "PAIR", "(SET SERVER)", UI_FAINT, MA_SYNC_PAIR,
               0);
   } else if (!em) {
      menu_row(fb, h, y, sc, lh, "PAIR", "(SET EMAIL)", UI_FAINT, MA_SYNC_PAIR,
               0);
   } else {
      menu_row(fb, h, y, sc, lh, "PAIR", "ENTER CODE", UI_TEXT, MA_SYNC_PAIR,
               0);
   }
   y += 2 * lh;
   /* STATUS: when the server last ACKNOWLEDGED something. With push on,
    * this is the one row that says whether the link actually works --
    * "ON" above only means the app intends to send. Not tappable (code
    * -1): it reports, it does not act. */
   {
      char st[16];
      uint32_t scol = UI_FAINT;
      if (!m->sync.remote_on) {
         (void)snprintf(st, sizeof st, "--");
      } else if (m->sync.remote_last_ok > 0) {
         char ago[12];
         fmt_ago(m->now, m->sync.remote_last_ok, ago, sizeof ago);
         (void)snprintf(st, sizeof st, "%s AGO", ago);
         /* Fresh is green; a link that has not been acknowledged in over
          * ten minutes is amber, because that is a backlog building up. */
         scol =
             (m->now - m->sync.remote_last_ok <= 600) ? UI_OK : UI_SYNC_STALE;
      } else {
         (void)snprintf(st, sizeof st, "NEVER");
         scol = UI_SYNC_STALE;
      }
      menu_row(fb, h, y, sc, lh, "LAST SYNC", st, scol, -1, 0);
      /* 2*lh like every other row pair on this screen. These two were the
       * only ones still butted together, which made them read as one
       * two-line row -- and they answer different questions (WHEN the last
       * batch landed vs WHAT the server said about it). */
      y += 2 * lh;
      /* ...and WHAT the server said. Without it a refusal is invisible here,
       * and the screen shows a happy PUSH ON while every batch bounces. */
      const char *rs = (m->sync.remote_status && m->sync.remote_status[0])
                           ? m->sync.remote_status
                           : "--";
      /* Colour by SEVERITY, which the outcome carries.
       *
       * NOT FROM THE TEXT, and not from its first character. Testing
       * rs[0] == '2' asks for an HTTP status code, which this field does not
       * hold, so the green branch is unreachable and success and failure
       * render in identical grey -- the same defect the comment two lines
       * above describes this row as existing to fix. Comparing the text
       * against a list of English phrases fails the same way from the other
       * end: a phrase missing from the list (RESTORED, NOTHING TO RESTORE)
       * renders grey, like a phone that has never
       * synced. A list of strings cannot be checked for completeness; a
       * switch over an enum is checked by the compiler (see syncstat.c). */
      uint32_t rcol = UI_FAINT; /* nothing has been attempted yet */
      switch (sync_outcome_severity(m->sync.remote_outcome)) {
         case SYNC_SEV_GOOD: rcol = UI_OK; break; /* green */
         case SYNC_SEV_WARN:
            rcol = UI_SYNC_WARN;
            break; /* amber: yours to fix */
         case SYNC_SEV_BAD:
            rcol = UI_SYNC_ERR;
            break; /* red, as the keypad
                      refusals use */
         case SYNC_SEV_NONE:
         default: break;
      }
      menu_row(fb, h, y, sc, lh, "LAST STATUS", rs, rcol, -1, 0);
      y += 2 * lh;
   }

   /* A bar while a sync is running. It is the only thing on this screen that
    * moves, and it exists because a sync is otherwise indistinguishable from
    * a server that is quietly refusing everything: LAST SYNC only changes
    * once, at the end, and only if the whole thing worked. */
   if (m->sync.sync_active) {
      y += lh;
      int bar_x = 4 * sc;
      int bar_w = fb->width - (8 * sc);
      int bar_h = 3 * sc;
      draw_frame(px, fb, bar_x, y, bar_w, bar_h, UI_RULE);
      int fill = ((bar_w - (2 * sc)) * m->sync.sync_permille) / 1000;
      if (fill < 0)
         fill = 0;
      if (fill > bar_w - (2 * sc))
         fill = bar_w - (2 * sc);
      /* THROUGH THE PRIMITIVE, like every other painted pixel in this UI. A
       * loop of its own here writes with neither the bounds test nor the NULL
       * test uidraw.c's three leaves all carry -- and the frame drawn on the
       * line above clips and returns while this would write anyway, past the
       * end of the surface on a short enough one. It also counts what it
       * cannot draw, which is how a bar off the bottom of the screen becomes
       * something the log says rather than something nobody sees. */
      /* AND NOTHING IS ASKED FOR AT ZERO WIDTH. fill_rect counts a rectangle it
       * cannot draw, and a sync that has just started is at nought per mille --
       * so calling it anyway reports one clipped unit on a screen where nothing
       * is off-screen, at every sync, which is a false reading in the one
       * instrument that says a layout overflowed. The two sibling bars on the
       * main screen guard the same way. */
      if (fill > 0)
         fill_rect(px, fb, bar_x + sc, y + sc, fill, bar_h - (2 * sc), UI_OK);
      y += bar_h + lh;
      char pctxt[16];
      (void)snprintf(pctxt, sizeof pctxt, "%d%%", m->sync.sync_permille / 10);
      draw_str(px, fb, bar_x, y, sc, "SYNCING", UI_MUTED);
      draw_str(px, fb, fb->width - (4 * sc) - (str_len(pctxt) * 6 * sc), y, sc,
               pctxt, UI_MUTED);
   }
}

/* ---- per-sensor screen: attributes above, actions below ---- */

/* THE MAIN SCREEN'S NINE BUTTONS, in the order they are drawn, three to a
 * row. A row is one subject -- food, then exercise, then weight -- with the
 * thing that records it and then its log, and the right-hand column is
 * insulin: fast, slow, and the log of both. `code` is the touch code a tap
 * dispatches.
 *
 * TWO NAMES EACH: the one to draw where it fits, and a shorter one for a
 * button too narrow for it. Each entry states both rather than deriving one,
 * because where a phrase can be cut is a fact about the phrase.
 *
 * NO TWO ENTRIES MAY SHARE A NAME IN EITHER COLUMN. WEIGHT and WEIGHT LOG sit
 * on the same screen, one starting a weighing and the other opening a table,
 * so every log keeps the word LOG at both lengths. */
static const struct {
   int code;
   const char *name;  /* where it fits */
   const char *brief; /* where it does not */
} ui_sc_tab[] = {
    {MA_FOOD_OPEN,    "FOOD",         "FOOD"    },
    {MA_FOODLOG_OPEN, "FOOD LOG",     "FOOD LOG"},
    {MA_INS_FAST,     "FAST INS",     "FAST"    },
    /* The odd one: every other recording button opens a form and is
     * finished when that form is confirmed, while this one records by being
     * LEFT ALONE. Its level, colour and countdown are not a label -- see
     * ui_exercise_button, which the main screen draws it with. */
    {MA_EXERCISE,     "EXERCISE",     "EXER"    },
    {MA_EXLOG_OPEN,   "EXERCISE LOG", "EX LOG"  },
    {MA_INS_SLOW,     "SLOW INS",     "SLOW"    },
    {MA_WT_OPEN,      "WEIGHT",       "WEIGHT"  },
    {MA_WTLOG_OPEN,   "WEIGHT LOG",   "WT LOG"  },
    {MA_INSLOG_OPEN,  "INSULIN LOG",  "INS LOG" },
};

#define UI_SC_N ((int)(sizeof ui_sc_tab / sizeof ui_sc_tab[0]))

int ui_shortcut_code(int slot)
{
   return (slot >= 0 && slot < UI_SC_N) ? ui_sc_tab[slot].code : 0;
}

const char *ui_shortcut_label(int slot, int brief)
{
   if (slot < 0 || slot >= UI_SC_N)
      return "";
   return brief ? ui_sc_tab[slot].brief : ui_sc_tab[slot].name;
}

/* ---- LOG INSULIN: units / date / time, then CONFIRM or DISCARD. The type
 * (FAST/SLOW) is chosen by the main screen's button and fixed in this form's
 * title. ---- */

/* One "NAME   <big value>" row; tapping the VALUE opens the keypad for
 * exact entry (arrows and steppers proved too fiddly at phone size --
 * typing the digits is faster and cannot overshoot). The whole right
 * half of the row is the tap target. Returns the y below the row. */

/* Order the MARKER picker lists shapes in (grouped filled/empty, HIDE last).
 * DOT is omitted -- it renders identically to SQUARE FILL. */
#define UI_NMARKERS 8
static const int ui_marker_order[UI_NMARKERS] = {
    MARK_CIRCLE,   MARK_CIRCLE_F,   MARK_SQUARE, MARK_SQUARE_F,
    MARK_TRIANGLE, MARK_TRIANGLE_F, MARK_CROSS,  MARK_HIDE};

void render_markpick(struct ANativeWindow_Buffer *fb, const struct screen *m,
                     struct hits *h)
{
   uint32_t *px = fb->bits;
   /* Graphical combined picker: shapes shown as glyphs, colours as full-colour
    * buttons, and a size row previewing the CURRENT shape+colour at each size.
    * All selections update in place; the title-row X returns to the device. */
   int sc  = ui_fit_scale(fb->width, fb->height, 22);
   int tsc = FONT_TITLE(sc);
   int lh  = 16 * sc;
   int x   = 4 * sc;
   int rx  = fb->width - (4 * sc);
   int y   = (fb->height / 20) + (8 * sc);
   /* The picker edits either the SELECTED SLOT's styling (old devices
    * keep their slot, so this works for them exactly like a live one) or,
    * in markpick_ins mode, the INSULIN marker -- shape only, drawn white,
    * X back to settings. */
   int ins  = (m->ins.markpick_ins >= 0); /* which insulin type, or a sensor */
   int ity  = (ins && m->ins.markpick_ins == INS_FAST) ? INS_FAST : INS_SLOW;
   int okk  = !ins && (m->dev.sel >= 0 && m->dev.sel < m->dev.nsensors);
   int back = MA_INSMARK_BACK;
   int back_ix = 0;
   int curm    = m->ins.ins_marker[ity];
   int curc    = m->ins.ins_color[ity];
   int curs    = m->ins.ins_size[ity];
   if (!ins) {
      back    = MA_SENSOR;
      back_ix = m->dev.sel >= 0 ? m->dev.sel : 0;
      curm    = okk ? m->dev.sensors[m->dev.sel].marker : 0;
      curc    = okk ? m->dev.sensors[m->dev.sel].color : 0;
      /* size 0 means UNSET, i.e. the default (sensors.h) -- so resolve it the
       * way the list row and the SIZE preview already do. Passing the raw 0
       * through made the SIZE row highlight no cell at all, so a sensor that
       * had never been styled showed no current selection. */
      curs = (okk && m->dev.sensors[m->dev.sel].size >= 1)
                 ? m->dev.sensors[m->dev.sel].size
                 : MARK_SIZE_DEF;
   }
   const int chg = m->ins.markpick_ins == MARKPICK_CHG;
   if (chg) {
      curm = m->prefs.chg_marker;
      curc = m->prefs.chg_color;
      curs = m->prefs.chg_size;
   }
   /* The change points take each sensor's colour, so their picker offers a
    * shape and a size only. */
   uint32_t curcol = chg ? UI_TEXT : ui_sensor_color(curc);

   /* short titles: at title scale the full "SLOW INSULIN MARKER" would
    * run under the X */
   const char *ttl = "MARKER";
   if (chg)
      ttl = "DELTA MARKER";
   else if (ins)
      ttl = (ity == INS_FAST) ? "FAST MARKER" : "SLOW MARKER";
   draw_str(px, fb, x, y, tsc, ttl, UI_TEXT);
   draw_str(px, fb, rx - (6 * tsc), y, tsc, "X", UI_TEXT);
   add_hit_ix(h, ui_rect(0, y - (3 * sc), fb->width, 2 * lh), back, back_ix);
   y += 2 * lh;
   int gw = fb->width - (2 * x);

   /* CELLS ARE SQUARE, SO THEIR SIZE IS BOUNDED BY BOTH AXES.
    *
    * Sizing them from `gw / cols` alone is correct in portrait and badly
    * wrong in landscape: at 1920x1080 the shape grid took 1912/4 = 478 px
    * cells, and the three stacked grids ran some 800 px past the bottom of a
    * 1080-px buffer. Every swatch below the fold was drawn off-screen while
    * still recording a full-size tap target, so the styling picker was
    * unusable in landscape and the gate never saw it -- this screen was
    * absent from the reachability sweep. ui_devices_scale and ui_fit_scale
    * already bound themselves by both axes; this is the same rule.
    *
    * `rows` counts the grid rows only (shape rows + colour + size); the
    * labels and gaps between them are subtracted separately. */
   const int ngrid = chg ? 2 : 3; /* SHAPE, COLOR unless chg, SIZE */
   int gridrows    = ((UI_NMARKERS + 3) / 4) + ngrid - 1;
   int gridav      = fb->height - y       /* what is left below the title */
                     - (ngrid * lh)       /* the grid labels */
                     - ((ngrid * lh) / 2) /* the half-line gap after each */
                     - (lh / 2); /* keep the last row off the very edge */
   int cellmax     = (gridav > gridrows) ? gridav / gridrows : 1;

   /* SHAPE grid: each shape as a glyph in the sensor's own colour. */
   draw_str(px, fb, x, y, sc, "SHAPE", UI_MUTED);
   y += lh;
   {
      int cols = 4;
      int cell = gw / cols;
      if (cell > cellmax)
         cell = cellmax;
      /* Centre what the height cap left over, so a wide screen reads as a
       * deliberate block rather than a grid shoved against the left edge. */
      int gx = x + ((gw - (cols * cell)) / 2);
      for (int i = 0; i < UI_NMARKERS; i++) {
         int mk = ui_marker_order[i];
         int cx = gx + ((i % cols) * cell);
         int cy = y + ((i / cols) * cell);
         if (mk == MARK_HIDE) {
            int lw = str_len("OFF") * 6 * sc;
            draw_str(px, fb, cx + ((cell - lw) / 2),
                     cy + ((cell - (7 * sc)) / 2), sc, "OFF", UI_FAINT);
         } else {
            plot_marker_glyph(
                (struct plot_fb){px, fb->stride, fb->width, fb->height},
                cx + (cell / 2), cy + (cell / 2), cell / 5, mk, curcol);
         }
         draw_frame(px, fb, cx + sc, cy + sc, cell - (2 * sc), cell - (2 * sc),
                    (mk == curm) ? UI_OK : UI_RULE);
         add_hit_ix(h, ui_rect(cx, cy, cell, cell), MA_MARK_PICK, mk);
      }
      y += (((UI_NMARKERS + cols - 1) / cols) * cell) + (lh / 2);
   }

   /* COLOR grid: full-colour buttons. */
   if (!chg) {
      draw_str(px, fb, x, y, sc, "COLOR", UI_MUTED);
      y += lh;
      int cols = UI_NCOLORS;
      int cell = gw / cols;
      if (cell > cellmax)
         cell = cellmax;
      int gx = x + ((gw - (cols * cell)) / 2);
      for (int i = 0; i < UI_NCOLORS; i++) {
         int cx = gx + (i * cell);
         plot_marker_glyph(
             (struct plot_fb){px, fb->stride, fb->width, fb->height},
             cx + (cell / 2), y + (cell / 2), (cell - (4 * sc)) / 2,
             MARK_SQUARE_F, ui_sensor_color(i));
         draw_frame(px, fb, cx + sc, y + sc, cell - (2 * sc), cell - (2 * sc),
                    (i == curc) ? UI_OK : UI_RULE);
         add_hit_ix(h, ui_rect(cx, y, cell, cell), MA_COLOR_PICK, i);
      }
      y += cell + (lh / 2);
   }

   /* SIZE row: the current shape+colour drawn at each of the 5 sizes. */
   draw_str(px, fb, x, y, sc, "SIZE", UI_MUTED);
   y += lh;
   {
      int cols = MARK_SIZE_MAX;
      int cell = gw / cols;
      if (cell > cellmax)
         cell = cellmax;
      int gx    = x + ((gw - (cols * cell)) / 2);
      int shape = (curm == MARK_HIDE) ? MARK_SQUARE_F : curm;
      for (int s = 1; s <= MARK_SIZE_MAX; s++) {
         int cx = gx + ((s - 1) * cell);
         /* Same scaling the plot uses (radius grows linearly with size), so the
          * preview reflects the real on-plot size rather than filling the cell.
          */
         int r = (3 * sc * s) / MARK_SIZE_DEF;
         if (r < 1)
            r = 1;
         plot_marker_glyph(
             (struct plot_fb){px, fb->stride, fb->width, fb->height},
             cx + (cell / 2), y + (cell / 2), r, shape, curcol);
         draw_frame(px, fb, cx + sc, y + sc, cell - (2 * sc), cell - (2 * sc),
                    (s == curs) ? UI_OK : UI_RULE);
         add_hit_ix(h, ui_rect(cx, y, cell, cell), MA_SIZE_PICK, s);
      }
      /* no y advance: the SIZE row is the last thing in this screen */
   }
}

void render_gate(struct ANativeWindow_Buffer *fb, struct hits *h)
{
   uint32_t *px = fb->bits;
   /* Height-bounded, computed from THIS screen's own geometry rather than
    * borrowed from ui_fit_scale.
    *
    * The gate starts at h/12 (not ui_fit_scale's h/20) and lays out at a 12*sc
    * pitch (not 16*sc): 3 + 15 + 2 rows, a button of 24*sc, then 3 + 5 rows,
    * i.e. the last glyph row ends at h/12 + 365*sc. Approximating that through
    * ui_fit_scale was off by h/30 in the margin and 5*sc in the rows, which was
    * enough to clip the final disclaimer line -- "decisions." -- clean off the
    * bottom at 1080x1920, the most common Android resolution there is. On the
    * one screen whose entire purpose is to say this is not for treatment or
    * hypoglycemia decisions. Budget 370 for a little slack. */
   int sc = fb->width / (UI_COLS * 6);
   if (sc < 1)
      sc = 1;
   int gvsc = (fb->height - (fb->height / 12)) / 370;
   if (gvsc < 1)
      gvsc = 1;
   if (gvsc < sc)
      sc = gvsc;
   static const char *lines[] = {
       "PANCRA READS YOUR CGM",
       "SENSOR OVER BLUETOOTH AND",
       "WARNS YOU OF HIGHS AND LOWS.",
       "",
       "IT ASKS FOR:",
       "",
       "BLUETOOTH  FIND + CONNECT",
       "           TO THE SENSOR",
       "NOTIFY     ALERT YOU TO",
       "           HIGHS AND LOWS",
       "BATTERY    KEEP READING IN",
       "           THE BACKGROUND",
       "",
       /* The step counter's permission is deliberately absent: it is asked
        * for only if the user switches step counting on, and a glucose app
        * naming activity data at first run has no visible reason to.
        *
        * TWO LINES, because this screen's row budget is exact (see above)
        * and a third clips the disclaimer off the bottom. */
       "DATA STAYS ON THIS PHONE",
       "UNLESS YOU ENABLE REMOTE.",
   };
   int tsc = FONT_TITLE(sc);
   int lh  = 12 * sc;
   int x   = 6 * sc;
   int y   = fb->height / 12;
   draw_str(px, fb, x, y, tsc, "PERMISSIONS", UI_TEXT);
   y += 3 * lh;
   for (int i = 0; i < (int)(sizeof lines / sizeof lines[0]); i++) {
      draw_str(px, fb, x, y, sc, lines[i], UI_TEXT_DIM);
      y += lh;
   }
   y += 2 * lh;
   const char *lbl = "CONTINUE";
   int bsc         = FONT_TITLE(sc);
   int lw          = str_len(lbl) * 6 * bsc;
   int gh          = 7 * bsc;
   int padx        = 6 * bsc;
   int pady        = 5 * bsc; /* roomy box around the label */
   int bw          = lw + (2 * padx);
   int bh          = gh + (2 * pady);
   int bx          = (fb->width - bw) / 2;
   draw_frame(px, fb, bx, y, bw, bh, UI_OK);
   draw_str(px, fb, bx + padx, y + pady, bsc, lbl, UI_OK);
   add_hit(h, ui_rect(bx, y, bw, bh), ACT_GATE_CONTINUE, 0);

   /* disclaimer, dim, at the foot of the screen */
   static const char *disc[] = {
       "NOT A MEDICAL DEVICE, AND",
       "NOT AFFILIATED WITH DEXCOM.",
       "FOR AWARENESS ONLY, NOT FOR",
       "TREATMENT OR HYPOGLYCEMIA",
       "DECISIONS.",
   };
   y += bh + (3 * lh);
   for (int i = 0; i < (int)(sizeof disc / sizeof disc[0]); i++) {
      draw_str(px, fb, x, y, sc, disc[i], UI_DISCLAIM);
      y += lh;
   }
}

int ui_shortcut_count(void)
{
   return UI_SC_N;
}
