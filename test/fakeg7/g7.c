// SPDX-License-Identifier: GPL-3.0
// g7.c --- the sensor side of the Dexcom G7 protocol, for a fake sensor
// Copyright 2026 Jakob Kastelic

/* See g7.h. The message formats are the ones app/dexproto.c sends and
 * parses; each handler below names the phone-side function it answers.
 *
 * Two things a real sensor has and this one does not:
 *   - Dexcom's certificates. The phone counts the sensor's certificate bytes
 *     and never inspects them, so each is a labelled filler of a plausible
 *     length.
 *   - A device key. The sensor's signature over the phone's key challenge is
 *     likewise received and not checked by the phone, so it is 64 random
 *     bytes.
 * The phone's own signature IS checked, against the public key of the
 * certificate it sends (dexcom_verify_challenge): a phone that signs wrongly
 * is refused, as a real sensor would refuse it. */

#include "g7.h"
#include "dexcom.h" /* dexcom_dex8, dexcom_verify_challenge */
#include "jpake.h"
#include "rand.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHUNK 20 /* the payload of one notification at the default MTU */

/* Lengths of the two certificates the sensor presents. */
#define CERT0_LEN 457
#define CERT1_LEN 441

static void say(struct g7 *s, const char *fmt, ...)
{
   if (!s->log)
      return;
   char b[200];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(b, sizeof b, fmt, ap);
   va_end(ap);
   s->log(s->ctx, b);
}

static void put16(uint8_t *p, unsigned v)
{
   p[0] = (uint8_t)v;
   p[1] = (uint8_t)(v >> 8U);
}

static void put32(uint8_t *p, uint32_t v)
{
   p[0] = (uint8_t)v;
   p[1] = (uint8_t)(v >> 8U);
   p[2] = (uint8_t)(v >> 16U);
   p[3] = (uint8_t)(v >> 24U);
}

static uint32_t get32(const uint8_t *p)
{
   return (uint32_t)p[0] | (uint32_t)p[1] << 8U | (uint32_t)p[2] << 16U |
          (uint32_t)p[3] << 24U;
}

static void send(struct g7 *s, enum g7_chr c, const uint8_t *d, int n)
{
   s->emit(s->ctx, c, d, n);
}

/* `n` bytes on ROUND, CHUNK at a time: how the sensor sends anything longer
 * than one notification (J-PAKE rounds, certificates, signatures). */
static void send_chunked(struct g7 *s, const uint8_t *d, int n)
{
   for (int o = 0; o < n; o += CHUNK)
      send(s, G7_ROUND, d + o, n - o > CHUNK ? CHUNK : n - o);
}

static void expect_rx(struct g7 *s, int want)
{
   s->rx_len  = 0;
   s->rx_want = want;
}

static void fail(struct g7 *s, const char *why)
{
   say(s, "refused: %s", why);
   s->st.refusals++;
   s->phase = G7_P_FAILED;
}

void g7_init(struct g7 *s, const char *code, long start, g7_emit_fn emit,
             void *ctx)
{
   memset(s, 0, sizeof *s);
   jpake_init();
   snprintf(s->p.code, sizeof s->p.code, "%s", code);
   s->p.start = start;
   s->emit    = emit;
   s->ctx     = ctx;
   s->dirty   = 1;
}

void g7_connect(struct g7 *s)
{
   if (s->jp)
      jpake_free(s->jp);
   s->jp    = NULL;
   s->phase = G7_P_OPEN;
   s->round = 0;
   expect_rx(s, 0);
}

void g7_disconnect(struct g7 *s)
{
   g7_connect(s);
}

/* ---- the session ---- */

int g7_glucose(long k)
{
   /* Two slow waves: a 3-hour swing and a longer drift, 70..180 mg/dL. */
   const double pi = 3.14159265358979323846;
   double v        = 125.0 + 40.0 * sin(2.0 * pi * (double)k / 36.0) +
                     15.0 * sin(2.0 * pi * (double)k / 101.0);
   return (int)(v + 0.5);
}

/* mg/dL per minute, times ten, over the last five minutes; 127 when there
 * is no previous reading. */
static int trend_of(long k)
{
   if (k < 2)
      return 127;
   int t = (g7_glucose(k) - g7_glucose(k - 1)) * 10 / (G7_PERIOD_S / 60);
   return t > 126 ? 126 : t < -126 ? -126 : t;
}

static int state_at(uint32_t clock)
{
   if (clock < G7_PERIOD_S)
      return G7_ST_NOVALUE;
   if (clock < G7_WARMUP_S)
      return G7_ST_WARMUP;
   if ((long)clock >= G7_WEAR_S + G7_GRACE_S)
      return G7_ST_ENDED;
   return G7_ST_ACTIVE;
}

int g7_reading(const struct g7 *s, long now, uint32_t *at, int *glucose,
               int *trend, int *state)
{
   long clock = now - s->p.start;
   if (clock < G7_PERIOD_S) {
      *state = G7_ST_NOVALUE;
      return 0;
   }
   long k   = clock / G7_PERIOD_S;
   *at      = (uint32_t)(k * G7_PERIOD_S);
   *glucose = g7_glucose(k);
   *trend   = trend_of(k);
   *state   = state_at((uint32_t)clock);
   return 1;
}

/* ---- commands, once authenticated ---- */

/* 0x4e: the current reading (parsed by dexdata_egv). */
static void cmd_egv(struct g7 *s, long now)
{
   uint8_t m[19] = {0x4e};
   long clock    = now - s->p.start;
   if (clock < 0)
      clock = 0;
   uint32_t at = 0;
   int g = 0, t = 127, state = 0;
   int have = g7_reading(s, now, &at, &g, &t, &state);
   put32(m + 2, (uint32_t)clock);
   if (have) {
      long k   = (long)at / G7_PERIOD_S;
      int pred = g + 3 * (g - g7_glucose(k - 1));
      pred     = pred < 40 ? 40 : pred > 400 ? 400 : pred;
      put16(m + 6, (unsigned)k);
      put16(m + 10, (unsigned)(clock - (long)at));
      put16(m + 12, (unsigned)g);
      m[15] = (uint8_t)(int8_t)t;
      put16(m + 16, (unsigned)pred);
   } else {
      /* No reading yet: the 0xfff sentinel, trend unavailable, and an age
       * that runs with the session clock. */
      put16(m + 10, (unsigned)clock);
      put16(m + 12, 0x0fffU);
      m[15] = 0x7f;
   }
   m[14] = (uint8_t)state;
   say(s, "egv clock=%ld glucose=%d state=0x%02x", clock, have ? g : -1, state);
   s->st.egvs++;
   send(s, G7_CTRL, m, (int)sizeof m);
}

/* 0x59 start end: the stored readings with session times in [start, end],
 * nine bytes each (parsed by dexdata_records), two to a notification. */
static void cmd_backfill(struct g7 *s, const uint8_t *d, int n, long now)
{
   if (n < 9)
      return;
   uint32_t from = get32(d + 1), to = get32(d + 5);
   long clock = now - s->p.start;
   long last  = clock / G7_PERIOD_S;
   long k     = ((long)from + G7_PERIOD_S - 1) / G7_PERIOD_S;
   if (k < 1)
      k = 1;
   int sent = 0;
   uint8_t pkt[2 * 9];
   int in = 0;
   for (; k <= last && k * G7_PERIOD_S <= (long)to; k++) {
      uint8_t *r = pkt + 9 * in;
      put32(r, (uint32_t)(k * G7_PERIOD_S));
      put16(r + 4, (unsigned)g7_glucose(k));
      r[6] = (uint8_t)state_at((uint32_t)(k * G7_PERIOD_S));
      r[7] = (uint8_t)(int8_t)trend_of(k);
      r[8] = 0;
      sent++;
      if (++in == 2) {
         send(s, G7_DATA, pkt, 9 * in);
         in = 0;
      }
   }
   if (in)
      send(s, G7_DATA, pkt, 9 * in);
   s->st.records += sent;
   say(s, "backfill [%u..%u]: %d record(s)", from, to, sent);
}

/* 0x32: calibration bounds (read by notify_stream). A sensor in its active
 * state accepts a calibration. */
static void cmd_cal_bounds(struct g7 *s, long now)
{
   uint8_t m[15] = {0x32};
   put16(m + 7, s->last_bg);
   put32(m + 9, s->last_cal);
   m[13] = 0;
   m[14] = state_at((uint32_t)(now - s->p.start)) == G7_ST_ACTIVE;
   send(s, G7_CTRL, m, (int)sizeof m);
}

/* 0x34 mg/dL time: a calibration; 0 in the reply is accepted. */
static void cmd_calibrate(struct g7 *s, const uint8_t *d, int n, long now)
{
   if (n < 7)
      return;
   int ok = state_at((uint32_t)(now - s->p.start)) == G7_ST_ACTIVE;
   if (ok) {
      s->last_bg  = (uint16_t)(d[1] | d[2] << 8U);
      s->last_cal = get32(d + 3);
   }
   say(s, "calibrate %u mg/dL: %s", (unsigned)(d[1] | d[2] << 8U),
       ok ? "accepted" : "refused");
   uint8_t m[2] = {0x34, ok ? 0 : 1};
   send(s, G7_CTRL, m, 2);
}

static void on_ctrl(struct g7 *s, const uint8_t *d, int n, long now)
{
   if (s->phase != G7_P_AUTHED) {
      say(s, "ctrl %02x before authentication: ignored", d[0]);
      return;
   }
   switch (d[0]) {
      case 0x4e: cmd_egv(s, now); break;
      case 0x59: cmd_backfill(s, d, n, now); break;
      case 0x32: cmd_cal_bounds(s, now); break;
      case 0x34: cmd_calibrate(s, d, n, now); break;
      default: say(s, "ctrl %02x: not a command this sensor knows", d[0]);
   }
}

/* ---- pairing and authentication ---- */

/* 0a k: the phone asks for round k (request_round). Each of our rounds goes
 * out once the phone's previous round has been accepted. */
static void on_round_request(struct g7 *s, int k)
{
   uint8_t pkt[160];
   int ok = 0;
   if (k == 0) {
      if (s->jp)
         jpake_free(s->jp);
      s->jp = jpake_new((const uint8_t *)s->p.code, strlen(s->p.code), 0);
      if (!s->jp) {
         fail(s, "J-PAKE context");
         return;
      }
      s->phase = G7_P_ROUNDS;
      ok       = jpake_round1(s->jp, pkt);
   } else if (s->phase == G7_P_ROUNDS && s->round == k - 1 && s->rx_want == 0) {
      ok = k == 1 ? jpake_round2(s->jp, pkt) : jpake_round3(s->jp, pkt);
   } else {
      fail(s, "round requested out of order");
      return;
   }
   if (!ok) {
      fail(s, "J-PAKE round build");
      return;
   }
   s->round = k;
   expect_rx(s, 160);
   say(s, "round %d sent", k + 1);
   send_chunked(s, pkt, 160);
}

/* The phone's round, all 160 bytes of it (send_our_round). */
static void on_peer_round(struct g7 *s)
{
   int ok = s->round == 0   ? jpake_peer_round1(s->jp, s->rx)
            : s->round == 1 ? jpake_peer_round2(s->jp, s->rx)
                            : jpake_peer_round3(s->jp, s->rx);
   expect_rx(s, 0);
   if (!ok) {
      fail(s, "the phone's round proof does not verify");
      return;
   }
   say(s, "phone round %d verified", s->round + 1);
}

/* 02 token 02: AuthRequest (send_authrequest). After a pairing this is
 * where the key is derived. A sensor that holds no key answers with one the
 * phone cannot match, and the phone discards its own. */
static void on_auth_request(struct g7 *s, const uint8_t *d, int n)
{
   if (n < 10)
      return;
   if (s->phase == G7_P_ROUNDS) {
      if (s->round != 2 || s->rx_want != 0 ||
          !jpake_shared_key(s->jp, s->p.key)) {
         fail(s, "AuthRequest before the pairing finished");
         return;
      }
      s->p.have_key = 1;
      s->p.bonded   = 0;
      s->dirty      = 1;
      s->st.pairings++;
      say(s, "paired: key derived");
   }
   uint8_t key[16];
   if (s->p.have_key)
      memcpy(key, s->p.key, 16);
   else if (!rand_bytes(key, 16))
      return;
   memcpy(s->token, d + 1, 8);
   if (!rand_bytes(s->chal, 8))
      return;
   uint8_t m[17];
   m[0] = 0x03;
   dexcom_dex8(key, s->token, m + 1);
   memcpy(m + 9, s->chal, 8);
   s->phase = G7_P_CHAL;
   send(s, G7_AUTH, m, 17);
}

/* 04 hash: ChallengeReply (notify_auth). Proves the phone holds our key. */
static void on_challenge_reply(struct g7 *s, const uint8_t *d, int n)
{
   if (n < 9 || s->phase != G7_P_CHAL)
      return;
   uint8_t want[8];
   int match = s->p.have_key && dexcom_dex8(s->p.key, s->chal, want) &&
               memcmp(want, d + 1, 8) == 0;
   if (!match) {
      uint8_t m[3] = {0x05, 0x00, 0x02};
      send(s, G7_AUTH, m, 3);
      fail(s, "challenge reply does not match the key");
      return;
   }
   s->phase = G7_P_AUTHED;
   s->st.auths++;
   say(s, "authenticated (%s)", s->p.bonded ? "bonded" : "not bonded");
   uint8_t m[3] = {0x05, 0x01, (uint8_t)(s->p.bonded ? 1 : 2)};
   send(s, G7_AUTH, m, 3);
}

/* 0b idx len: the phone announces certificate idx (enter_cert). The sensor
 * answers with its own announcement and certificate, then takes the
 * phone's. */
static void on_cert_announce(struct g7 *s, const uint8_t *d, int n)
{
   if (n < 6 || (s->phase != G7_P_AUTHED && s->phase != G7_P_CERT))
      return;
   s->cert_idx  = d[1];
   int theirs   = (int)get32(d + 2);
   int ours     = s->cert_idx == 0 ? CERT0_LEN : CERT1_LEN;
   uint8_t m[7] = {0x0b, d[1], 0x00};
   put32(m + 3, (uint32_t)ours);
   send(s, G7_AUTH, m, 7);
   uint8_t cert[CERT0_LEN > CERT1_LEN ? CERT0_LEN : CERT1_LEN];
   memset(cert, 0xa5, sizeof cert);
   snprintf((char *)cert, sizeof cert, "pancra fake G7 certificate %d",
            s->cert_idx);
   send_chunked(s, cert, ours);
   s->phase = G7_P_CERT;
   expect_rx(s, theirs > (int)sizeof s->rx ? (int)sizeof s->rx : theirs);
   say(s, "certificate %d exchanged (ours %d, theirs %d)", s->cert_idx, ours,
       theirs);
}

/* 0c random16: the phone's key challenge (enter_keychal). Our signature
 * goes back on ROUND, then our own challenge for the phone to sign. */
static void on_key_challenge(struct g7 *s, int n)
{
   if (n < 17 || s->phase != G7_P_CERT)
      return;
   uint8_t sig[64];
   s->keychal[0] = 0x0c;
   s->keychal[1] = 0x00;
   if (!rand_bytes(sig, sizeof sig) || !rand_bytes(s->keychal + 2, 16))
      return;
   send_chunked(s, sig, 64);
   s->phase = G7_P_KEYSIG;
   expect_rx(s, 64);
   send(s, G7_AUTH, s->keychal, 18);
}

/* 0d: the phone's signature is complete (driver_on_written, P_KEYCHAL). */
static void on_key_done(struct g7 *s)
{
   if (s->phase != G7_P_KEYSIG)
      return;
   if (s->rx_want != 0 ||
       !dexcom_verify_challenge(s->keychal, sizeof s->keychal, s->rx)) {
      fail(s, "the phone's key-challenge signature does not verify");
      return;
   }
   s->p.bonded = 1;
   s->dirty    = 1;
   s->st.bonds++;
   s->phase = G7_P_AUTHED;
   say(s, "bonded");
   uint8_t m[3] = {0x0d, 0x00, 0x02};
   send(s, G7_AUTH, m, 3);
}

static void on_auth(struct g7 *s, const uint8_t *d, int n)
{
   switch (d[0]) {
      case 0x0a:
         if (n >= 2)
            on_round_request(s, d[1]);
         break;
      case 0x02: on_auth_request(s, d, n); break;
      case 0x04: on_challenge_reply(s, d, n); break;
      case 0x0b: on_cert_announce(s, d, n); break;
      case 0x0c: on_key_challenge(s, n); break;
      case 0x0d: on_key_done(s); break;
      case 0x06: break; /* 06 1e, "time extended": nothing to answer */
      default: say(s, "auth %02x: not a message this sensor knows", d[0]);
   }
}

static void on_round_data(struct g7 *s, const uint8_t *d, int n)
{
   if (s->rx_want <= 0)
      return;
   int take = n < s->rx_want - s->rx_len ? n : s->rx_want - s->rx_len;
   memcpy(s->rx + s->rx_len, d, (size_t)take);
   s->rx_len += take;
   if (s->rx_len < s->rx_want)
      return;
   if (s->phase == G7_P_ROUNDS)
      on_peer_round(s);
   else
      s->rx_want = 0; /* a certificate or signature, complete */
}

void g7_write(struct g7 *s, enum g7_chr c, const uint8_t *d, int n, long now)
{
   if (n < 1 || s->phase == G7_P_FAILED)
      return;
   switch (c) {
      case G7_AUTH: on_auth(s, d, n); break;
      case G7_ROUND: on_round_data(s, d, n); break;
      case G7_CTRL: on_ctrl(s, d, n, now); break;
      case G7_DATA:
      case G7_NCHR: break;
   }
}

/* ---- persistence ---- */

int g7_save(struct g7 *s, const char *path)
{
   char tmp[512];
   snprintf(tmp, sizeof tmp, "%s.new", path);
   FILE *f = fopen(tmp, "w");
   if (!f)
      return -1;
   fprintf(f, "code %s\nstart %ld\nbonded %d\nkey ", s->p.code, s->p.start,
           s->p.bonded);
   if (s->p.have_key)
      for (int i = 0; i < 16; i++)
         fprintf(f, "%02x", s->p.key[i]);
   else
      fputc('-', f);
   fputc('\n', f);
   if (fclose(f) != 0 || rename(tmp, path) != 0)
      return -1;
   s->dirty = 0;
   return 0;
}

int g7_load(struct g7 *s, const char *path)
{
   FILE *f = fopen(path, "r");
   if (!f)
      return -1;
   char k[16], v[64];
   struct g7_persist p = s->p;
   p.have_key          = 0;
   while (fscanf(f, "%15s %63s", k, v) == 2) {
      if (!strcmp(k, "code") && strlen(v) <= G7_CODE_MAX)
         memcpy(p.code, v, strlen(v) + 1);
      else if (!strcmp(k, "start"))
         p.start = strtol(v, NULL, 10);
      else if (!strcmp(k, "bonded"))
         p.bonded = v[0] == '1';
      else if (!strcmp(k, "key") && strlen(v) == 32) {
         for (int i = 0; i < 16; i++) {
            unsigned b = 0;
            sscanf(v + 2 * i, "%2x", &b);
            p.key[i] = (uint8_t)b;
         }
         p.have_key = 1;
      }
   }
   fclose(f);
   s->p     = p;
   s->dirty = 0;
   return 0;
}
