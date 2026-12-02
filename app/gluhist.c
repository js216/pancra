// SPDX-License-Identifier: GPL-3.0
// gluhist.c --- GLUCOSE HISTORY: which month or year is shown
// Copyright 2026 Jakob Kastelic
#include "gluhist.h"
#include "blejni.h" /* dexble_env: the zone is asked of Android */
#include "civil.h"
#include "clock.h" /* realtime_s: the day the screen opens on */
#include "nav.h"
#include "plotdata.h" /* plot_window_forget: opening reads the log afresh */
#include "tzoff.h"
#include "uiact.h"
#include "uidraw.h" /* span_nav_of, span_nav_days, ui_month_of_day */
#include <jni.h>    /* JNIEnv: the zone is asked on the drawing thread */

#define DAY_S 86400L

/* The month shown (year * 12 + month - 1, local; -1 = the current one),
 * and the enum span_kind around it, kept for the life of the process. */
static int g_mon  = -1;
static int g_span = SPAN_MONTH;

/* civil.h asks the zone through a context pointer; this carries the plain
 * "offset at instant" function through it. */
struct tz_ctx {
   long (*fn)(long);
};

static long tz_tramp(void *ctx, long t)
{
   const struct tz_ctx *c = ctx;
   return c->fn(t);
}

/* The phone's zone, cached per day by tzoff.c, as every drawn date reads it. */
static long gh_tz(long t)
{
   JNIEnv *env = dexble_env();
   return env ? tz_shown_at(env, t) : tz_off_now();
}

/* The instant of local midnight starting `day`. */
static long midnight(long day)
{
   struct tz_ctx c = {gh_tz};
   return civil_resolve(day * DAY_S, tz_tramp, &c).t;
}

/* The local day holding the instant `t`. */
static long local_day(long t)
{
   const long local = t + gh_tz(t);
   long day         = local / DAY_S;
   if (local % DAY_S < 0)
      day--;
   return day;
}

void gluhist_window(long *start, long *end, struct ui_gluhist *out)
{
   /* THE ENDS OF THE DATA: the first reading's month back, the current
    * month forward, and >| to the current month -- the log is written up to
    * now. */
   const long first = plot_first_reading();
   const int cur    = ui_month_of_day(local_day((long)realtime_s()));
   span_nav_of(&out->nav, g_mon, g_span, cur,
               first > 0 ? ui_month_of_day(local_day(first)) : -1, -1);
   long day0      = 0;
   const long len = span_nav_days(&out->nav, &day0);
   *start         = midnight(day0);
   *end           = midnight(day0 + len);
}

int gluhist_action(int action, int ix)
{
   if (action == MA_GLUHIST_OPEN) {
      g_mon = -1;
      plot_window_forget();
      nav_go(SCR_GLUHIST);
   } else if (action == MA_GLUHIST_BACK) {
      nav_back();
   } else if (action == MA_GLUHIST_MON) {
      /* THE DESTINATION IS IN THE HIT (span_nav_row). */
      if (ix >= 0)
         g_mon = ix;
   } else if (action == MA_GLUHIST_SPAN) {
      if (ix == SPAN_MONTH || ix == SPAN_YEAR || ix == SPAN_3M)
         g_span = ix;
   } else {
      return 0;
   }
   return 1;
}
