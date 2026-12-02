// SPDX-License-Identifier: GPL-3.0
// gluhist.h --- GLUCOSE HISTORY: which month, three months or year is shown
// Copyright 2026 Jakob Kastelic

/* The screen shows one window at a time: a whole calendar month, that month
 * and the two before it, or the whole year a month is in (struct span_nav),
 * from local midnight starting its first day to local midnight after its
 * last. The current month or year runs on past today to its end, so day 1 is
 * always at the left edge.
 *
 * Boundaries are LOCAL midnights, resolved to instants in the offset in force
 * at each one, so a day that changes offset is 23 or 25 hours long and the
 * window still runs midnight to midnight. */
#ifndef PANCRA_GLUHIST_H
#define PANCRA_GLUHIST_H

#include "uimodel.h" /* struct ui_gluhist, struct span_nav */

/* MA_GLUHIST_OPEN / _BACK / _MON / _SPAN. Returns 1 when `action` was one of
 * these. Opening shows the current month, or year, in the span last
 * chosen. */
int gluhist_action(int action, int ix);

/* The window now chosen: `start` and `end` are its first and one-past-last
 * instants, and `out` gets the span (`out->sum` is left alone). */
void gluhist_window(long *start, long *end, struct ui_gluhist *out);

#endif
