// SPDX-License-Identifier: GPL-3.0
// store.c --- Reading history + append-only persistent log (data model)
// Copyright 2026 Jakob Kastelic

/* The reading data model: an in-memory newest-first history (deduped, out-of-
 * order safe for backfill) plus an append-only CSV log. The UI reads this via
 * store.h; only store_append / hist_insert mutate g_hist, always under the
 * history lock -- which lives HERE now, with the data it protects, rather
 * than as a flag in the shell taken by name from another translation unit.
 *
 * store_record is the whole of recording a reading: history, statistics,
 * current value and disk, in the one order those are allowed to happen in.
 * See store.h for what each of those orderings costs when a caller gets it
 * wrong, which three of them independently did.
 */
#include "store.h"
#include "alarmlogic.h" /* AL_FRESH_S: one definition of "stale" */
#include "clock.h"
#include "dexlibc.h"
#include "ingest.h"     /* STORE_GLU_MIN/MAX: what a stored reading may be */
#include "log.h"        /* LOGI/LOGW: the ONE declaration */
#include "readingrec.h" /* STORE_SRC_MAX / STORE_TREND_*: the field widths */
#include "sensors.h"    /* KIND_CGM / KIND_BGM */
#include "stats.h"      /* stat_add: recording a reading feeds the statistics */
#include "streak.h"     /* struct streak_pt, struct src_span */
#include "thread.h"     /* the history lock lives with the history */
#include "util.h"
#include <stdatomic.h> /* the crash mirrors below: see store.h */
#if __STDC_HOSTED__
#include <errno.h> /* store_load tells a missing log from an unreadable one */
#endif
#include <limits.h> /* LONG_MAX: saturate over-long numeric fields */
#include <stdio.h>  /* snprintf, SEEK_SET / SEEK_END */
#include <stdlib.h> /* calloc/free: a reload stages a whole new history */
#include <string.h> /* memcpy: the chunked replay carries partial lines */

/* Read one comma-separated integer field and step past its separator. Sets
 * *present (when given) to whether the field held any digits at all, which is
 * how an empty rssi column and an absent v1 column are told apart. */
static long rdfield(char **p, const char *e, int *present)
{
   char *q = *p;
   long v  = 0;
   int neg = 0;
   int got = 0;
   if (q < e && *q == '-') {
      neg = 1;
      q++;
   }
   /* CAP THE DIGITS. Signed overflow is undefined behaviour, and it happens
    * here -- during parsing -- before any downstream range check can reject
    * the value, so the guards in store_load and stat_add cannot save us. This
    * file is ours, but a corrupted or hand-edited row is exactly what a parser
    * has to survive. 18 digits cannot overflow a 64-bit long; anything longer
    * is not a field this schema ever writes, so saturate and let the callers'
    * range checks discard the row. */
   int nd = 0;
   while (q < e && *q >= '0' && *q <= '9') {
      if (nd < 18) {
         v = (v * 10) + (*q - '0');
         nd++;
      } else {
         v = LONG_MAX / 2; /* unparseable: guaranteed to fail every bound */
      }
      q++;
      got = 1;
   }
   if (q < e && *q == ',')
      q++;
   *p = q;
   if (present)
      *present = got;
   return neg ? -v : v;
}

/* Step past one field, whatever it holds: a decimal like 0.875 stops rdfield
 * at the point, so a column after one is reached through this. */
static void skipfield(char **p, const char *e)
{
   char *q = *p;
   while (q < e && *q != ',')
      q++;
   if (q < e)
      q++;
   *p = q;
}

/* ---- WHAT THE CRASH HANDLER READS, PUBLISHED AS ATOMICS ---------------
 *
 * Two numbers, mirrored out of the live state at every mutation. They are
 * SEPARATE VARIABLES rather than atomic versions of g_cur_glu and g_nhist
 * because those two are read in tight loops under the history lock, and
 * because the mirrors' only reader is a signal handler: making the live
 * values atomic would put a synchronisation primitive in the middle of the
 * ingest path to serve a diagnostic.
 *
 * PUBLISHED AT EVERY WRITE, so a mirror cannot drift from what it mirrors --
 * the publication is one relaxed store beside the assignment it follows, and
 * `store_glu_ptr`/`hist_count_ptr` hand out only these. Relaxed because
 * nothing is ordered against them: the handler wants each number as a number.
 * See crashlog.h for why an ordinary int shared with a signal handler is not
 * good enough, however well it would work in practice. */
static _Atomic int g_crash_glu   = -1;
static _Atomic int g_crash_nhist = 0;

static void crash_publish_glu(int v)
{
   atomic_store_explicit(&g_crash_glu, v, memory_order_relaxed);
}

static void crash_publish_nhist(int n)
{
   atomic_store_explicit(&g_crash_nhist, n, memory_order_relaxed);
}

/* THE HISTORY TABLE AS A VALUE, so a reload can build one that is not the
 * live one.
 *
 * WHAT GOES WRONG WITHOUT THIS. store_load INSERTS; it does not replace. That
 * is right at startup, where it fills a table that is empty by construction,
 * and wrong for reloading a log that has been REWRITTEN underneath the app --
 * which is exactly what a cloud restore does. Without a staged table the
 * in-memory history becomes the UNION of what was there before and what came
 * back:
 *
 *   - a reading the user deleted before restoring is still on the plot
 *     and in the history list, because nothing removes rows from g_hist;
 *   - and where the restored file corrects a value, hist_insert's dedup sees
 *     a sample from the same source within 150 s, declines it as a
 *     restatement (which is the right rule for a live arrival) and KEEPS THE
 *     OLD ONE. The screen goes on showing a number the restored record does
 *     not contain, until the app is restarted.
 *
 * Both survive as long as the process does, and neither is visible as an
 * error: the restored rows really did appear, so the restore looks like it
 * worked. Rebuilding the rolling statistics from that table -- which the
 * restore does -- then produces TIR and average figures matching
 * neither the file nor anything else.
 *
 * So a reload STAGES a whole new table, and swaps it in only once the entire
 * source has been read. `v` points at NHIST entries; `n` is how many are
 * live. The live pair is still two file-statics: the crash handler must not
 * chase a pointer on a signal stack, and what it holds is the ATOMIC MIRROR
 * published beside every write to this count (see hist_count_ptr). */
struct hist_tab {
   struct reading *v;
   int n;
};

static struct reading g_hist[NHIST];
static int g_nhist;

/* The LIVE table, as a hist_tab. It POINTS at g_hist rather than copying it,
 * so a write through it is a write to the real thing; `n` is a copy and the
 * caller writes it back. */
static struct hist_tab live_hist(void)
{
   struct hist_tab h = {g_hist, g_nhist};
   return h;
}

int hist_count(void)
{
   return g_nhist;
}

int hist_in_memory(void)
{
   store_lock();
   int n = g_nhist;
   store_unlock();
   return n;
}

struct reading hist_at(int i)
{
   struct reading z = {0};
   if (i < 0 || i >= g_nhist)
      return z;
   return g_hist[i];
}

/* ---- THE THREE QUESTIONS ---------------------------------
 *
 * Each takes the lock and answers from one instant. The `kind != KIND_BGM`
 * rule lived in four callers; it lives here now, once, beside the table it is
 * about.
 *
 * The table is NEWEST FIRST, which is what makes each of these stop early:
 * the newest match is the first one found, and the oldest is the last. */
/* THE NEWEST INSTANT EACH SOURCE HAS EVER WRITTEN, taken from the WHOLE log.
 *
 * hist_newest_t answers the same question about the in-memory tail, which is
 * a display window a few thousand rows deep: a sensor last worn a month ago
 * has nothing in it, and the row that should read "LAST SEEN <date>" reads
 * "--" instead while the log on disk holds every one of its readings. The
 * load already walks the whole file to build that tail, so this costs one
 * compare per row and no extra read.
 *
 * DIRECT-INDEXED BY REGISTRY ID, which is dense: ids are handed out in order
 * and never reused. The bound is the DEVICE COUNT this app is built to carry,
 * not a screenful -- a sensor a fortnight is 26 ids a year, so 256 would run
 * out in a decade and every device after that would silently lose its
 * last-seen date. Sized from MAX_SLOTS, one longer because ids start at 1 --
 * though an id is not a slot index and can climb past the slots in use (see
 * the styling table's width in sensors.c). An id past the end degrades to a
 * dash rather than
 * to a wrong answer, which is what the bounds test below is for.
 *
 * CGM ROWS ONLY, like every other query beside it: a fingerstick is a
 * different measurement, and a meter's own last-sync time is what its row
 * shows (see meterstore.h). */
#define SRC_LAST_MAX (MAX_SLOTS + 1)
static long g_src_last[SRC_LAST_MAX];
static long g_src_first[SRC_LAST_MAX]; /* the oldest, for store_spans */

/* FORGOTTEN WHEN THE LOG IS RE-READ. These are maxima, so nothing lowers one:
 * after a restore replaces readings.csv the table would keep a last-seen date
 * from rows the file no longer holds, and the device screen would report it.
 * store_load calls this before it re-reads. */
void store_src_last_reset(void)
{
   for (int i = 0; i < SRC_LAST_MAX; i++) {
      g_src_last[i]  = 0;
      g_src_first[i] = 0;
   }
}

static void src_last_note(int src, long t, int kind)
{
   if (src < 0 || src >= SRC_LAST_MAX || kind == KIND_BGM)
      return;
   if (t > g_src_last[src])
      g_src_last[src] = t;
   if (t > 0 && (g_src_first[src] == 0 || t < g_src_first[src]))
      g_src_first[src] = t;
}

int store_spans_locked(struct src_span *out, int cap)
{
   int n = 0;
   for (int i = 1; i < SRC_LAST_MAX && n < cap; i++)
      if (g_src_first[i] > 0)
         out[n++] = (struct src_span){i, g_src_first[i], g_src_last[i]};
   return n;
}

int store_spans(struct src_span *out, int cap)
{
   store_lock();
   const int n = store_spans_locked(out, cap);
   store_unlock();
   return n;
}

long store_src_first_seen(int src)
{
   if (src < 0 || src >= SRC_LAST_MAX)
      return 0;
   store_lock();
   const long t = g_src_first[src];
   store_unlock();
   return t;
}

long store_src_last_seen(int src)
{
   if (src < 0 || src >= SRC_LAST_MAX)
      return 0;
   return g_src_last[src];
}

long hist_newest_t(int src)
{
   long t = 0;
   if (src < 0)
      return 0;
   store_lock();
   for (int i = 0; i < g_nhist; i++)
      if (g_hist[i].src == (unsigned short)src && g_hist[i].kind != KIND_BGM) {
         t = g_hist[i].t;
         break;
      }
   store_unlock();
   return t;
}

long hist_oldest_t(int src)
{
   long t = 0;
   if (src < 0)
      return 0;
   store_lock();
   for (int i = g_nhist - 1; i >= 0; i--)
      if (g_hist[i].src == (unsigned short)src && g_hist[i].kind != KIND_BGM) {
         t = g_hist[i].t;
         break;
      }
   store_unlock();
   return t;
}

int hist_copy_src(int src, struct reading *out, int cap)
{
   int n = 0;
   if (!out || cap <= 0 || src < 0)
      return 0;
   store_lock();
   for (int i = 0; i < g_nhist && n < cap; i++)
      if (g_hist[i].src == (unsigned short)src && g_hist[i].kind != KIND_BGM)
         out[n++] = g_hist[i];
   store_unlock();
   return n;
}

int hist_copy(struct reading *out, int cap)
{
   int n = 0;
   if (!out || cap <= 0)
      return 0;
   store_lock();
   for (; n < cap && n < g_nhist; n++)
      out[n] = g_hist[n];
   store_unlock();
   return n;
}

/* ---- THE STREAK ----------------------------------------------
 *
 * EVERY CGM ROW OF THE LOG, newest first, 16 bytes each, and the streak's
 * running state over them (streak.h). A reading newer than every other is
 * applied in a few comparisons; one that lands further back -- a backfill, a
 * catch-up after a dropout -- is put in its place and the state is rebuilt
 * from the rows in memory, which is one pass and no file read. All of it under
 * the history lock, like the history. */
static struct streak_pt *g_spts;
static int g_nspts, g_cspts;
static struct streak_acc g_sacc;
static struct sensor_start g_sst[MAX_SENSOR_RECS];
static int g_nsst;

static void streak_rebuild_locked(void)
{
   static struct src_span sp[STREAK_SPANS];
   const int nsp = store_spans_locked(sp, STREAK_SPANS);
   streak_acc_build(&g_sacc, g_spts, g_nspts, sp, nsp, g_sst, g_nsst);
}

/* Remember sensor `src`'s start, so a rebuild skips its first readings too. */
static void streak_note_start(int src, long start)
{
   if (start <= 0)
      return;
   for (int i = 0; i < g_nsst; i++)
      if (g_sst[i].id == src) {
         g_sst[i].start = start;
         return;
      }
   if (g_nsst < MAX_SENSOR_RECS)
      g_sst[g_nsst++] = (struct sensor_start){src, start};
}

static long streak_start_of(int src)
{
   for (int i = 0; i < g_nsst; i++)
      if (g_sst[i].id == src)
         return g_sst[i].start;
   return 0;
}

/* One reading that reached the log. */
static void streak_record_locked(const struct streak_pt *x, long start)
{
   streak_note_start(x->src, start);
   if (g_nspts == g_cspts) {
      const int ncap      = g_cspts ? g_cspts * 2 : 4096;
      struct streak_pt *q = realloc(g_spts, (size_t)ncap * sizeof *q);
      if (!q)
         return; /* the streak goes on without it until the next load */
      g_spts  = q;
      g_cspts = ncap;
   }
   int k = 0;
   while (k < g_nspts && streak_cmp(&g_spts[k], x) < 0)
      k++;
   if (k < g_nspts && streak_cmp(&g_spts[k], x) == 0)
      return; /* already held */
   memmove(&g_spts[k + 1], &g_spts[k], (size_t)(g_nspts - k) * sizeof *x);
   g_spts[k] = *x;
   g_nspts++;
   if (k != 0 || !streak_acc_add(&g_sacc, x, streak_start_of(x->src), NULL, 0))
      streak_rebuild_locked();
}

void store_streak_locked(long *cur, long *best)
{
   *cur  = g_sacc.cur;
   *best = g_sacc.best > g_sacc.cur ? g_sacc.best : g_sacc.cur;
}

long store_streak_mean_locked(long from, long end)
{
   int hi = 0; /* the newest row inside the window */
   while (hi < g_nspts && g_spts[hi].t > end)
      hi++;
   int lo = hi; /* one past the oldest */
   while (lo < g_nspts && g_spts[lo].t > from)
      lo++;
   static struct src_span sp[STREAK_SPANS];
   const int nsp = store_spans_locked(sp, STREAK_SPANS);
   struct streak_acc a;
   streak_acc_build(&a, g_spts + hi, lo - hi, sp, nsp, g_sst, g_nsst);
   return streak_acc_mean(&a);
}

void store_streak(long *cur, long *best)
{
   store_lock();
   store_streak_locked(cur, best);
   store_unlock();
}

static int g_cur_glu = -1, g_cur_trend;
static long g_cur_time;
static int g_cur_rssi, g_cur_rssi_ok;

struct reading_rssi store_rssi_locked(void)
{
   struct reading_rssi r;
   r.dbm = g_cur_rssi;
   r.ok  = g_cur_rssi_ok;
   return r;
}

void store_note_rssi(int dbm)
{
   store_lock();
   g_cur_rssi    = dbm;
   g_cur_rssi_ok = 1;
   store_unlock();
}

static int g_stored;

int store_appended(void)
{
   return g_stored;
}

/* POINTERS, for the crash handler ONLY.
 *
 * It runs on a signal stack after the process has already gone wrong: it may
 * not lock, may not allocate, and may not call back into a module whose state
 * it is trying to describe. So it is given the addresses once, at startup,
 * and reads them directly -- a torn read there is acceptable, because the
 * alternative is no context at all in the report. Nothing else may use
 * these. */
const _Atomic int *store_glu_ptr(void)
{
   return &g_crash_glu;
}

const _Atomic int *hist_count_ptr(void)
{
   return &g_crash_nhist;
}

static char g_store_path[256];

/* Column header for readings.csv, so an exported log is self-describing. The
 * `rescale` column is the multiplicative factor applied to this row's
 * glucose (e.g. 1.040 = +4%); empty means 1.000 (not rescaled). The stored
 * glucose is ALREADY rescaled, so the factor is what makes the raw recoverable
 * (raw = glucose / rescale) -- no data is lost. */
static const char g_store_hdr[] =
    "# unix_time,glucose_mgdl,trend,rssi,recv_lag_s,sensor_id,"
    "device_time,tz_offset_s,kind,rescale,warm,screen,shown,lead,"
    "recv_ms,sensor_clock,phone_temp_c\n";

/* THE SCREEN AS THE LAST CHANGE LEFT IT: 0 off, 1 on and locked, 2 unlocked,
 * -1 not known yet. Written by Java's receiver, read by whichever thread
 * appends a reading. */
static _Atomic int g_screen = -1;

void store_note_screen(int state)
{
   if (state >= 0 && state <= 2)
      atomic_store_explicit(&g_screen, state, memory_order_relaxed);
}

/* WHETHER PANCRA IS IN FRONT: 1 resumed, 0 not. A process started by the
 * service alone has no activity to show, so 0 is true from the start. Written
 * by the main looper, read by whichever thread appends a reading. */
static _Atomic int g_shown = 0;

void store_note_shown(int shown)
{
   atomic_store_explicit(&g_shown, shown ? 1 : 0, memory_order_relaxed);
}

/* ONE DEFINITION OF "THE CURRENT READING IS STALE", used by both forms below.
 *
 * data_fresh, not `now - r.t > AL_FRESH_S`. Both are realtime -- g_cur_time is
 * the reading's own timestamp, which is its identity in the log and the time
 * shown next to it on screen, so it stays realtime and must not become
 * monotonic. A NEGATIVE age does not count as fresh, and that is the whole
 * of what data_fresh adds.
 *
 * A clock rollback (a timezone fix, an NTP step, a date set by hand) leaves
 * every stored reading dated in the future. A bare age test then reports the
 * last known value as current indefinitely: the big number stops ageing and
 * kept asserting, say, 58 mg/dL from three hours ago as the reading right
 * now. That is worse than blanking, because the person deciding whether to
 * treat a low has no way to tell a live number from a frozen one -- the
 * screen looks exactly the same.
 *
 * It also has to agree with alarm_zone, which now refuses the same stamps: a
 * screen showing a live value beside an alarm that has decided there is no
 * current reading is two answers to one question. */
static int cur_stale(int glu, long t, long now)
{
   return (glu < 0) || !data_fresh(now, t, AL_FRESH_S);
}

struct reading_now store_now_locked(long now)
{
   struct reading_now r;
   r.glu   = g_cur_glu;
   r.trend = g_cur_trend;
   r.t     = g_cur_time;
   r.stale = cur_stale(r.glu, r.t, now);
   return r;
}

struct reading_now store_now(long now)
{
   struct reading_now r;
   store_lock();
   r.glu   = g_cur_glu;
   r.trend = g_cur_trend;
   r.t     = g_cur_time;
   store_unlock();
   r.stale = cur_stale(r.glu, r.t, now);
   return r;
}

void hist_refresh_current(int prime)
{
   /* Only a CGM sample may become the current reading. g_hist[0] is the newest
    * across ALL sources, so taking it blindly would let a meter fingerstick
    * become the big number -- with a trend arrow, and feeding the alarm --
    * whenever the meter synced more recently than the sensor. See the
    * invariant in store.h and sensor_set_primary(). */
   /* `prime` is resolved by the caller under the registry lock, BEFORE it takes
    * hist_lock -- reading g_slot here would be both unsynchronized and a lock
    * order inversion. -1 means "no primary", which skips pass 0. */
   /* With a primary configured, ONLY its samples qualify -- that is the
    * contract of the setting. Falling back to whichever other CGM reported
    * last when the primary has no data yet leaves a freshly paired sensor
    * promoted to primary showing another sensor's value as the big number --
    * data the user explicitly asked to stop headlining. No data is shown as
    * no data.
    * Only with no primary at all (no CGM registered: a pre-registry install)
    * does the newest sample of any CGM source fill in. */
   for (int i = 0; i < g_nhist; i++) {
      if (g_hist[i].kind == KIND_BGM)
         continue;
      if (prime >= 0 && g_hist[i].src != (unsigned short)prime)
         continue;
      g_cur_glu   = g_hist[i].glu;
      g_cur_trend = g_hist[i].trend;
      g_cur_time  = g_hist[i].t;
      crash_publish_glu(g_cur_glu);
      return;
   }
   /* Nothing qualified: CLEAR the current reading rather than leaving a stale
    * value latched. Without this, switching primary to a sensor with no data
    * left the previous sensor's number (and timestamp) on screen and feeding
    * the alarm indefinitely. */
   g_cur_glu   = -1;
   g_cur_trend = 0;
   g_cur_time  = 0;
   crash_publish_glu(g_cur_glu);
}

static int tab_insert(struct hist_tab *h, long t, int glu, int trend, int src,
                      int kind, int lead)
{
   /* NORMALISE THE KIND FIRST. Two callers pass a value PARSED FROM A FILE
    * -- the readings.csv loader and the import path -- and neither bounds
    * it, though both bound the timestamp and the glucose beside it with
    * comments explaining why. The kind was simply cast through.
    *
    * A row carrying anything but 0 or 1 (the log is append-only and never
    * rewritten, and the loader's own comments cite "a spliced row from a
    * pre-rollback partial write" twice as a real occurrence) then breaks
    * four things at once, permanently, on every launch:
    *   - build_model copies this byte straight into the plot model, and
    *     the renderer draws kind == KIND_INS along the bottom edge -- so a 2
    * renders as a phantom INSULIN DOSE on the glucose plot;
    *   - it is not KIND_BGM, so stats count it toward TIR, AVG and A1C;
    *   - the watchdogs read it as a live CGM sample and hold off a
    *     reconnect;
    *   - and the dedup below compares kind for equality, so it will not
    *     dedup against the real row it duplicates.
    * KIND_BGM or KIND_CGM, nothing else, which is exactly what store.h
    * declares this field to be. One place, so both parsing callers are
    * covered. */
   /* AND THE PARSERS REFUSE THE ROW BEFORE IT GETS HERE: a
    * `kind` column that is present and is neither value is a damaged row, not
    * a CGM one, and store_load_chunk drops it. What is left for this line to
    * do is the callers that pass a kind from CODE -- where anything but these
    * two is a programming error, and clamping is the safe answer to one. */
   kind = (kind == KIND_BGM) ? KIND_BGM : KIND_CGM;
   /* CGM samples land on a ~5-min grid, so a nearby sample from the SAME
    * source is a restatement of one fact; a fingerstick is always its own
    * event and is only ever deduped on an exact timestamp match. */
   long window = (kind == KIND_BGM) ? 0 : 150;
   for (int i = 0; i < h->n; i++) {
      if (h->v[i].src != (unsigned short)src)
         continue;
      /* Compare KIND too, or the invariant this header states -- that a BGM
       * fingerstick never dedups against a CGM sample -- is enforced only by
       * ids happening to be disjoint. They are not disjoint by construction:
       * id 0 is shared by legacy rows and any unregistered source. Without
       * this a CGM sample within the window would overwrite a fingerstick's
       * value in place, leave it flagged BGM, and return HIST_DUP so the CGM
       * sample was never persisted at all. */
      if (h->v[i].kind != (unsigned char)kind)
         continue;
      long d = t - h->v[i].t;
      if (d < 0)
         d = -d;
      if (d <= window) {
         /* Do NOT mutate. Callers persist only on a non-zero result, so an
          * in-place restatement updated memory while the append-only log kept
          * the original -- the two then disagreed about the same datapoint,
          * and after a restart the UI and the alarm silently reverted to the
          * older value. A restatement is either authoritative (and must be
          * logged) or it is not; treating the first sample as authoritative
          * keeps memory and disk identical, which is the property that makes
          * the log trustworthy. */
         return HIST_DUP;
      }
   }
   if (h->n == NHIST && t <= h->v[NHIST - 1].t)
      return HIST_OLD; /* genuinely new, but off the end of the display window
                        */
   if (h->n < NHIST)
      h->n++;
   /* Insertion sort keeps g_hist newest-first, which is what makes the merged
    * multi-sensor history monotonic in memory even though the file stays in
    * arrival order. Ties break on source id so the order is total and stable
    * rather than dependent on which BLE thread got there first. */
   int i = h->n - 1;
   while (i > 0 &&
          (h->v[i - 1].t < t ||
           (h->v[i - 1].t == t && h->v[i - 1].src > (unsigned short)src))) {
      h->v[i] = h->v[i - 1];
      i--;
   }
   h->v[i].t     = t;
   h->v[i].glu   = (short)glu;
   h->v[i].trend = (short)trend;
   h->v[i].src   = (unsigned short)src;
   h->v[i].kind  = (unsigned char)kind;
   h->v[i].lead  = (unsigned char)lead;
   return HIST_NEW;
}

int hist_prev_glu(long t, int src, long not_before)
{
   /* g_hist is newest-first, so the first match older than `t` is the one
    * wanted. KIND_BGM is skipped: a fingerstick is a different instrument
    * with its own offset, and the chirp describes the CGM's own movement. */
   for (int i = 0; i < g_nhist; i++) {
      if (g_hist[i].src != (unsigned short)src)
         continue;
      if (g_hist[i].kind == KIND_BGM)
         continue;
      if (g_hist[i].t < t)
         /* Inside the window it is the previous READING; older than that it
          * is the far side of a GAP, and the difference across a gap is not a
          * rate. Returning -1 there is what keeps the chirp honest. */
         return (g_hist[i].t >= not_before) ? g_hist[i].glu : -1;
   }
   return -1;
}

/* 0 on success, -1 if the row did NOT reach the disk.
 *
 * Returning void swallows the open() failure outright: a reading that could
 * not be written is displayed, alarmed on, counted in time-in-range and then
 * simply absent after a restart, with nothing said to anyone. app/insulin.c
 * refuses visibly for the same class of failure -- "a dose the user believes
 * recorded but is not would corrupt every judgement made on top of the log"
 * -- and a glucose reading is the same argument with more of the log resting
 * on it. The short-write path rolls back and logs; the caller has to be told
 * too. */
int store_append(long t, int glu, int trend, int rssi, int has_rssi, int src,
                 long raw, long tz, int kind, int rescale_pm,
                 enum warm_state warm, int lead, long long recv_ms, long clock,
                 int has_clock, int temp_dc, int has_temp)
{
   /* THE HEADER AND THE FIRST ROW TOGETHER, and the whole append in one
    * operation (see log_append). Spelled out here as open / lseek / write the
    * header / write the row / close -- and again in three other files -- it
    * carries two holes in each copy: a first record that is not atomic (a
    * failure after the row reaches the file makes the caller's retry write it
    * twice) and a failed rollback reported as a clean failure. */
   long lag = realtime_s() - t; /* arrival delay from the datapoint stamp */
   char line[200];
   /* Rescale factor column: a decimal (1.040) when this glucose was rescaled,
    * empty when it was not (1.000). Loaders read positionally through `kind`
    * and ignore the fields after it, so it is pure provenance. */
   char rs[12];
   if (rescale_pm > 0 && rescale_pm != 1000)
      (void)snprintf(rs, sizeof rs, "%d.%03d", rescale_pm / 1000,
                     rescale_pm % 1000);
   else
      rs[0] = 0;
   /* Warm-up column: what the sensor said about itself, empty when it said
    * nothing. Empty rather than a third number, because that is
    * what every row written before this column existed already says, and a
    * loader must read the two the same way. */
   char ws[4];
   if (warm == WARM_NO || warm == WARM_YES)
      (void)snprintf(ws, sizeof ws, "%d", (int)warm);
   else
      ws[0] = 0;
   /* Screen column: the screen as this reading arrived (store_note_screen),
    * empty when it is not known. With recv_lag_s it shows whether late and
    * backfilled readings follow the screen being off. */
   char sc[4];
   const int scr = atomic_load_explicit(&g_screen, memory_order_relaxed);
   if (scr >= 0)
      (void)snprintf(sc, sizeof sc, "%d", scr);
   else
      sc[0] = 0;
   /* Shown column: 1 when Pancra's screen was in front as this reading
    * arrived (store_note_shown). */
   const int shown = atomic_load_explicit(&g_shown, memory_order_relaxed);
   /* Lead column: 1 when this sensor was the primary as the reading arrived,
    * 0 when another was, empty when that is not known. */
   char ld[4];
   if (lead == READ_LEAD_YES || lead == READ_LEAD_NO)
      (void)snprintf(ld, sizeof ld, "%d", lead == READ_LEAD_YES ? 1 : 0);
   else
      ld[0] = 0;
   /* Arrival columns: a live reading's arrival on the phone's clock in
    * milliseconds, and the sensor's own clock from the same frame. Together
    * they time the sensor's clock against the phone's to a fraction of a
    * second: the arrival moves with each connection's delay, and so falls at
    * a different point within the sensor's whole second each time. Empty
    * for backfill and meter readings. */
   char rm[24];
   char ck[16];
   if (recv_ms > 0)
      (void)snprintf(rm, sizeof rm, "%lld", recv_ms);
   else
      rm[0] = 0;
   if (has_clock)
      (void)snprintf(ck, sizeof ck, "%ld", clock);
   else
      ck[0] = 0;
   /* Temperature column: the phone's battery temperature in degrees Celsius
    * to a tenth as a live reading arrived, empty when it is not known. */
   char tp[12];
   const int tmag = temp_dc < 0 ? -temp_dc : temp_dc;
   if (has_temp)
      (void)snprintf(tp, sizeof tp, "%s%d.%d", temp_dc < 0 ? "-" : "",
                     tmag / 10, tmag % 10);
   else
      tp[0] = 0;
   /* The file is an ARRIVAL log, never re-sorted -- that is what keeps it
    * append-only and crash-safe. Monotonic order is a property of the sorted
    * in-memory view (see hist_insert), not of the bytes on disk. */
   int n =
       has_rssi
           ? snprintf(
                 line, sizeof line,
                 "%ld,%d,%d,%d,%ld,%d,%ld,%ld,%d,%s,%s,%s,%d,%s,%s,%s,%s\n", t,
                 glu, trend, rssi, lag, src, raw, tz, kind, rs, ws, sc, shown,
                 ld, rm, ck, tp)
           : snprintf(line, sizeof line,
                      "%ld,%d,%d,,%ld,%d,%ld,%ld,%d,%s,%s,%s,%d,%s,%s,%s,%s\n",
                      t, glu, trend, lag, src, raw, tz, kind, rs, ws, sc, shown,
                      ld, rm, ck, tp);
   n      = clampn(n, sizeof line);
   int rc = log_append(g_store_path, g_store_hdr, (int)sizeof g_store_hdr - 1,
                       line, n);
   if (rc == LOG_DAMAGED) {
      /* A PARTIAL ROW IS STILL IN THE FILE. Distinct from "nothing was
       * written": the next append would splice onto it, and the log now needs
       * saying so rather than being retried blindly. */
      LOGW("store: a partial row could NOT be rolled back; %s is damaged",
           g_store_path);
      return rc;
   }
   if (rc != LOG_OK) {
      LOGW("store: the reading was not written");
      return rc;
   }
   g_stored++;
   record_mutated(); /* a synced record changed: see util.h */
   return 0;
}

int store_count(void)
{
   int fd = open(g_store_path, O_RDONLY, 0);
   if (fd < 0)
      return 0;
   char b[4096];
   long n            = 0;
   int c             = 0;
   int at_line_start = 1;
   int comment       = 0; /* current line is a leading-'#' header/comment */
   while ((n = read(fd, b, sizeof b)) > 0)
      for (long i = 0; i < n; i++) {
         if (at_line_start) {
            comment       = (b[i] == '#');
            at_line_start = 0;
         }
         if (b[i] == '\n') {
            if (!comment)
               c++;
            at_line_start = 1;
         }
      }
   close(fd);
   return c;
}

enum hist_insert_result hist_insert(long t, int glu, int trend, int src,
                                    int kind, int lead)
{
   struct hist_tab h = live_hist();
   int r             = tab_insert(&h, t, glu, trend, src, kind, lead);
   /* `n` is a copy, so it is written back here; the rows themselves went
    * straight into g_hist through the pointer. */
   g_nhist = h.n;
   crash_publish_nhist(g_nhist);
   return (enum hist_insert_result)r;
}

/* What a load is building, carried across chunks. */
/* THE LOAD'S TABLE: the same newest NHIST readings tab_insert keeps, held
 * OLDEST-FIRST in a buffer of twice that size, `a[lo..hi)`.
 *
 * The log is read oldest row first, and newest-first is the order a row that
 * arrives in order has to go to the FRONT of: every row would move every
 * reading already held, and the duplicate test scans them all, so a log of N
 * rows costs N x NHIST either way -- most of a second at startup on the phone,
 * and growing with every day of history. Oldest-first, a row in arrival order
 * goes on the end, the oldest is dropped by moving `lo`, the duplicate test
 * and the place a late row goes are both binary searches, and the buffer is
 * compacted once per NHIST rows.
 *
 * WHAT IS KEPT IS EXACTLY WHAT tab_insert KEEPS, in exactly the reverse
 * order, so the reversed copy store_load swaps in is the table a row-by-row
 * tab_insert of the same file would have built: the same duplicate rule
 * against the readings held at that moment, the same refusal of a reading no
 * newer than the oldest of a full table, the same reading dropped to make
 * room, and the same order between readings that share a timestamp. */
struct load_tab {
   struct reading *a; /* 2 * NHIST */
   int lo, hi;
};

/* Does `e` sort OLDER than a reading at (t, src) about to be inserted --
 * below it in tab_insert's newest-first order? Exactly tab_insert's shift
 * test: older, or as old from a higher source id. Everything for which this
 * holds sits before everything for which it does not. */
static int load_older(const struct reading *e, long t, int src)
{
   return e->t < t || (e->t == t && e->src > (unsigned short)src);
}

static void load_insert(struct load_tab *lt, long t, int glu, int trend,
                        int src, int kind, int lead)
{
   kind        = (kind == KIND_BGM) ? KIND_BGM : KIND_CGM;
   long window = (kind == KIND_BGM) ? 0 : 150;
   /* THE DUPLICATE TEST over the readings within the window, which are one
    * run of the time-sorted table: the first at or after t - window, and on
    * while still at or before t + window. */
   int lo = lt->lo, hi = lt->hi;
   while (lo < hi) {
      const int mid = lo + ((hi - lo) / 2);
      if (lt->a[mid].t < t - window)
         lo = mid + 1;
      else
         hi = mid;
   }
   for (int i = lo; i < lt->hi && lt->a[i].t <= t + window; i++)
      if (lt->a[i].src == (unsigned short)src &&
          lt->a[i].kind == (unsigned char)kind)
         return;
   if (lt->hi - lt->lo == NHIST) {
      if (t <= lt->a[lt->lo].t)
         return; /* no newer than the oldest of a full table */
      lt->lo++;  /* the oldest makes room */
   }
   if (lt->hi == 2 * NHIST) {
      const int n = lt->hi - lt->lo;
      memmove(lt->a, lt->a + lt->lo, (size_t)n * sizeof *lt->a);
      lt->lo = 0;
      lt->hi = n;
   }
   /* WHERE IT GOES: after every reading that sorts older than it. */
   lo = lt->lo;
   hi = lt->hi;
   while (lo < hi) {
      const int mid = lo + ((hi - lo) / 2);
      if (load_older(&lt->a[mid], t, src))
         lo = mid + 1;
      else
         hi = mid;
   }
   memmove(lt->a + lo + 1, lt->a + lo, (size_t)(lt->hi - lo) * sizeof *lt->a);
   lt->hi++;
   lt->a[lo].t     = t;
   lt->a[lo].glu   = (short)glu;
   lt->a[lo].trend = (short)trend;
   lt->a[lo].src   = (unsigned short)src;
   lt->a[lo].kind  = (unsigned char)kind;
   lt->a[lo].lead  = (unsigned char)lead;
}

struct load_ctx {
   struct load_tab tab;
   struct streak_pt *pts; /* every CGM row, for the streak */
   int npts, cpts;
   long best_t;   /* timestamp of the newest row seen anywhere in the file */
   int best_rssi; /* ...and the link RSSI recorded with it */
   int best_ok;
};

static int store_load_chunk(struct load_ctx *c, char *buf);

/* One CGM row into the load's streak rows. A row that cannot be held leaves
 * the streak short of it, which is the cost of an allocation the phone could
 * not make. */
static void load_pt(struct load_ctx *c, struct streak_pt x)
{
   if (c->npts == c->cpts) {
      const int ncap      = c->cpts ? c->cpts * 2 : 65536;
      struct streak_pt *q = realloc(c->pts, (size_t)ncap * sizeof *q);
      if (!q)
         return;
      c->pts  = q;
      c->cpts = ncap;
   }
   c->pts[c->npts++] = x;
}

int store_load(int prime, const struct sensor_start *starts, int ns)
{
   /* The last-seen table is a set of maxima and this is a whole re-read:
    * clear it, or a restore leaves dates from rows the file no longer has. */
   store_src_last_reset();
   int fd = open(g_store_path, O_RDONLY, 0);
   if (fd < 0)
      return errno == ENOENT ? 0 : -1;
   /* STAGE, VALIDATE, SWAP -- and the staging is the point.
    *
    * Inserting straight into the live table is correct exactly once: at
    * startup, into a table that is empty by construction. Asked to RELOAD a
    * log that has been rewritten underneath the app -- which is what a cloud
    * restore does -- insertion produces the UNION of the live table and the
    * restored file. See struct hist_tab for the two ways that shows on the
    * screen; both last until the next restart, and neither looks like an
    * error.
    *
    * ~79 kB (NHIST x 16 B), and while it is held the phone has TWO histories
    * in memory. That is the price of never being between them: the previous
    * table stays whole and answerable -- the frame builder and the alarm both
    * read it under the same lock this runs under -- right up to the single
    * memcpy that replaces it. It is freed before this function returns, so
    * the cost is the duration of one load and not a permanent doubling.
    * malloc rather than a second static array for the same reason. The
    * load's own oldest-first table (struct load_tab, twice NHIST) is held
    * for the same span and freed before the swap. */
   struct reading *stage = calloc(NHIST, sizeof *stage);
   if (!stage) {
      /* NOTHING IS TOUCHED. The live table, the current reading and the row
       * count all still describe the log the app was showing a moment ago,
       * which is the whole contract of the failure path: a restore that
       * leaves the user with neither their previous history nor the restored
       * one is the worst of the three outcomes. */
      close(fd);
      return -1;
   }
   struct reading *asc = calloc(2 * NHIST, sizeof *asc);
   if (!asc) {
      free(stage);
      close(fd);
      return -1;
   }
   struct load_ctx ctx = {
       {asc, 0, 0},
       NULL, 0, 0, 0, 0, 0
   };
   /* THE WHOLE FILE, not a tail.
    *
    * The log is in ARRIVAL order, which is not time order, so "the last N
    * bytes" is not "the newest N readings". Importing months of server
    * history appends thousands of OLD rows at the end -- after which the
    * tail held April while July sat further up the file, and a restart came
    * back with an empty plot and empty 1D/3D/7D statistics from a log that
    * was completely intact.
    *
    * hist_insert keeps the newest NHIST BY TIMESTAMP whatever order they
    * arrive in, so one pass over everything is both correct and simple. It
    * costs a parse of a file measured in megabytes, once, at startup. */
   static char buf[STORE_TAIL + 1];
   long cap    = (long)sizeof buf - 1;
   long carry  = 0; /* bytes of a partial line held over */
   long n      = 0;
   int damaged = 0;
   int unterm  = 0; /* the file ended without a newline */
   while ((n = read(fd, buf + carry, cap - carry)) > 0 || carry > 0) {
      if (n <= 0 && carry > 0) {
         /* THE LAST BYTES OF THE FILE WITH NO NEWLINE AFTER THEM -- what is
          * left over once every complete line has been processed. The file is
          * append-only and every finished row ends in a newline, so this is a
          * write that did not finish: power loss, or a full disk mid-append.
          * The bytes may parse perfectly and still be half a reading -- a
          * plausible glucose at a plausible time that nobody measured -- so
          * they are NOT published. Publishing them and returning success is
          * the one combination that puts an invented reading into the plot
          * and the alarms. */
         unterm = 1;
         break;
      }
      long have = carry + (n > 0 ? n : 0);
      buf[have] = 0;
      long last = have;
      if (n > 0) { /* trim to the last complete line */
         while (last > 0 && buf[last - 1] != '\n')
            last--;
         if (last == 0) {
            /* One line longer than the whole buffer: it cannot be a reading,
             * and parsing it would parse a TRUNCATION of one -- a fabricated
             * value at a fabricated time. Drop it and say so. */
            damaged = 1;
            buf[0]  = 0;
            carry   = 0;
            continue;
         }
      }
      char keep[512];
      long nkeep = have - last;
      if (nkeep > (long)sizeof keep)
         nkeep = 0;
      if (nkeep > 0)
         memcpy(keep, buf + last, (size_t)nkeep);
      buf[last] = 0;
      if (!store_load_chunk(&ctx, buf))
         damaged = 1;
      if (n <= 0)
         break;
      carry = nkeep;
      if (carry > 0)
         memcpy(buf, keep, (size_t)carry);
   }
   close(fd);
   if (unterm)
      damaged = 1;

   /* THE SOURCE WAS NEVER SEEN WHOLE. A read() that FAILED is not end of
    * file: we do not know what the rest of the log said, so the staged table
    * is not a table, it is a prefix. Throw it away and leave everything as it
    * was -- history, current reading and row count all still describe the log
    * the app was showing, and the caller is told the load failed.
    *
    * A DAMAGED ROW IS NOT THIS, and the distinction is the one a later reader
    * will get wrong. `damaged` means individual rows were rejected -- a line
    * that does not parse, a glucose or a time no reading can have, a final
    * write cut short by a power loss. The whole file was still read, so the
    * staged table IS the record minus rows that were never readings, and the
    * user keeps everything that survived. Discarding a person's entire
    * history because one row of an append-only log got spliced would be a far
    * worse answer than the understatement the -1 already reports. */
   if (n < 0) {
      free(asc);
      free(stage);
      free(ctx.pts);
      return -1;
   }

   /* NEWEST-FIRST, the order g_hist is kept in: the load's table reversed. */
   const int nload = ctx.tab.hi - ctx.tab.lo;
   for (int k = 0; k < nload; k++)
      stage[k] = asc[ctx.tab.hi - 1 - k];
   free(asc);

   /* THE SWAP. One memcpy and one store, with the history lock already held
    * by the caller (see store.h): nothing can observe a table that is half
    * this load and half the last one. Only `nload` entries are live, so
    * only they are copied -- the rest of g_hist is unreachable through
    * hist_at/hist_copy, both of which bound on g_nhist. */
   memcpy(g_hist, stage, (size_t)nload * sizeof *g_hist);
   g_nhist = nload;
   crash_publish_nhist(g_nhist);
   free(stage);

   /* PUBLISHED AFTER THE SWAP, both of them. hist_refresh_current derives the
    * big number from g_hist, so running it per chunk would bind the current
    * reading to a table that is still being built. */
   hist_refresh_current(prime);
   if (ctx.best_ok) {
      g_cur_rssi    = ctx.best_rssi;
      g_cur_rssi_ok = 1;
   }
   /* THE ROW COUNT IS THE FILE'S, not the tail's: the settings screen reports
    * how many readings are stored, and the tail holds only the last NHIST of
    * them. Counted here rather than by the caller, which had to know to do it
    * and which counter it was setting. */
   g_stored = store_count();
   /* THE STREAK, from every CGM row the file holds and the starts the caller
    * gathered. */
   free(g_spts);
   g_spts  = ctx.pts;
   g_cspts = ctx.cpts;
   g_nspts = streak_sort(g_spts, ctx.npts);
   g_nsst  = 0;
   for (int i = 0; i < ns && starts; i++)
      streak_note_start(starts[i].id, starts[i].start);
   streak_rebuild_locked();
   /* What is lost when this returns -1 is not a file -- it is history: g_hist
    * drives the plot, the time-in-range figures and (through
    * g_cur_glu/g_cur_time) the alarm's idea of the current reading. Coming up
    * with a silently short record looks exactly like a working app that has
    * simply not seen much, so the caller must say so rather than render a
    * partial record as a complete one. A never-written log is still fine: the
    * open above answers that case with 0. */
   return damaged ? -1 : 0;
}

/* Parse one chunk of WHOLE lines from the log (see store_load). Chunks are
 * line-aligned by the caller, so there is no partial first line to skip. */
/* Returns 1 when every row in the chunk was taken or was a comment, 0 when
 * one was REJECTED -- a row that does not parse, or holds a glucose or a time
 * no reading can have. Skipping it is right; reporting success afterwards is
 * not, because this log is the record and it is never rewritten. */
static int store_load_chunk(struct load_ctx *c, char *buf)
{
   int damaged = 0;
   char *p     = buf;
   long now    = realtime_s();
   while (*p) {
      if (*p == '#') { /* header / comment line */
         while (*p && *p != '\n')
            p++;
         if (*p == '\n')
            p++;
         continue;
      }
      char *e = p;
      while (*e && *e != '\n')
         e++;
      char *q = p;
      /* Fields are read positionally and a missing one yields present = 0, so
       * v1 rows (5 fields, pre-registry) still load: src and kind fall back to
       * 0, which is exactly "legacy Stelo, continuous". */
      int have_rssi = 0;
      long t        = rdfield(&q, e, 0);
      long glu      = rdfield(&q, e, 0);
      long tr       = rdfield(&q, e, 0);
      long rssi     = rdfield(&q, e, &have_rssi);
      (void)rdfield(&q, e, 0); /* recv_lag: diagnostics only */
      /* BOUNDED ON THE WIDE SIDE, before anything narrows it. struct reading
       * holds `src` in sixteen bits and `trend` in a short, so a bound applied
       * after the cast is no bound at all: 65537 wraps to 1 and this row is
       * then attributed to device 1 -- in the DEVICES row's last reading, in
       * hist_copy_src, which is the alarm's per-sensor sample, and in
       * hist_newest_t, which suppresses that device's advert-driven reconnect
       * for 300 s. An id that cannot name any device on this phone reads as 0,
       * the unattributed trace, exactly as plot_store_row reads it: this is
       * the second reader of the same file and it answers the same way.
       * A trend outside the field is decoration, so it reads as flat. */
      long src = rdfield(&q, e, 0);
      if (src < 0 || src > STORE_SRC_MAX)
         src = 0;
      if (tr < STORE_TREND_MIN || tr > STORE_TREND_MAX)
         tr = 0;
      (void)rdfield(&q, e, 0); /* raw_time: kept for later re-conversion */
      (void)rdfield(&q, e, 0); /* tz_off:   ditto */
      /* ---- THE KIND IS EVIDENCE, NOT A DEFAULT -------------
       *
       * A missing field yields 0, which is KIND_CGM -- correct for a v1 row,
       * where the schema had no kind column and every row WAS a CGM sample.
       * That inference is sound because the SCHEMA says so: the field is
       * absent, so the row predates fingersticks entirely.
       *
       * A field that is PRESENT and is neither 0 nor 1 says nothing of the
       * sort. Normalised to CGM further down, it would make a damaged or
       * spliced row eligible for the headline number, the alarms and the
       * statistics -- all of which are CGM-only. There is no honest
       * reading of "2" here, so the row is refused: `damaged` already means
       * "individual rows were rejected", the user keeps everything else, and
       * nothing invented reaches a CGM-only path. */
      int have_kind = 0;
      long kind     = rdfield(&q, e, &have_kind);
      int kind_ok   = !have_kind || kind == KIND_CGM || kind == KIND_BGM;
      /* rescale, warm, screen and shown are provenance; then the lead. */
      for (int k = 0; k < 4; k++)
         skipfield(&q, e);
      int have_lead = 0;
      long lead_v   = rdfield(&q, e, &have_lead);
      int lead      = READ_LEAD_UNKNOWN;
      if (have_lead)
         lead = lead_v == 1 ? READ_LEAD_YES : READ_LEAD_NO;
      /* Same plausibility bound the live path applies (glucose_plausible in
       * main.c) and stat_load applies on replay. Without it, rows written
       * before that gate existed -- a 0 mg/dL warm-up sentinel, or a spliced
       * row from a pre-rollback partial write -- are re-admitted to g_hist on
       * every restart, become g_cur_glu, and fire a spurious LOW alarm on a
       * displayed value of 0. stat_load would meanwhile exclude the same row,
       * so the plot and the statistics would disagree about one file. */
      /* Bound the timestamp at BOTH ends, like the glucose above it. Gating
       * only at zero let any future-dated row -- from a bad meter clock, or a
       * spliced row from a pre-rollback partial write -- back into g_hist on
       * every restart of a file that is never rewritten, where it sorts to the
       * head and pins a phantom point to the right edge of every plot.
       * stat_add_at already rejects hour > now, so without this the plot and
       * the statistics disagreed about the same file. */
      /* now, not now + 3600: stat_add_at rejects any hour past now, so a
       * row in that one-hour margin entered the plot and not the statistics
       * -- the two disagreeing about one file, which is exactly what the
       * bound above it was widened to prevent. */
      /* THE FLOOR comes from every CGM row, the future ones included: under
       * a clock that has gone backwards, the whole real record is "future",
       * and it is exactly what says the clock is wrong (see clock.h). */
      if (kind_ok && kind == KIND_CGM && t > 0 && glu >= STORE_GLU_MIN &&
          glu <= STORE_GLU_MAX)
         clock_floor_note(t);
      if (kind_ok && t > 0 && t <= now && glu >= STORE_GLU_MIN &&
          glu <= STORE_GLU_MAX) {
         /* INTO THE STAGED TABLE, never the live one: nothing this function
          * does may be visible until the whole source has been read. */
         load_insert(&c->tab, t, (int)glu, (int)tr, (int)src, (int)kind, lead);
         src_last_note((int)src, t, (int)kind);
         if (kind == KIND_CGM)
            load_pt(c, (struct streak_pt){.t    = t,
                                          .glu  = (short)glu,
                                          .src  = (unsigned short)src,
                                          .cgm  = 1,
                                          .lead = (unsigned char)lead});
         /* THE NEWEST ROW IN THE WHOLE FILE, not in this chunk. best_t used
          * to be a local reset on every chunk, so the last chunk that
          * happened to carry an RSSI won -- and the log is in ARRIVAL order,
          * so that is not the newest row. Carried in the context, it means
          * what it says. */
         if (t >= c->best_t) {
            c->best_t    = t;
            c->best_rssi = (int)rssi;
            c->best_ok   = have_rssi;
         }
      } else if (e != p) {
         damaged = 1; /* a line that is not a reading */
      }
      p = (*e == '\n') ? e + 1 : e;
   }
   /* NO hist_refresh_current AND NO g_cur_rssi HERE. Both publish, and this
    * function is halfway through reading a file; store_load does them once,
    * after the swap. */
   return !damaged;
}

/* ---- the history lock ---- */

static struct mutex g_hist_lk = MUTEX_INIT;

void store_lock(void)
{
   mutex_lock(&g_hist_lk);
}

void store_unlock(void)
{
   mutex_unlock(&g_hist_lk);
}

int store_trylock(void)
{
   return mutex_trylock(&g_hist_lk);
}

int store_drain(int ms)
{
   return mutex_drain(&g_hist_lk, ms);
}

/* ---- recording one reading ---- */

struct reading_result store_record(const struct reading_event *ev, long gap)
{
   struct reading_result r = {HIST_DUP, 0, -1};
   if (!ev)
      return r;

   store_lock();
   /* BEFORE the insert: afterwards the newest sample from this source is the
    * one being added, and prev_glu would report the reading against itself. */
   r.prev_glu = hist_prev_glu(ev->t, ev->src, ev->t - gap);
   /* With no primary at all every CGM's reading is the one shown. */
   const int lead =
       (ev->prime < 0 || ev->src == ev->prime) ? READ_LEAD_YES : READ_LEAD_NO;
   r.inserted = hist_insert(ev->t, ev->glu, ev->trend, ev->src, ev->kind, lead);
   /* Keep the whole-log answer current, so a device that later drops out
    * of the display tail still has a last-seen time without a reload. */
   src_last_note(ev->src, ev->t, ev->kind);
   if (hist_kept(r.inserted) && ev->kind == KIND_CGM)
      clock_floor_note(ev->t);
   /* ANYTHING THAT WAS KEPT, not HIST_NEW alone -- see store.h. Asked
    * through hist_kept() rather than as a truth value, which asks the
    * question it means rather than reading as "new". */
   /* THE STATISTICS ARE THE PRIMARY'S, as the streak is: see read_lead. */
   if (hist_kept(r.inserted) && !ev->warm && lead == READ_LEAD_YES)
      stat_add(ev->t, ev->glu, ev->warm_unsure);
   if (hist_kept(r.inserted) && ev->kind == KIND_CGM)
      streak_record_locked(&(struct streak_pt){.t    = ev->t,
                                               .glu  = (short)ev->glu,
                                               .src  = (unsigned short)ev->src,
                                               .cgm  = 1,
                                               .lead = (unsigned char)lead},
                           ev->start);
   hist_refresh_current(ev->prime);
   store_unlock();

   /* OUTSIDE the lock: file I/O touches no draw-shared state, and holding a
    * lock the main thread also takes across a write is how a draw ends up
    * waiting on an SD card. Persisted on HIST_OLD as well -- the log is the
    * lifetime record and NHIST is only how much of it fits on screen. */
   if (hist_kept(r.inserted))
      r.persisted =
          store_append(ev->t, ev->glu, ev->trend, ev->rssi, ev->has_rssi,
                       ev->src, ev->raw, ev->tz, ev->kind, ev->rescale_pm,
                       ev->wstate, lead, ev->recv_ms, ev->clock, ev->has_clock,
                       ev->temp_dc, ev->has_temp) == 0;
   return r;
}

/* The reading log's own filename. The shell hands over the data directory
 * and nothing else -- it has no business knowing what this file is called. */
int store_paths(const char *dir)
{
   int ok = 1;
   if (!(data_path(g_store_path, sizeof g_store_path, dir, "/readings.csv")))
      ok = 0;
   return ok;
}

const char *store_path(void)
{
   return g_store_path;
}
