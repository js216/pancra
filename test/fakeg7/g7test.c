// SPDX-License-Identifier: GPL-3.0
// g7test.c --- Pancra's own Dexcom driver against the fake G7, in-process
// Copyright 2026 Jakob Kastelic

/* The phone half here is not a model of the phone: it is app/dexproto.c and
 * app/dexlink.c, compiled for the host, with the transport hooks they call
 * (drv_*) answered by a queue that stands in for GATT. Every write the
 * driver makes is acknowledged, every notification the fake sends is
 * delivered, one event at a time and in order, as Android delivers them.
 * The clock is the test's own, so days of session pass instantly.
 *
 * What passing means: the fake and the shipping driver agree on every
 * message of a pairing, a bonded reconnect, the stream, a backfill and a
 * calibration, and they fail the same way a real sensor and the driver do
 * on a wrong code, a key the sensor no longer holds, and an ended session. */

#include "g7.h"
#include "clock.h"
#include "dexdata.h"
#include "dexdriver.h"
#include "dexport.h"
#include "log.h"   /* __android_log_print, answered below */
#include "otble.h" /* ot_init, answered below */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAC  "F8:59:71:C7:50:EB"
#define LINK 0

static int g_fail;
static int g_verbose;

#define CHECK(c)                                                               \
   do {                                                                        \
      if (!(c)) {                                                              \
         printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                   \
         g_fail++;                                                             \
      }                                                                        \
   } while (0)

/* ---- the clock the driver reads ---- */

static int64_t g_now  = 1800000000; /* wall clock */
static int64_t g_mono = 1000;       /* monotonic */

static void advance(int64_t s)
{
   g_now += s;
   g_mono += s;
}

int64_t mono_s(void)
{
   return g_mono;
}

int64_t realtime_s(void)
{
   return g_now;
}

enum mono_get mono_try(int64_t *out)
{
   *out = g_mono;
   return MONO_GET_OK;
}

/* ---- the radio: one sensor, one link ---- */

static struct g7 g_s;

enum ev_type { EV_CONNECTED, EV_WRITTEN, EV_NOTIFY, EV_DISCONNECTED };

struct ev {
   enum ev_type type;
   const char *uuid;
   uint8_t d[200];
   int n;
};
static struct ev g_q[4096];
static int g_qh, g_qt;

static void push(enum ev_type t, const char *uuid, const uint8_t *d, int n)
{
   if (g_qt == (int)(sizeof g_q / sizeof g_q[0])) {
      printf("FAIL event queue overflow\n");
      exit(1);
   }
   struct ev *e = &g_q[g_qt++];
   e->type      = t;
   e->uuid      = uuid;
   e->n         = n > (int)sizeof e->d ? (int)sizeof e->d : n;
   if (d)
      memcpy(e->d, d, (size_t)e->n);
}

static const char *const uuid_of[G7_NCHR] = {U_CTRL, U_AUTH, U_DATA, U_ROUND};

static int chr_of(const char *uuid)
{
   for (int i = 0; i < G7_NCHR; i++)
      if (!strcmp(uuid, uuid_of[i]))
         return i;
   return -1;
}

static void sensor_emit(void *ctx, enum g7_chr c, const uint8_t *d, int n)
{
   (void)ctx;
   push(EV_NOTIFY, uuid_of[c], d, n);
}

static void sensor_log(void *ctx, const char *msg)
{
   (void)ctx;
   if (g_verbose)
      printf("  sensor: %s\n", msg);
}

/* Deliver everything queued, as the binder threads would. */
static void pump(void)
{
   while (g_qh < g_qt) {
      struct ev e = g_q[g_qh++];
      switch (e.type) {
         case EV_CONNECTED: driver_on_connected(LINK); break;
         case EV_WRITTEN: driver_on_written(LINK, e.uuid, 0); break;
         case EV_NOTIFY: driver_on_notify(LINK, e.uuid, e.d, e.n); break;
         case EV_DISCONNECTED: driver_on_disconnected(LINK, 19); break;
      }
   }
   g_qh = g_qt = 0;
}

static void hang_up(void)
{
   g7_disconnect(&g_s);
   push(EV_DISCONNECTED, NULL, NULL, 0);
   pump();
}

/* ---- the transport hooks ---- */

void drv_connect(int link, const char *mac)
{
   (void)link;
   (void)mac;
   g7_connect(&g_s);
   push(EV_CONNECTED, NULL, NULL, 0);
}

void drv_subscribe(int link, const char *uuid, int indicate)
{
   (void)link;
   (void)indicate;
   push(EV_WRITTEN, uuid, NULL, 0);
}

void drv_write(int link, const char *uuid, const uint8_t *data, int n,
               int no_resp)
{
   (void)link;
   (void)no_resp;
   push(EV_WRITTEN, uuid, NULL, 0);
   int c = chr_of(uuid);
   if (c >= 0)
      g7_write(&g_s, (enum g7_chr)c, data, n, (long)g_now);
}

static char g_status[40];

void drv_status(const char *s)
{
   snprintf(g_status, sizeof g_status, "%s", s);
   if (g_verbose)
      printf("  phone status: %s\n", s);
}

/* What the driver handed the app. */
static int g_live_n, g_live_mg, g_live_trend, g_live_age;
static uint32_t g_live_clock;
static int g_back_n;
static int g_back_mg[400], g_back_age[400];
static int g_cal_result = -2;

int drv_glucose(int link, int mg_dl, int trend, int age_s, uint32_t clock)
{
   (void)link;
   g_live_n++;
   g_live_clock = clock;
   g_live_mg    = mg_dl;
   g_live_trend = trend;
   g_live_age   = age_s;
   return 1;
}

int drv_backfill(int link, int mg_dl, int trend, int age_s)
{
   (void)link;
   (void)trend;
   if (g_back_n < 400) {
      g_back_mg[g_back_n]  = mg_dl;
      g_back_age[g_back_n] = age_s;
      g_back_n++;
   }
   return 1;
}

void drv_cal_result(int link, int result, int sensor_id, int mg_dl,
                    unsigned gen)
{
   (void)link;
   (void)sensor_id;
   (void)mg_dl;
   (void)gen;
   g_cal_result = result;
}

/* The phone's saved key, address and code. */
static uint8_t g_key[16];
static int g_have_key;
static int g_key_clears;
static char g_mac[24], g_code_mac[24], g_code[12];

int drv_key_load(int link, uint8_t key[16])
{
   (void)link;
   if (g_have_key)
      memcpy(key, g_key, 16);
   return g_have_key;
}

int drv_key_save(int link, const uint8_t key[16])
{
   (void)link;
   memcpy(g_key, key, 16);
   g_have_key = 1;
   return 0;
}

int drv_key_clear(int link)
{
   (void)link;
   g_have_key = 0;
   g_key_clears++;
   return 0;
}

int drv_mac_load(int link, char *mac, int n)
{
   (void)link;
   snprintf(mac, (size_t)n, "%s", g_mac);
   return g_mac[0] != 0;
}

int drv_mac_save(int link, const char *mac)
{
   (void)link;
   snprintf(g_mac, sizeof g_mac, "%s", mac);
   return 0;
}

int drv_mac_clear(int link)
{
   (void)link;
   g_mac[0] = 0;
   return 0;
}

int drv_code_save(int link, const char *mac, const char *code)
{
   (void)link;
   snprintf(g_code_mac, sizeof g_code_mac, "%s", mac);
   snprintf(g_code, sizeof g_code, "%s", code);
   return 0;
}

int drv_code_load(int link, const char *mac, char *code, int n)
{
   (void)link;
   if (strcmp(mac, g_code_mac) != 0 || !g_code[0])
      return 0;
   snprintf(code, (size_t)n, "%s", g_code);
   return 1;
}

int drv_code_owner(int link, char *mac, int n)
{
   (void)link;
   snprintf(mac, (size_t)n, "%s", g_code_mac);
   return g_code_mac[0] != 0;
}

int drv_code_clear(int link)
{
   (void)link;
   g_code_mac[0] = 0;
   g_code[0]     = 0;
   return 0;
}

/* ---- what the driver's other neighbours provide in the app ---- */

int __android_log_print(int prio, const char *tag, const char *fmt, ...)
{
   (void)prio;
   (void)tag;
   if (!g_verbose)
      return 0;
   va_list ap;
   va_start(ap, fmt);
   printf("  phone: ");
   vprintf(fmt, ap);
   putchar('\n');
   va_end(ap);
   return 0;
}

void ot_init(int last)
{
   (void)last;
}

/* ---- scenarios ---- */

/* A connection from dial to the stream, as the driver runs it. */
static void connect_and_stream(const char *code)
{
   driver_start(LINK, MAC, code);
   pump();
}

static void test_pair_then_reconnect(void)
{
   printf("pairing, then a bonded reconnect\n");
   long start = (long)g_now - 2L * 86400 - 37; /* mid-period: age 37 s */
   g7_init(&g_s, "1234", start, sensor_emit, NULL);
   g_s.log = sensor_log;

   connect_and_stream("1234");
   CHECK(g_s.st.pairings == 1);
   CHECK(g_s.st.auths == 1);
   CHECK(g_s.st.bonds == 1);
   CHECK(g_s.st.egvs == 1);
   CHECK(g_have_key && memcmp(g_key, g_s.p.key, 16) == 0);
   CHECK(!strcmp(g_mac, MAC));

   uint32_t at = 0;
   int mg = 0, trend = 0, state = 0;
   CHECK(g7_reading(&g_s, (long)g_now, &at, &mg, &trend, &state));
   CHECK(state == G7_ST_ACTIVE);
   CHECK(g_live_n == 1 && g_live_mg == mg && g_live_trend == trend);
   CHECK(g_live_age == (int)((long)g_now - start - (long)at));
   CHECK(g_live_clock == (uint32_t)((long)g_now - start));

   /* The stream, kept open: backfill and calibration. */
   g_back_n = 0;
   driver_request_backfill(LINK, 3600);
   pump();
   CHECK(g_back_n >= 11 && g_back_n <= 12);
   for (int i = 0; i < g_back_n; i++) {
      long t = (long)g_now - start - g_back_age[i];
      CHECK(t % G7_PERIOD_S == 0);
      CHECK(g_back_mg[i] == g7_glucose(t / G7_PERIOD_S));
   }
   driver_cal_bounds(LINK);
   pump();
   CHECK(driver_calibrate(LINK, 117, 1, 1) == 1);
   pump();
   CHECK(g_cal_result == 0);
   CHECK(g_s.last_bg == 117);
   hang_up();

   /* Five minutes later: the saved key, no rounds, no certificates. */
   advance(G7_PERIOD_S);
   connect_and_stream("1234");
   CHECK(g_s.st.pairings == 1);
   CHECK(g_s.st.auths == 2);
   CHECK(g_s.st.bonds == 1);
   CHECK(g_s.st.egvs == 2);
   CHECK(g_live_n == 2);
   CHECK(g7_reading(&g_s, (long)g_now, &at, &mg, &trend, &state));
   CHECK(g_live_mg == mg);
   CHECK(!strcmp(g_status, "AUTHENTICATED"));
   hang_up();

   /* The sensor keeps the key but not the bond: the phone authenticates on
    * the key and runs the certificate exchange again before streaming. */
   g_s.p.bonded = 0;
   advance(G7_PERIOD_S);
   connect_and_stream("1234");
   CHECK(g_s.st.pairings == 1);
   CHECK(g_s.st.auths == 3);
   CHECK(g_s.st.bonds == 2);
   CHECK(g_s.p.bonded);
   CHECK(g_live_n == 3);
   hang_up();
}

static void test_wrong_code(void)
{
   printf("a wrong pairing code\n");
   driver_forget(LINK);
   g_have_key = 0;
   g7_init(&g_s, "1234", (long)g_now - 86400, sensor_emit, NULL);
   g_s.log  = sensor_log;
   int live = g_live_n;
   connect_and_stream("9999");
   CHECK(g_s.st.pairings == 1); /* the sensor derived a key: the wrong one */
   CHECK(g_s.st.auths == 0);
   CHECK(g_s.st.egvs == 0);
   CHECK(g_live_n == live);
   CHECK(!g_have_key);
   CHECK(!strcmp(g_status, "CODE REJECTED"));
   hang_up();
}

static void test_sensor_lost_key(void)
{
   printf("the phone holds a key the sensor does not\n");
   driver_forget(LINK);
   g_have_key = 0;
   g7_init(&g_s, "1234", (long)g_now - 86400, sensor_emit, NULL);
   g_s.log = sensor_log;
   connect_and_stream("1234");
   CHECK(g_s.st.bonds == 1);
   hang_up();

   /* The sensor forgets; the phone still has its key. */
   g_s.p.have_key = 0;
   g_s.p.bonded   = 0;
   int clears     = g_key_clears;
   advance(G7_PERIOD_S);
   connect_and_stream("1234");
   CHECK(g_key_clears == clears + 1);
   CHECK(!g_have_key);
   hang_up();

   /* The next connection pairs afresh with the code it still has. */
   advance(G7_PERIOD_S);
   int live = g_live_n;
   connect_and_stream("1234");
   CHECK(g_s.st.pairings == 2);
   CHECK(g_have_key && memcmp(g_key, g_s.p.key, 16) == 0);
   CHECK(g_live_n == live + 1);
   hang_up();
}

static void test_ended_session(void)
{
   printf("an ended session\n");
   driver_forget(LINK);
   g_have_key = 0;
   g7_init(&g_s, "1234", (long)g_now - G7_WEAR_S - G7_GRACE_S - 60, sensor_emit,
           NULL);
   g_s.log  = sensor_log;
   int live = g_live_n;
   connect_and_stream("1234");
   CHECK(g_s.st.egvs == 1);
   CHECK(g_live_n == live); /* the driver ignores an ended session's value */
   hang_up();
}

/* The frames themselves, through Pancra's decoders, across the session. */
static void test_frames(void)
{
   printf("EGV and backfill frames, through dexdata\n");
   long ages[]  = {100, 1000, 5L * 86400, G7_WEAR_S + G7_GRACE_S + 1};
   int states[] = {G7_ST_NOVALUE, G7_ST_WARMUP, G7_ST_ACTIVE, G7_ST_ENDED};
   for (int i = 0; i < 4; i++) {
      g7_init(&g_s, "1234", (long)g_now - ages[i], sensor_emit, NULL);
      g7_connect(&g_s);
      g_s.phase = G7_P_AUTHED; /* the frames, not the authentication */
      uint8_t c = 0x4e;
      g7_write(&g_s, G7_CTRL, &c, 1, (long)g_now);
      CHECK(g_qt == 1);
      struct dex_egv ev;
      CHECK(dexdata_egv(g_q[0].d, (size_t)g_q[0].n, &ev));
      CHECK(ev.clock == (uint32_t)ages[i]);
      CHECK(ev.state == states[i]);
      if (states[i] == G7_ST_NOVALUE) {
         CHECK(ev.glucose == 0x0fff && ev.trend == 127);
      } else {
         long k = ages[i] / G7_PERIOD_S;
         CHECK(ev.glucose == g7_glucose(k));
         CHECK(ev.age == ages[i] - k * G7_PERIOD_S);
         CHECK(ev.sequence == (uint16_t)k);
      }
      g_qh = g_qt = 0;

      uint8_t bf[9] = {0x59, 0, 0, 0, 0, 0xff, 0xff, 0xff, 0x7f};
      g7_write(&g_s, G7_CTRL, bf, 9, (long)g_now);
      long want = ages[i] / G7_PERIOD_S;
      long got = 0, k = 1;
      for (int e = 0; e < g_qt; e++) {
         struct dex_record r[DEX_NOTIFY_RECORDS];
         int nr =
             dexdata_records(g_q[e].d, (size_t)g_q[e].n, r, DEX_NOTIFY_RECORDS);
         for (int j = 0; j < nr; j++, k++, got++) {
            CHECK(r[j].timestamp == (uint32_t)(k * G7_PERIOD_S));
            CHECK(r[j].glucose == g7_glucose(k));
         }
      }
      CHECK(got == want);
      g_qh = g_qt = 0;
   }
}

static void test_persist(void)
{
   printf("state file\n");
   struct g7 a, b;
   g7_init(&a, "4321", 1799000000, sensor_emit, NULL);
   for (int i = 0; i < 16; i++)
      a.p.key[i] = (uint8_t)(i * 17);
   a.p.have_key = 1;
   a.p.bonded   = 1;
   char path[]  = "/tmp/g7test-XXXXXX";
   int fd       = mkstemp(path);
   CHECK(fd >= 0);
   CHECK(g7_save(&a, path) == 0);
   g7_init(&b, "0000", 0, sensor_emit, NULL);
   CHECK(g7_load(&b, path) == 0);
   CHECK(!strcmp(b.p.code, "4321") && b.p.start == 1799000000);
   CHECK(b.p.have_key && b.p.bonded && !memcmp(a.p.key, b.p.key, 16));
   remove(path);
}

int main(int argc, char **argv)
{
   g_verbose = argc > 1 && !strcmp(argv[1], "-v");
   driver_init();
   test_pair_then_reconnect();
   test_wrong_code();
   test_sensor_lost_key();
   test_ended_session();
   test_frames();
   test_persist();
   printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
   return g_fail ? 1 : 0;
}
