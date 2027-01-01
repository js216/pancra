// SPDX-License-Identifier: GPL-3.0
// g7.h --- the sensor side of the Dexcom G7 protocol, for a fake sensor
// Copyright 2026 Jakob Kastelic

/* A Dexcom G7 as the phone sees it over GATT: four characteristics, a
 * J-PAKE pairing on the 4-digit code, a token/challenge authentication on the
 * key that pairing derives, a certificate and key-challenge exchange that
 * bonds the phone, and then glucose on request. This is the sensor's half of
 * the conversation app/dexproto.c holds from the phone's side.
 *
 * NO I/O. Writes come in through g7_write; everything the sensor sends goes
 * out through the emit callback, one notification or indication per call, in
 * order. Time is passed in, so a test can run a whole session in an instant.
 * fakeg7.c puts this behind a line protocol on stdin/stdout for fakeg7.py,
 * which owns the Bluetooth side; g7test.c drives it with Pancra's own driver.
 *
 * THE SESSION is a fixed function of time: one reading every G7_PERIOD_S
 * seconds of session time, its value a smooth curve of the reading index, so
 * a backfill asked for twice returns the same numbers. The state byte follows
 * the real sensor's: no value yet, warmup, active, ended. */

#ifndef G7_H
#define G7_H

#include <stddef.h>
#include <stdint.h>

#define G7_PERIOD_S 300           /* a reading every five minutes */
#define G7_WARMUP_S 3600          /* state 0x02 until here */
#define G7_WEAR_S   (15L * 86400) /* SW14758, the 15-day G7 */
#define G7_GRACE_S  (12L * 3600)  /* still delivering after nominal wear */
#define G7_CODE_MAX 8

/* The EGV state byte (offset 14 of the 0x4e reply). */
#define G7_ST_NOVALUE 0x1b /* session started, no reading produced yet */
#define G7_ST_WARMUP  0x02
#define G7_ST_ACTIVE  0x06
#define G7_ST_ENDED   0x18

enum g7_chr { G7_CTRL, G7_AUTH, G7_DATA, G7_ROUND, G7_NCHR };

typedef void (*g7_emit_fn)(void *ctx, enum g7_chr c, const uint8_t *d, int n);

/* What survives a disconnect, and a restart through g7_save/g7_load. */
struct g7_persist {
   char code[G7_CODE_MAX + 1]; /* the pairing code, ASCII digits */
   uint8_t key[16];            /* the key the last pairing derived */
   int have_key;
   int bonded; /* a phone completed the key challenge on that key */
   long start; /* session start, wall-clock seconds */
};

struct jpake;

/* Per-connection progress. */
enum g7_phase {
   G7_P_OPEN,   /* connected; nothing proven */
   G7_P_ROUNDS, /* J-PAKE in progress */
   G7_P_CHAL,   /* 03 sent, waiting for the phone's 04 */
   G7_P_AUTHED, /* 05 sent with auth=1: commands are answered */
   G7_P_CERT,   /* receiving the phone's certificate */
   G7_P_KEYSIG, /* 0c sent, receiving the phone's signature */
   G7_P_FAILED  /* refused; nothing more is answered on this link */
};

struct g7_stats {
   int pairings; /* J-PAKE runs that derived a key */
   int auths;    /* authentications that succeeded */
   int bonds;    /* key challenges the phone's signature passed */
   int egvs;     /* 0x4e replies sent */
   int records;  /* backfill records sent */
   int refusals; /* authentications or signatures refused */
};

struct g7 {
   struct g7_persist p;
   int dirty; /* p changed since the last g7_save */
   g7_emit_fn emit;
   void *ctx;
   enum g7_phase phase;
   struct jpake *jp;
   int round;       /* the round the phone asked for last, 0..2 */
   uint8_t rx[512]; /* ROUND bytes from the phone for the current step */
   int rx_len;
   int rx_want;         /* bytes expected before the step completes */
   uint8_t token[8];    /* the phone's AuthRequest token */
   uint8_t chal[8];     /* the challenge we sent in 03 */
   uint8_t keychal[18]; /* the 0c we sent: what the phone must sign */
   int cert_idx;
   uint16_t last_bg;  /* the last calibration accepted, mg/dL */
   uint32_t last_cal; /* and its session time */
   struct g7_stats st;
   void (*log)(void *ctx, const char *msg);
};

/* A fresh sensor whose session started at `start`, paired by `code`. */
void g7_init(struct g7 *s, const char *code, long start, g7_emit_fn emit,
             void *ctx);
/* A central connected; per-connection state starts over. */
void g7_connect(struct g7 *s);
/* The central disconnected. */
void g7_disconnect(struct g7 *s);
/* The central wrote `d` to characteristic `c` at wall-clock `now`. */
void g7_write(struct g7 *s, enum g7_chr c, const uint8_t *d, int n, long now);

/* The reading the sensor holds at `now`: its session time, glucose and
 * state. 0 when the session has produced no reading yet. */
int g7_reading(const struct g7 *s, long now, uint32_t *at, int *glucose,
               int *trend, int *state);
/* The glucose of reading `k` (session time k * G7_PERIOD_S), mg/dL. */
int g7_glucose(long k);

/* Persist to / restore from a small text file. 0 on success. */
int g7_save(struct g7 *s, const char *path);
int g7_load(struct g7 *s, const char *path);

#endif
