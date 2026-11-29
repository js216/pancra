// SPDX-License-Identifier: GPL-3.0
// logsload.h --- re-read every log from disk, after a restore
// Copyright 2026 Jakob Kastelic
//
/* TWO REASONS, ONE WORKER. sync_restore writes the log FILES directly --
 * that is what a restore is -- and nothing in memory knows the rows arrived.
 * And every loader keeps only the rows up to "now" and measures its windows
 * back from it, so when the clock moves by months the record in memory is the
 * wrong one. Without a reload the plot, the statistics and the history go on
 * showing what they showed before.
 *
 * It is not in reading.c because it has nothing to do with a reading: it
 * reloads the registry, the history, the statistics, the insulin, the weight,
 * the food and its vocabulary, and the exercise -- seven modules, whose
 * headers reading.c was including for this one function. The ORDER it does
 * them in is the whole content of this module, and the reasons are in the
 * implementation beside each step.
 */
#ifndef LOGSLOAD_H
#define LOGSLOAD_H

#include "wireint.h" /* int64_t: an epoch from clock_epoch */

/* Re-read every log from disk. Runs on the sync worker only. */
void pancra_logs_reload(void);

/* THE CLOCK THE LOGS IN MEMORY WERE READ AGAINST (clock_epoch). Startup
 * records it before its own loads; a reload records the value it started
 * under. */
void logs_mark_loaded(int64_t epoch);

/* Whether the clock has moved by more than two minutes since then. A reading
 * stored meanwhile is compared with a history read against the wrong "now":
 * the dedup cannot see the rows it would duplicate, so the readings paths wait
 * the few seconds a reload takes. */
int logs_stale(void);

/* If the logs are stale, ask the sync worker to re-read them. Cheap; called
 * from both heartbeats and when Android says the clock was set. */
void pancra_clock_watch(void);

#endif
