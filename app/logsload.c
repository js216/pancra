// SPDX-License-Identifier: GPL-3.0
// logsload.c --- re-read every log from disk (see logsload.h)
// Copyright 2026 Jakob Kastelic

#include "logsload.h"
#include "clock.h"    /* clock_epoch: the clock the logs were read against */
#include "exercise.h" /* exercise_load: a restore rewrote it too */
#include "food.h"     /* food_load: the entries AND their vocabulary */
#include "insulin.h"
#include "log.h"
#include "sensors.h"
#include "shell.h"
#include "stats.h" /* stat_reload_prepare: a restore rewrote the readings log */
#include "status.h" /* set_status: a short load on the restore path */
#include "steps.h"  /* steps_load: steps.csv is restored like the rest */
#include "store.h"
#include "syncjni.h" /* syncjni_reload_request: the reload's worker */
#include "weight.h"
#include <stdatomic.h>
#include <stdint.h>

/* Re-read every log from disk.
 *
 * sync_restore APPENDS rows to the log files behind the app's back, and
 * nothing in memory knows. Without a reload the rows are on disk and the plot,
 * the statistics and the history still show what they showed before -- which
 * looks exactly like a restore that did nothing. A clock jump leaves the same
 * gap from the other side: the files are right and the "now" they were read
 * against was not.
 *
 * Same lock discipline as startup: sensors first (readings resolve their
 * source through the registry), then the history under hist_lock, because
 * store_load rewrites g_hist wholesale and a main-thread draw must not see it
 * half-shifted.
 *
 * THE STATISTICS ARE PART OF "EVERY LOG", which is easy to leave out because
 * stat_load also runs at startup. Reload the history without them and a
 * restore fills the history list and redraws the plot while the TIR and
 * AVERAGE printed against that same plot stay at whatever the fresh install
 * computed for itself -- two figures on one screen describing the same
 * readings and disagreeing, with no way for the user to tell which pair to
 * believe, until they restart the app.
 *
 * ...AND THE HISTORY THEY DESCRIBE HAS TO BE RIGHT FIRST. A store_load that
 * INSERTED into the live table rather than replacing it would leave the
 * history a union of what was there before and what came back: a reading the
 * user had deleted still on the plot, and the superseded value kept by the
 * dedup where the restored file corrects one. Statistics rebuilt from that
 * table match neither the file nor the plot -- a second wrong number, computed
 * carefully. store_load stages a whole table and swaps it (see store.c), and
 * the rebuild below is published AFTER that swap, from the same file, under
 * the same lock. */
void pancra_logs_reload(void)
{
   /* Taken FIRST: a clock that moves while the files are read leaves them
    * stale again, and the next heartbeat reads them once more. */
   const int64_t epoch = clock_epoch();
   /* THE ANSWER IS NOT DISCARDED. This is the one path a MERGED slots.csv and
    * a rewritten sensors.csv arrive on, so it is the likeliest place for
    * either to come back short -- and a short load here silently turns the
    * registry read-only, or blocks every new pairing, for the rest of the
    * process. Startup says "HISTORY INCOMPLETE" for the same condition; a
    * restore must not be quieter than a launch. */
   if (sensors_load() < 0)
      set_status_refused("REGISTRY INCOMPLETE");
   /* The primary BEFORE the history lock: registry -> history is the order,
    * and store_load needs the id to re-bind the big number. */
   int prime = sensor_primary_id();
   /* THE STATISTICS ARE PARSED HERE, BEFORE THE HISTORY LOCK, AND PUBLISHED
    * INSIDE IT. Both halves of that are lock order, not taste.
    *
    * The parse resolves every row's sensor through the REGISTRY (the warm-up
    * hour is per-sensor, anchored on its activation), and the order is
    * driver -> registry -> history. Parsing under the history lock would take
    * the registry inside it -- the inversion behind two phone freezes in one
    * day. Publishing is a copy and
    * two stores, no I/O and no other lock, so it belongs inside the very hold
    * store_load already takes: the restored history and the restored
    * statistics then become visible in the same instant, and no frame can
    * ever draw the new plot beside the previous average.
    *
    * AFTER sensors_load(), which is not optional: the replay excludes a
    * sensor's warm-up hour, and the activation it measures that against comes
    * out of the registry this call has just re-read. Preparing first would
    * count uncalibrated readings the live path never counted, so the restored
    * numbers would differ from the ones the phone had produced from the very
    * same rows. */
   int prepared = stat_reload_prepare(store_path());
   /* The session starts too, for the streak, and for the same reason. */
   static struct sensor_start starts[MAX_SENSOR_RECS];
   const int nstarts = sensors_starts(starts, MAX_SENSOR_RECS);
   store_lock();
   int rc = store_load(prime, starts, nstarts);
   stat_reload_publish();
   store_unlock();
   if (!prepared)
      LOGW("restore: the statistics could not be rebuilt; TIR and the "
           "average still describe the record from before the restore");
   if (rc < 0)
      LOGW("restore: the readings log could not be re-read whole");
   /* EVERY LOG THE RESTORE REWROTE, NOT TWO OF THEM.
    *
    * insulin and weight were reloaded here; food, its vocabulary and
    * exercise were not, so a restore rewrote those files and the screen went
    * on showing the pre-restore contents until the app was next started --
    * with no indication that what was displayed and what was on disk had
    * stopped being the same thing. The food TYPES matter most of that set:
    * an entry names its type by id, so a restored food.csv beside a stale
    * foodtypes.csv draws rows the app cannot name.
    *
    * ONE LOG AT A TIME, EACH COHERENT; THE SET IS NOT ATOMIC. Every loader
    * below builds its state separately and publishes it under its own leaf
    * lock, so no reader ever sees half a log. A frame drawn between two of
    * them shows the new insulin beside food that has not reloaded yet, and
    * that is the
    * deliberate trade: making the SET atomic means holding four leaf locks
    * across four file reads on this thread, and the frame builder takes
    * every one of them -- a repaint waiting on flash is the ANR this app has
    * been killed for twice (app/thread.h). The window is milliseconds and
    * every log in it is internally consistent.
    *
    * FOOD BEFORE ITS ENTRIES is food_load's own business: it reads the
    * vocabulary first, for the reason stated there. */
   if (insulin_load() < 0)
      LOGW("restore: the insulin log could not be re-read whole");
   if (weight_load() < 0)
      LOGW("restore: the weight log could not be re-read whole");
   if (food_load() < 0)
      LOGW("restore: the food log could not be re-read whole");
   if (exercise_load() < 0)
      LOGW("restore: the exercise log could not be re-read whole");
   /* STEPS IS A RESTORED LOG TOO, and re-reading it is not optional for the
    * same reason as the other four: syncjni_register_logs restores steps.csv,
    * and without this the tail in memory is still the one read at launch. The
    * EXERCISE LOG's step plot and the day's total then understate the record
    * until the next relaunch, with nothing on screen to say so. */
   if (steps_load() < 0)
      LOGW("restore: the step log could not be re-read whole");
   logs_mark_loaded(epoch);
   shell_ui_dirty();
}

/* Written by startup and the sync worker, read by the BLE binder threads and
 * both heartbeats: numbers on their own, relaxed. */
static _Atomic int64_t g_logs_epoch;
static _Atomic int64_t g_stale_since; /* mono_s() first seen stale; 0 = not */

/* HOW LONG READINGS MAY WAIT FOR A RELOAD. It takes seconds; a worker that
 * has not run it in ten minutes is stuck behind something, and a monitor that
 * refuses every reading until it comes free is worse than a history read
 * against the old clock. */
#define LOGS_STALE_MAX_S 600

void logs_mark_loaded(int64_t epoch)
{
   atomic_store_explicit(&g_logs_epoch, epoch, memory_order_relaxed);
   atomic_store_explicit(&g_stale_since, 0, memory_order_relaxed);
}

int logs_stale(void)
{
   const int64_t d = clock_epoch() -
                     atomic_load_explicit(&g_logs_epoch, memory_order_relaxed);
   if (d > -120 && d < 120)
      return 0;
   const int64_t now = mono_s();
   int64_t since     = 0;
   if (atomic_compare_exchange_strong_explicit(&g_stale_since, &since, now,
                                               memory_order_relaxed,
                                               memory_order_relaxed))
      return 1;
   if (now - since <= LOGS_STALE_MAX_S)
      return 1;
   LOGW("clock moved %lld s ago and the logs were never re-read; recording "
        "against the history as it is",
        (long long)(now - since));
   logs_mark_loaded(clock_epoch());
   return 0;
}

void pancra_clock_watch(void)
{
   if (!logs_stale())
      return;
   const int asked = syncjni_reload_request();
   if (asked > 0) {
      LOGI("clock moved (%s): re-reading every log",
           clock_trust() == CLOCK_MENDED  ? "mended from a sensor"
           : clock_trust() == CLOCK_WRONG ? "still wrong"
                                          : "set");
   } else if (asked < 0) {
      /* NO WORKER TO RUN IT ON: waiting would refuse readings for good. */
      LOGW("clock moved and no worker can re-read the logs; recording "
           "against the history as it is");
      logs_mark_loaded(clock_epoch());
   }
}
