// SPDX-License-Identifier: GPL-3.0
// uimodel.h --- ONE immutable frame: everything the renderer is allowed to see
// Copyright 2026 Jakob Kastelic
//
/* THE FUNCTIONAL CORE'S INPUT, and the reason the UI can be tested at all.
 *
 * The UI is a pure function of an immutable snapshot: the shell fills a
 * `struct screen` each frame (model.c), ui_render draws exactly that and
 * nothing else, and a tap is mapped back through the hit table (uiact.h).
 * So the UI can be driven offline: feed a model, get a picture; feed a tap,
 * get an action.
 *
 * THREE EXCEPTIONS, worth knowing before trusting a replay:
 *
 *   - the two plots ask the registry for a device's colour and marker through
 *     sensor_style_of, a global keyed by id and not part of the frame;
 *   - the DEVICES screen asks sensors_writable() and sensors_view_stale()
 *     directly, so two of the four claimants on its line budget are decided
 *     at render time rather than carried in the frame;
 *   - render_olddev CALLS BACK into the menu state (menu_old_rows_set) to
 *     report how many rows it can draw, which the NEXT frame pages by.
 *
 * All three are main-thread-only and read-once-per-render, so a frame is
 * still internally consistent. What they cost is the replay property: the
 * same struct does not necessarily produce the same picture twice.
 *
 * WHY A COPY AND NOT A VIEW. The registry and the driver sessions are mutated
 * from BINDER threads, and the lock order is driver -> registry -> history. A
 * renderer reading them live would either draw a half-shifted row -- one
 * sensor's session age on another's line -- or have to take the registry lock
 * inside the history lock and invert that order. See model.h.
 *
 * Split out of ui.h with the actions and the primitives; ui.h includes all
 * three, so no call site had to change.
 */
#include "syncstat.h" /* enum sync_outcome: what the sync row shows */

#ifndef PANCRA_UIMODEL_H
#define PANCRA_UIMODEL_H

#include "clock.h"
#include "exercise.h" /* struct ex_rec: the EXERCISE LOG table rows */
#include "food.h"     /* struct food_type: the FOOD TYPE picker rows */
#include "insulin.h"  /* struct ins_rec: the INSULIN LOG table rows */
#include "keypad.h"   /* enum keypad_mode: what the keypad collects */
#include "menuview.h" /* NPERMS: this struct carries one flag per permission */
#include "sensors.h"  /* sensor types/kinds the model and renderer share */
#include "settings.h" /* struct prefs: what ui_prefs is copied from */
#include "steps.h"    /* struct step_rec: the frame carries the steps tail */
#include "uifmt.h"    /* UI_MAX_SLOTS and the presentation constants */
#include "weight.h"   /* struct wt_rec: the WEIGHT LOG table rows */
#include <stdint.h>

/* ================= functional-core UI =================================
 * The UI is a pure function of an immutable snapshot: the shell (main.c) fills
 * a `struct screen` each frame, ui_render() draws it and records the touch
 * targets into `struct hits`, and ui_hit() maps a later tap to the action the
 * shell should perform, so the UI can be driven and checked offline (feed a
 * model -> picture; feed a tap -> action). The one thing not carried in the
 * struct is per-device plot styling, which the two plots read from the
 * registry through sensor_style_of. */

enum ui_screen {
   SCR_MAIN,
   SCR_SETTINGS,
   SCR_KEYPAD,
   SCR_DEVLIST,
   SCR_GATE,
   SCR_SENSOR,     /* one sensor: attributes above, actions below */
   SCR_CAL,        /* that sensor's calibration panel */
   SCR_CALPEND,    /* a calibration is already queued: REPLACE / CANCEL */
   SCR_RESCALE,    /* confirm a rescale value */
   SCR_RESCALEACT, /* rescaling active: CHANGE / STOP */
   SCR_SENSTYPE,   /* pick a sensor type when adding */
   SCR_FORGET,     /* confirm forgetting a sensor */
   SCR_LABEL,      /* rename a sensor (letter keypad) */
   SCR_MARKPICK,   /* the combined marker-shape and colour picker */
   SCR_METERHELP,  /* OneTouch: how-to-connect + Scan button */
   SCR_PAIRCONF,   /* confirm pairing the picked device: YES / NO */
   /* confirm giving up on an armed pairing: KEEP WAITING / STOP */
   SCR_PENDCANCEL,
   /* confirm pulling the server's record back down onto this phone */
   SCR_SYNCRESTORE,
   SCR_INSULIN,  /* LOG INSULIN entry form */
   SCR_DEVICES,  /* the device registry: active, old, and ADD NEW DEVICE */
   SCR_PERMS,    /* permissions + background controls, moved off SETTINGS */
   SCR_OLDDEV,   /* previously-used (forgotten) devices: restyle their trace */
   SCR_RECONF,   /* confirm reconnecting an EXPIRED old device */
   SCR_REMOTE,   /* remote push: enable/disable, server IP and port */
   SCR_INSLOG,   /* insulin dose log: paginated when/type/units table */
   SCR_WEIGHT,   /* LOG WEIGHT entry form */
   SCR_WTLOG,    /* weight log: table + trend plot */
   SCR_WTDEL,    /* confirm deleting a weight entry */
   SCR_DISPLAY,  /* display settings submenu (off SETTINGS) */
   SCR_INSDEL,   /* confirm deleting an insulin dose: DELETE / CANCEL */
   SCR_ALARM,    /* alarm submenu: LOW/HIGH thresholds + outputs */
   SCR_EXPORT,   /* EXPORT DATA: range + section checkboxes + the button */
   SCR_FOOD,     /* LOG FOOD entry form: type, grams, time, date, year */
   SCR_FOODTYPE, /* search the vocabulary and pick a food, or name one */
   SCR_FOODLOG,  /* the food entries, paginated, newest first */
   SCR_FOODDEL,  /* confirm deleting a food entry */
   SCR_EXLOG,    /* the exercise entries, paginated, newest first */
   SCR_EXEDIT,   /* EDIT EXERCISE: level, time, date, year */
   SCR_EXDEL,    /* confirm deleting an exercise entry */
   SCR_GLUHIST,  /* GLUCOSE HISTORY: one month or year at a time */
   SCR_N
};

/* Resolved calibration kinds, for the LAST CAL row (ui_sensor.cal_state). */
enum {
   CAL_ST_NONE = 0,
   CAL_ST_APPLIED,  /* accepted: cal_mgdl is the value */
   CAL_ST_REJECTED, /* the sensor rejected this VALUE (0x34 result) */
   CAL_ST_NOTSUP,   /* the sensor does not permit calibration (0x32) */
   CAL_ST_FAILED    /* never accepted within the retry window */
};

struct ui_point {
   long t;
   int glu;
   int src; /* sensor id, for marker/colour lookup */
   /* THE ENUM, NOT AN int: a plot point's kind decides whether it
    * is drawn as a line vertex or a marker, and as an `int` any number in the
    * app was assignable to it. */
   enum sensor_kind kind;
}; /* one plotted reading */

/* ONE POINT-TO-POINT CHANGE: a CGM reading minus the same sensor's previous
 * reading, when that one is less than PLOT_CHG_GAP_S older (plot.h), at the
 * later reading's instant. The frame carries every sensor's; which sensor's
 * are drawn is the renderer's choice. */
struct ui_chg {
   long t;
   int delta; /* mg/dL */
   int src;   /* the sensor's registry id */
};

/* One configured sensor: everything the list row AND the detail screen need,
 * so the shell hands over a single self-contained snapshot per sensor. */
struct ui_sensor {
   /* Longs first, then ints, then char arrays -- packed to avoid alignment
    * padding (clang-analyzer-optin.performance.Padding). */
   long last;            /* last reading (CGM) or sync (BGM); 0 = never */
   long session_seconds; /* CGM session length */
   long wear_len;        /* nominal wear budget, seconds (0 for a meter) */
   long paired;          /* when this device was registered (warmup display) */
   /* The newest instant this device ever wrote, from the WHOLE log rather
    * than the in-memory tail -- what the LAST SEEN row shows, so a device
    * whose readings have aged out of the window still names a date. Never
    * used to decide whether anything is live: that is `last`. */
   long last_any;
   long rssi_t;       /* wall-clock of the RSSI sample, for its "N M AGO" age */
   long meter_sync_t; /* meter only: when the app last synced it (vs last
                         datapoint) */
   long cal_t;        /* when the last calibration RESOLVED; 0 = never */
   long activation;   /* provenance session start (epoch); for an OLD device,
                       * STARTED/ENDS come from this, not the live clock */
   /* THE SAME WIRE BYTE, carried verbatim: SENSOR_STATE_* names
    * what the app acts on, 0 is "nothing decoded yet", and anything else is
    * a state this build does not know rather than a value to reject. */
   int sess_state;
   int id, type, kind;
   /* 1 when this device has a provenance row, and therefore when `type` and
    * `kind` mean anything. Zero-initialised, `kind` reads as KIND_CGM -- the
    * first of the enum -- so a row whose provenance did not load would draw a
    * meter as a CGM and offer it the primary checkbox. Every control that
    * branches on `kind` must test this first. */
   int have_rec;
   int color, marker, primary, size;
   int old; /* 1 = DISCONNECTED: shown under OLD DEVICES, state EXPIRED, but
             * the SAME full per-device menu; excluded from the live list */
   /* 1 = wear_len was RESOLVED from the model/type, 0 = the user pinned it.
    *
    * The WEAR row must show which, because the two behave differently over
    * time: a resolved length improves when a new model is recognised, a
    * pinned one never does. A G7 paired before the SW14758 (15 Day) model was
    * known, then pinned to 10 by one tap of a two-state toggle, goes on
    * reporting a 10-day budget for a 15-day sensor with nothing on screen to
    * say the model rule was overruled. */
   int wear_auto;
   /* 1 = wear_len is the type default standing in for a model this device
    * has not reported yet (see struct sensor_wear). */
   int wear_prov;
   int glu, trend, predicted, sequence;
   int rssi, rssi_ok, connected;
   /* OS bond state, in the framework's own constants: 0 = never heard,
    * 10 = NONE, 11 = BONDING, 12 = BONDED (dexble_bond_state).
    *
    * Distinct from `connected` and from the Dexcom app-layer auth: a device
    * can be registered, reachable and still unbonded because the user never
    * answered the system pairing dialog. Without this the state is invisible
    * -- the row just never comes alive and nothing says why -- which is the
    * whole reason the bond-state receiver exists. */
   int bond;
   /* Calibration state for this CGM's LAST CAL row. cal_pending!=0 means a
    * calibration is queued and not yet accepted (cal_pending is its mg/dL);
    * otherwise cal_t>0 gives the last RESOLVED calibration, whose kind is
    * cal_state (CAL_ST_*) and value cal_mgdl. */
   int cal_pending;
   int cal_mgdl;
   int cal_state;        /* CAL_ST_* */
   int rescale_pm;       /* active rescale factor (permille); 1000 = none */
   int rescale_pending;  /* target mg/dL awaiting a reading; 0 = none */
   int rescale_rejected; /* last attempt exceeded +-25% and was rejected */
   int rescale_expired;  /* a pending target timed out awaiting a reading */
   /* THE ROW IS AHEAD OF THE DISK. An automatic transition that could not be
    * written stands (there is no second sample to recompute it from), so the
    * row says NOT SAVED until calib_tick's retry lands. See calib.h. */
   int cal_unsaved;
   int rescale_unsaved;
   /* Wide enough for a full sensor_slot.label (sensors.h). Anything shorter
    * cuts the tail off the default meter name "ONETOUCH-AB:CD" -- which is
    * exactly the part of the address that tells two meters apart. */
   char label[20];
   /* SIXTEEN, because the longest state this field carries is fifteen
    * characters ("CONFIRM PAIRING") and it has to arrive whole: a value
    * truncated here no longer matches its own row in dev_state_abbrev's table,
    * so the abbreviation falls through to the generic one and that entry
    * becomes unreachable. A field one character short of its longest value is
    * a lookup that silently misses. */
   char status[16];
   char mac[20], model[24], fw[24], serial[24], code[9];
   /* What the OS Bluetooth list calls this device ("DXCMrb"), from its
    * advertisements. Empty until one is heard. */
   char adv_name[9];
};

struct ui_dev {
   char name[12];
   char mac[20];
   int rssi;
}; /* a scanned sensor */

struct ui_stat {
   int have, tir, avg;
}; /* one rolling-window stat column */

/* THE FRAME MODEL, IN COHESIVE PIECES.
 *
 * `struct screen` was one flat run of about ninety fields. Everything a frame
 * could possibly need was in scope for every renderer, so nothing said which
 * fields the weight table actually reads, or that the keypad renderer has no
 * business with the sensor registry -- and a field added for one screen was
 * indistinguishable from a field the next screen depends on.
 *
 * The pieces below are the answer. Each is a whole, self-contained thing a
 * renderer can be handed just its own part of the model (the weight log's
 * renderer takes `&m->wt`, rather
 * than the entire model), and each is IMMUTABLE for the life of a render call:
 * the shell fills them, the UI only reads them.
 *
 * Field names are unchanged, deliberately. Grouping and renaming at once would
 * have made every one of the ~800 call sites a place to introduce a silent
 * mistake -- and a silent mistake here is a number drawn from the wrong field,
 * which looks like a plausible reading. The grouping is the change; the
 * names stay so the move can be checked mechanically -- rendering every
 * screen before and after must give an identical picture.
 */

/* The current reading and what the sensor says about itself. */
struct ui_reading {
   long t;               /* reading time */
   long session_seconds; /* current session length from the driver */
   /* current reading (glu < 0 => no reading yet) */
   int glu, trend, rssi, rssi_ok, stale;
   /* HOW FAR THE CURRENT READING MOVED since the same sensor's reading before
    * it, mg/dL, when that one is less than PLOT_CHG_GAP_S older (plot.h) --
    * the rule the plot's change points and the scrub use. */
   int delta, have_delta;
   int disc_alarmed; /* stale-data alarm latched (drives the STALE banner) */
   /* session facts from the driver (sess_state: the PRIMARY's SENSOR_STATE_*
    * from its last 4e; the sensor's own verdict outranks arithmetic) */
   int bonded, paired, have_reading, predicted, sequence, sess_state;
   /* 1 when at least one CGM is registered. The STATE/SESSION/PRED block
    * describes a CGM, so with none it must blank to dashes -- never inherit
    * the global status line, which a meter sync leaves reading "SYNCED". */
   int has_cgm;
};

/* The plot and the rolling statistics under it. */
struct ui_plotview {
   const struct ui_point *hist; /* plot history, newest-first (borrowed) */
   /* plot: point count, scrub cursor (-1 = none), span, vertical max */
   int nhist, scrub, plot_hours, plot_max;
   /* The changes for this span, any order (borrowed). */
   const struct ui_chg *chg;
   int nchg;
   /* Seconds CONTINUOUSLY in range, ending at the newest reading; 0 when the
    * newest reading is out of range, which is also when nothing is drawn.
    * See streak_acc_add for the rule, including what a gap in the readings
    * does to it. */
   long streak_s;
   /* THE RECORD THIS ONE IS MEASURED AGAINST, in seconds, or 0 when there is
    * no record yet: the longest run in the log (store_streak) or the one the
    * settings remember, whichever is longer. A frame only reads both; the
    * settings are written on the reading path (reading.c). */
   long best_streak_s;
   struct ui_stat stat[5]; /* rolling stats: 1d / 3d / 7d / 30d / 90d */
   /* THE RIGHT EDGE OF THE WINDOW, an instant: `now` on the main screen, the
    * end of the chosen day, week, month or year on GLUCOSE HISTORY. The plot
    * covers the plot_hours before it. */
   long end;
};

/* A CALENDAR SPAN: a whole calendar month, or the whole year a month is in,
 * from its first day at the left edge, with months counted as year * 12 +
 * month - 1. The FOOD, EXERCISE and GLUCOSE logs show one, and span_nav_row
 * (uidraw.h) is its button row. */
enum span_kind {
   SPAN_MONTH = 0, /* the month shown */
   SPAN_YEAR  = 1, /* the whole year it is in */
   SPAN_3M    = 2, /* it and the two months before it */
   SPAN_DAY   = 3, /* one calendar day, `day` */
};

struct span_nav {
   int mon;     /* the month shown */
   int year;    /* 1 = the whole year `mon` is in */
   int quarter; /* 1 = `mon` and the two months before it */
   int cur;     /* the current month: where a fresh window opens */
   int first;   /* the oldest data's month, the furthest back */
   /* The newest data's month up to now: where >| goes, and the furthest a
    * step forward may take the window and still leave data on it. */
   int last;
   /* THE DAY SPAN, as civil day counts: whether it is shown, the day, and
    * today and the data's first and last days, which bound it as the months
    * bound the others. */
   int isday;
   long day, cur_day, first_day, last_day;
};

/* THE AMBULATORY GLUCOSE PROFILE's resolution: half-hour bins of local time
 * of day, and the five percentiles each bin carries, low to high. */
#define UI_AGP_BINS 48
#define UI_AGP_PCT  5
extern const int ui_agp_pct[UI_AGP_PCT]; /* 5, 25, 50, 75, 95 */

/* WHAT ONE WINDOW OF CGM READINGS ADDS UP TO: how many fell below, inside and
 * above the 70-180 band, and for each half hour of the day the percentiles
 * of every reading taken in it, in mg/dL. `have` is 0 for a bin no reading
 * fell in, whose percentiles are then meaningless. Every CGM's readings
 * count, the way the main screen's TIR counts them. */
struct ui_glusum {
   int n_low, n_in, n_high;
   /* The mean in-range run, in seconds, by the streak's rules; -1 when the
    * window holds none. */
   long mttf_s;

   struct {
      int have;
      short p[UI_AGP_PCT];
   } agp[UI_AGP_BINS];
};

/* GLUCOSE HISTORY: the month or year shown. */
struct ui_gluhist {
   struct span_nav nav;
   /* The window's summary (borrowed), or NULL when there is none. */
   const struct ui_glusum *sum;
};

/* Stored preferences, as VALUES -- never the settings module's globals, so a
 * frame renders the same way whatever happens to them mid-render. */
struct ui_prefs {
   int units, alarm_low, alarm_high, sound_on, vib_on, orient, disc;
   int nudge_low, nudge_high;  /* the one-time heads-up band (alarmlogic.h) */
   int nudge_sound, nudge_vib; /* the nudge's OWN outputs, not the alarm's */
   int wunits;                 /* weight display unit: WT_KG / WT_LB */
   int screen_on; /* 1 = hold the screen awake while open, 0 = follow the OS */
   int newdata_mode; /* an ND_* mode: what a new primary-CGM
                      * datapoint sounds like */
   int beep5;        /* a BEEP5_* mode: the 5-minute beep */
   /* status bar shows the value (vs icon); lock screen shows the notif */
   int statbar_val, lockscr_val;
   /* The change points' marker on the main plot (settings.h's chg_*):
    * MARK_HIDE is the change band switched off. */
   int chg_marker, chg_color, chg_size;
};

/* THE TWO SHARED EDITORS: the numeric keypad and the text field. Neither owns
 * a meaning -- kp_mode / label_field say who asked for it. */
struct ui_entry {
   const char *entry; /* keypad digits typed so far */
   /* Which field the text editor is editing: 0 sensor name, 1 server,
    * 2 account. The editor is shared, and a title that always said NAME made
    * the server and account screens look like the wrong screen. */
   int label_field;
   /* WHICH VALUE the keypad is collecting. The TYPE, not an int: keypad.h
    * includes nothing at all, so carrying the enum across this boundary
    * costs the renderer no dependency and buys a compiler that checks it.
    * What each mode draws -- title, digit slots, unit suffix, decimal point
    * -- is that table's business, not this comment's: a list here says "0 =
    * pairing code, 1 = plot-max entry" and stops there while sixteen modes
    * exist. */
   enum keypad_mode kp_mode;
   /* Why the last entry was refused, or empty. Answering a bad value by
    * clearing the field and saying nothing -- "the cleared entry is the
    * feedback" -- is indistinguishable from a mistyped key, and is exactly how
    * a nudge threshold that is never accepted looks like a broken nudge for
    * weeks. A refusal that does not say why is a refusal the user will
    * repeat. */
   char kp_err[40];
};

/* The sensor registry and the pairing flow over it. */
struct ui_devview {
   const struct ui_dev *devs;       /* scanned sensors (borrowed) */
   const struct ui_sensor *sensors; /* configured sensors (borrowed) */
   const char *mac, *model, *fw, *mfr, *code; /* device-info strings */
   /* Type being added (ADD SENSOR flow), for the PAIR / SELECT titles. */
   const char *add_type; /* display name, e.g. "STELO", "G7" */
   /* The picked device awaiting the SCR_PAIRCONF yes/no (borrowed). */
   const char *pair_name, *pair_mac;
   /* sensor registry: the list in settings, and which one a detail screen is
    * showing (sel indexes `sensors`; -1 when no detail screen is open) */
   int nsensors, sel;
   int stored, ndev;
   int add_kind; /* KIND_CGM / KIND_BGM of that type */
   /* An ARMED pairing awaiting its sensor: the SENSOR_* type, 0 = none. The
    * DEVICES screen shows it as a PENDING row whose tap asks whether to stop
    * waiting (MA_PEND_CANCEL), and SCR_PENDCANCEL names the type from here. */
   /* Capacity, so a refusal to pair is visible BEFORE it happens. Slots
    * count every registered device, live and retired; links count the radio
    * connections, which only live devices hold. */
   int slots_used, slots_max;
   int links_used, links_max;
   int pend_type;
   /* When that pairing was armed, and how many candidates are on the air for
    * it. The elapsed time says the wait is real; the count says whether the
    * app is waiting for a sensor to appear or for the user to choose between
    * the ones that already have. */
   long pend_since;
   int pend_seen;
   int old_page; /* OLD DEVICES: which page of the list is showing */
   /* How many of the frame's retired rows are that page. The frame can carry
    * one further retired device -- the selected one, when it is off the page
    * -- for the per-device screen, and the list must not draw it. */
   int nold_win;
   /* The page size the frame was built with. The list draws and pages by it,
    * and tells the menu what it can really fit for the next frame. */
   int old_rows;
   /* Retired devices in the REGISTRY. `sensors` carries only the page
    * being shown, so counting entries there would under-report. */
   int nold;
   /* Devices IN SERVICE in the registry. The frame carries the newest
    * UI_LIVE_MAX of them, so a larger number here is the screen telling the
    * user the list is a subset. */
   int nlive_all;
   int dev_page; /* DEVICES: which page of the LIVE device list is showing */
   unsigned adv_total;
};

/* The two ways a person overrides the number: calibration and rescale. */
struct ui_calview {
   /* last 0x32/0x34 answers for the selected sensor */
   int cal_have, cal_permitted, cal_status, cal_last_bg, cal_result;
   int cal_pending; /* value awaiting CONFIRM, mg/dL; 0 = none */
   /* RESCALE screens: the value being confirmed (mg/dL), and the factor to show
    * (permille) -- the clamped preview on SCR_RESCALE, the active one on
    * SCR_RESCALEACT. */
   int rescale_entry;
   int rescale_pm;
};

/* The dose form, the dose log, and how doses are drawn on the plot. */
struct ui_insview {
   /* LOG INSULIN form state (ins_t rendered via tz_off). ins_edit means
    * the form edits an existing dose (title EDIT..., red DELETE button). */
   long ins_t;
   /* INSULIN LOG table (borrowed; oldest first, like insulin.h's tail) */
   const struct ins_rec *ins_log;
   int ins_type, ins_milli, ins_edit;
   int ins_nlog, inslog_page;
   int inslog_tab; /* which span the units-per-day plot is showing */
   /* insulin plot styling per type (index INS_SLOW / INS_FAST), and which
    * insulin type the marker picker is editing (-1 = a sensor's) */
   int ins_marker[2], ins_color[2], ins_size[2], markpick_ins;
/* markpick_ins: -1 the marker picker is editing the selected sensor,
 * INS_SLOW / INS_FAST an insulin type, MARKPICK_CHG the change points. */
#define MARKPICK_CHG 2
};

/* WEIGHT log table (SCR_WTLOG) and entry form (SCR_WEIGHT). `wt` is the
 * shell's tail, oldest first; wt_page is the table's page. The form's value is
 * in TENTHS of the display unit, the shape the keypad accepts. */
struct ui_wtview {
   const struct wt_rec *wt;
   /* The entry EDIT WEIGHT is editing, as it was on disk. The delete
    * confirmation must name THIS, not the form's current (possibly edited)
    * value -- it is what weight_delete will actually remove. */
   long wt_orig_t, wt_orig_g;
   long wt_t;
   int nwt, wt_page;
   int wt_edit; /* 1 = the form is EDITING an entry, not logging a new one */
   int wt_tab;  /* index into ui_wt_days: the plot's span */
   int wt_tenths;
};

/* FOOD: the vocabulary the picker shows (SCR_FOODTYPE) and the entry form
 * (SCR_FOOD). `types` is a frame-owned snapshot, in the order they were added.
 *
 * `food_type` is the id the form currently holds, NOT an index into `types`:
 * adding a food from the picker grows that table, and an index would then name
 * a different food than the one that was chosen. The id is stable for the life
 * of the vocabulary, which is exactly the property a form needs to hold on to
 * across a trip through the picker. */
struct ui_foodview {
   const struct food_type *types;
   int ntypes, type_page;
   long food_t;   /* the entry instant the form holds */
   int food_type; /* the chosen type id; FOOD_TYPE_NONE = nothing chosen yet */
   int food_g;    /* grams */
   int food_edit; /* 1 = editing an existing entry, not logging a new one */
   /* The entry EDIT FOOD is editing, as it was on disk. The delete
    * confirmation must name THIS, not the form's current (possibly edited)
    * values -- it is what food_delete will actually remove. */
   long food_orig_t, food_orig_g;
   int food_orig_type;
   /* What the chosen food is made of, as the form holds it (food.h's
    * thousandths, indexed FOOD_CARBS...), and the day's goals. */
   int food_macro[FOOD_NMACRO];
   int goal[FOOD_NMACRO];
   /* The EXERCISE button: what it shows, and how much of the settling period
    * is left. `ex_remaining` is 0 when nothing is pending, which is also what
    * makes the progress bar disappear. */
   int ex_level, ex_remaining;
   /* THE FOOD LOG table (SCR_FOODLOG). A frame-owned snapshot, newest last
    * like the tail it comes from; the table renders it newest FIRST. */
   const struct food_rec *log;
   int nlog, log_page;
   /* THE FOOD LOG CHART: the month it is on (year * 12 + month - 1, local;
    * -1 = the current one) and 1 when it shows that month's whole year. */
   int chart_mon, chart_year;
   /* THE EXERCISE LOG table (SCR_EXLOG) and the entry SCR_EXEDIT holds, on
    * the same terms: a frame-owned snapshot, oldest first, rendered newest
    * first. `ex_edit` is 1 while an existing row is being corrected -- which
    * is the only way this form is ever open, since a NEW entry is made by the
    * button and its settling rule, never by typing. The two orig fields are the
    * row as it was on disk, which is what the delete confirmation must name and
    * what exercise_update matches on. */
   const struct ex_rec *exlog;
   int nexlog, exlog_page;
   /* WHICH ROW OF `exlog` IS THE RUNNING SESSION, or -1 for none. Resolved
    * from exercise_active rather than re-derived here: "the newest row while
    * it is still open" is one rule, and a renderer holding its own copy of it
    * is how the table and the button come to disagree. */
   int exlog_act;
   /* THE EXERCISE LOG PLOT's month (year * 12 + month - 1, local; -1 = the
    * current one), the enum span_kind around it, and the day the day span
    * shows (a civil day count; -1 = today). */
   int exchart_mon, exchart_span;
   long exchart_day;
   /* STEP COUNT: the switch, whether the counter is actually answering, and
    * the log tail. The steps are drawn on the EXERCISE LOG's plot, over the
    * same span, so there is no separate span to carry here. */
   int steps_on, steps_live;
   const struct step_rec *steps;
   int nsteps;
   long ex_t;        /* the instant the form holds */
   long ex_form_dur; /* the duration it holds, SECONDS, 0 = not known */
   int ex_edit;      /* 1 = correcting an existing entry */
   /* 1 = the row being corrected is the session running right now, so its
    * length is not settled: the MINUTES row reads ACTIVE and is not a
    * control. See exercise_row_running. */
   int ex_running;
   /* Why the last CONFIRM on the edit form was refused; empty when there is
    * nothing to say. COPIED into the frame, like every other borrowed text. */
   char ex_err[26];
   int ex_form_level; /* the level the form holds, EX_MIN..EX_MAX */
   long ex_orig_t;
   int ex_orig_level;
};

/* Cloud sync: the account, the server, and what the last attempt got back. */
struct ui_syncview {
   long remote_last_ok;       /* last server-acknowledged push; 0 = never */
   long counting_since;       /* when this process began; remote_last_ok
                               * counts acknowledgements from here */
   const char *remote_server; /* sync server, name or IP; "" = not set */
   const char *sync_email;    /* the account being paired to; "" = not set */
   /* HOW THE LAST ATTEMPT ENDED: an enum sync_outcome (syncstat.h) and the
    * label derived from it. SYNC_IDLE = nothing attempted yet. Failures were
    * once invisible outside logcat; then they were English strings the
    * renderer pattern-matched, and two of them matched nothing. The screen
    * colours by sync_outcome_severity(), never by reading the words. */
   /* THE ENUM, NOT AN int. A frame is a snapshot of typed state,
    * and this field spent it: the renderer colours by
    * sync_outcome_severity() and a plain int here made every other numbering
    * scheme in the app assignable to it. */
   enum sync_outcome remote_outcome;
   const char *remote_status;
   int sync_paired;            /* 1 once an app identity is stored */
   int sync_active;            /* 1 while a sync is in flight */
   int sync_permille;          /* 0..1000, ALREADY SMOOTHED by main.c so the
                                * renderer stays a pure function of this
                                * struct, and so draws deterministically */
   int remote_on, remote_port; /* remote push enabled; server TCP port */
};

/* What Android is currently allowing us to do, plus the export menu. */
struct ui_sysview {
   /* System snapshot for the settings screen. perm[] is one flag per runtime
    * permission, in the order menu.c requests them and ui_perm_lbl names
    * them -- SIZED BY NPERMS, because menu.c fills and model.c copies NPERMS
    * of them and a literal here that disagreed would be written past. */
   int perm[NPERMS], batt_ok, bg_restricted, standby_bucket;
   /* EXPORT DATA menu state: range 0 = 30 D, 1 = 1 Y, 2 = ALL; the three
    * section checkboxes (1 = included) */
   int exp_range, exp_glu, exp_dev, exp_ins, exp_wt;
   /* The last EXPORT tap did not reach Java: the screen says so
    * rather than leaving the user tapping a button that appears to do
    * nothing. Cleared by an accepted attempt or by leaving the screen. */
   int exp_failed;
};

/* Everything a frame needs to draw itself. Built fresh by the shell; the UI
 * only reads it. Pointers are borrowed for the duration of the render call. */
struct screen {
   /* The four things that belong to the FRAME rather than to any one part of
    * it: which screen, when it is, the zone to render times in, and the one
    * line of status across the top. */
   enum ui_screen scr;
   /* WHICH BAR OR POINT THE FINGER IS ON in the log plot that is open, or -1.
    * ONE field for all of them: only one log screen is ever up, the index is
    * meaningless off the screen that drew it, and it is cleared the moment
    * the finger lifts. What it indexes is that screen's own plot -- a day for
    * the exercise and insulin logs, a sample for the weight trend. */
   int log_scrub;
   /* What else on the phone silences the alarm: enum alarm_block bits
    * (bletrans.h), from the once-a-second poll. */
   int alarm_block;
   long now;    /* realtime_s() at frame time */
   long tz_off; /* local timezone offset (seconds) */
   /* The offset in force at instant `t`, which fmt_date, fmt_date_md, the
    * scrub readout and the exercise log's TODAY line and day tabs read in; 0
    * when the frame has none, and then tz_off. */
   long (*tz_at)(long t);
   /* THE STATUS TEXT, COPIED INTO THE FRAME rather than pointed at.
    *
    * As a `const char *` it aims straight at the shared g_status buffer that
    * set_status rewrites -- from a BLE binder thread, while the main looper
    * is walking the same bytes to draw them. A renderer reading a
    * string mid-rewrite can walk past a terminator that has moved, and there
    * is no lock in the world that helps when what is shared is a pointer the
    * frame keeps.
    *
    * Everything else in this struct is already a snapshot for exactly this
    * reason (see the device list, the log tails, the model view). The status
    * was the last live pointer left. 40 characters, which is more than the
    * widest thing set_status is given and more than any screen shows. */
   char status[40];
   /* THE LAST REFUSAL, if one is still worth showing. Drawn as a banner over
    * the bottom line of whatever screen is up, because `status` above is
    * rendered on ONE screen -- the pre-reading main screen -- which a user
    * stops seeing as soon as they own a device. Empty most of the time. */
   char refused[34];

   struct ui_reading reading;
   struct ui_plotview plot;
   struct ui_gluhist gh;
   struct ui_prefs prefs;
   struct ui_entry entry;
   struct ui_devview dev;
   struct ui_calview cal;
   struct ui_insview ins;
   struct ui_wtview wt;
   struct ui_foodview food;
   struct ui_syncview sync;
   struct ui_sysview sys;
};

/* ---- THE PLOT'S GEOMETRY, which is the model's, not the reader's -------
 *
 * WHY THEY ARE HERE and not in plotdata.h, which is the module that READS
 * the log and fills points in: what they size is the frame's array, and what
 * they count is this file's struct ui_point. Declared there, plotdata.h has
 * to forward-declare `struct ui_point;` and refuse to include this header to
 * avoid a cycle. The vocabulary belongs with the type it describes;
 * plotdata.h includes this one, one way. */

/* Spans up to this are drawn from the live RAM window instead. */
#define PLONG_MIN (24L * 3600)

/* The MOST points a long span can return. Every consumer must size its
 * arrays for this: copying the result into an NHIST-sized buffer truncates
 * it, and because the log is in arrival order the survivors are all recent,
 * so the older half of a 30-day plot vanishes -- the same truncation one
 * level up from the array it is being copied into. */
#define PLOT_COLS 768 /* x columns we ever draw into */
/* 64: a 56-minute column holds roughly two dozen readings with two CGMs and
 * a meter, so this is headroom rather than a guess. Too small and
 * distinguishable readings are dropped wherever two sensors overlap -- two
 * dozen is already past 24. */
#define PLOT_PERCOL   64 /* distinct values kept per column */
#define PLOT_LONG_MAX (PLOT_COLS * PLOT_PERCOL)

/* The most entries of ONE log -- doses, weights, food, exercise -- the main
 * plot carries: the newest in the span (model_plot_logs). 2048 is a month
 * of seventy entries a day. */
#define PLOT_LOG_MAX 2048

/* Points one frame can carry: the long-span glucose ceiling plus the four
 * logs' entries, because all of them ride in ONE array -- plot_render and
 * plot_hit take points in any order, and the scrub index the UI hands back
 * has to index a single list. */
#define UI_PTS_MAX (PLOT_LONG_MAX + (4 * PLOT_LOG_MAX))

/* Changes one frame can carry. A long span keeps one per sensor per column,
 * PCHG_PERCOL sensors deep; a live span one per reading, and the live
 * history is shorter than that (model.c holds the two together). */
#define PCHG_PERCOL 8
#define UI_CHG_MAX  (PLOT_COLS * PCHG_PERCOL)

#endif
