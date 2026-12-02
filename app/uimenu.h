// SPDX-License-Identifier: GPL-3.0
// uimenu.h --- the main screen's shortcut buttons
// Copyright 2026 Jakob Kastelic
/*
 * DECLARED WHERE IT IS IMPLEMENTED. These lived in uifmt.h, a header of
 * presentation constants that had collected the helpers of four different
 * renderers -- so every file that wanted one number depended on all of
 * them, and the graph could not tell the pile from an interface.
 */
#ifndef PANCRA_UIMENU_H
#define PANCRA_UIMENU_H

#include "uimodel.h" /* struct ui_sensor: what these two ask about */

int ui_shortcut_code(int slot);
/* MA_* action, or 0 if slot is out of range */
/* The name to draw: the button's name, or with `brief` its shorter one. */
const char *ui_shortcut_label(int slot, int brief);
/* How many buttons there are: the main screen draws every one. */
int ui_shortcut_count(void);

/* ---- two questions the menus answer about a device -------------------
 *
 * uimenu.c's, and declared here rather than in the family's shared private
 * header for the reason given in uidraw.h. */
const char *dev_state_abbrev(const char *st, char *out, int n);

int cgm_expired(const struct ui_sensor *s);

#endif
