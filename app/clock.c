// SPDX-License-Identifier: GPL-3.0
// clock.c --- the two clocks (see clock.h)
// Copyright 2026 Jakob Kastelic
#include "clock.h"
#include "sysabi.h" /* the clock ids, declared once for the whole app */
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

/* ts is ZERO-INITIALISED and the return is checked, in both of these.
 *
 * clock_gettime on a valid clock id is a vDSO call that essentially cannot
 * fail, but "essentially cannot" was left resting on an UNINITIALISED struct:
 * on failure these returned whatever the stack held. realtime_s() stamps every
 * row of the append-only reading log and drives every staleness and alarm
 * comparison, so a garbage value there is not a wrong pixel, it is a fabricated
 * timestamp written permanently. Returning 0 instead is a failure the rest of
 * the code already rejects -- store_load drops rows with t <= 0. */
long long now_ms(void)
{
   struct timespec ts = {0, 0};
   if (clock_gettime(SYS_CLOCK_MONOTONIC, &ts) != 0)
      return 0;
   return (ts.tv_sec * 1000LL) + (ts.tv_nsec / 1000000);
}

/* MONOTONIC SECONDS, for every deadline that lives inside this process.
 *
 * The invariant this exists to make sayable: realtime_s() identifies an
 * INSTANT -- a reading's timestamp, a dose's, anything written to a file or
 * shown to a person -- and mono_s() measures an INTERVAL: watchdogs, retry
 * backoffs, cooldowns, the radio-quiet hold around a pairing.
 *
 * They were the same call, which means a wall-clock correction moved every
 * deadline in the app. A phone that syncs its clock forward an hour fires the
 * meter's 90-second sync watchdog instantly, tearing down an exchange that
 * was working; a correction backwards postpones it by an hour, so a genuinely
 * wedged link is never recovered. Neither is rare -- a phone that has been
 * off, or has just found a network, does exactly this. */
int64_t mono_s(void)
{
   int64_t t = 0;
   /* The lossy form, kept for the callers that only want a number: a failed
    * read reads as second zero. Every DEADLINE goes through mono_try()
    * instead, because for a deadline that conflation is the whole bug --
    * see clock.h. */
   if (mono_try(&t) != MONO_GET_OK)
      return 0;
   return t;
}

/* THE SAME READ, WITH THE FAILURE KEPT. See clock.h for why the outcome has
 * to travel separately from the value, and scanlogic.h for what the four BLE
 * deadlines do with MONO_GET_FAIL.
 *
 * *out is LEFT ALONE on failure rather than zeroed: a caller that ignores the
 * outcome despite warn_unused_result then keeps whatever it had, which for a
 * re-read of an already-stamped deadline is the previous instant -- stale,
 * but not a fabricated "second zero" that makes every age look enormous. */
enum mono_get mono_try(int64_t *out)
{
   struct timespec ts = {0, 0};
   if (clock_gettime(SYS_CLOCK_MONOTONIC, &ts) != 0)
      return MONO_GET_FAIL;
   *out = ts.tv_sec;
   return MONO_GET_OK;
}

static int64_t wall_s(void)
{
   struct timespec ts = {0, 0};
   if (clock_gettime(SYS_CLOCK_REALTIME, &ts) != 0)
      return 0;
   return ts.tv_sec;
}

static int64_t boot_s(void)
{
   struct timespec ts = {0, 0};
   if (clock_gettime(SYS_CLOCK_BOOTTIME, &ts) != 0)
      return 0;
   return ts.tv_sec;
}

/* Written by the BLE binder threads (the anchor, a stored reading) and the
 * loader, read by every thread that asks the time: atomics, relaxed, because
 * each is a number on its own and nothing is ordered against it. g_fix is
 * meaningful only while g_fixed is set. */
static _Atomic int64_t g_floor;
static _Atomic int64_t g_fix;
static _Atomic int g_fixed;

static int below_floor(int64_t w)
{
   int64_t f = atomic_load_explicit(&g_floor, memory_order_relaxed);
   return w > 0 && f > 0 && w < f - CLOCK_SLACK_S;
}

void clock_floor_note(int64_t t)
{
   int64_t f = atomic_load_explicit(&g_floor, memory_order_relaxed);
   while (t > f &&
          !atomic_compare_exchange_weak_explicit(
              &g_floor, &f, t, memory_order_relaxed, memory_order_relaxed)) {
   }
}

void clock_anchor(int64_t real_now)
{
   int64_t w = wall_s();
   if (real_now <= 0 || !below_floor(w))
      return;
   int64_t d = real_now - w;
   if (d > -CLOCK_SLACK_S && d < CLOCK_SLACK_S) {
      /* The anchor agrees with the wall clock: the floor is what is wrong. */
      atomic_store_explicit(&g_floor, w, memory_order_relaxed);
      atomic_store_explicit(&g_fixed, 0, memory_order_relaxed);
      return;
   }
   /* An anchor below the floor as well is no more right than the wall clock:
    * an activation left over from an earlier session of a reused device. */
   if (below_floor(real_now))
      return;
   atomic_store_explicit(&g_fix, d, memory_order_relaxed);
   atomic_store_explicit(&g_fixed, 1, memory_order_relaxed);
}

enum clock_trust clock_trust(void)
{
   if (!below_floor(wall_s()))
      return CLOCK_TRUE;
   return atomic_load_explicit(&g_fixed, memory_order_relaxed) ? CLOCK_MENDED
                                                               : CLOCK_WRONG;
}

int64_t realtime_s(void)
{
   int64_t w = wall_s();
   if (!below_floor(w)) {
      /* The wall clock has been set: the correction has done its job. */
      if (atomic_load_explicit(&g_fixed, memory_order_relaxed))
         atomic_store_explicit(&g_fixed, 0, memory_order_relaxed);
      return w;
   }
   if (atomic_load_explicit(&g_fixed, memory_order_relaxed))
      return w + atomic_load_explicit(&g_fix, memory_order_relaxed);
   return w;
}

/* The same instant as realtime_s(), to the millisecond: one reading of the
 * wall clock, and the same correction applied to its whole seconds. */
int64_t realtime_ms(void)
{
   struct timespec ts = {0, 0};
   if (clock_gettime(SYS_CLOCK_REALTIME, &ts) != 0)
      return 0;
   int64_t w = ts.tv_sec;
   if (below_floor(w) && atomic_load_explicit(&g_fixed, memory_order_relaxed))
      w += atomic_load_explicit(&g_fix, memory_order_relaxed);
   return (w * 1000) + (ts.tv_nsec / 1000000);
}

int64_t clock_epoch(void)
{
   return realtime_s() - boot_s();
}
