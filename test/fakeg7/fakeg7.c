// SPDX-License-Identifier: GPL-3.0
// fakeg7.c --- the fake G7's protocol engine behind a line protocol
// Copyright 2026 Jakob Kastelic

/* fakeg7 STATE [CODE [START]]
 *
 * Runs one fake sensor (g7.c) for fakeg7.py, which owns the Bluetooth side.
 * STATE is the file the sensor persists to; when it does not exist yet a new
 * sensor is made with pairing code CODE (default 1234) and a session that
 * started at wall-clock second START (default now).
 *
 * In, one per line:
 *   connect
 *   disconnect
 *   write ctrl|auth|data|round HEX
 * Out, one per line, flushed:
 *   notify ctrl|auth|data|round HEX   send this, in this order
 *   log TEXT                          what the sensor did
 *   stats pairings=N auths=N bonds=N egvs=N records=N refusals=N
 * The stats line follows every disconnect. */

#include "g7.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *const names[G7_NCHR] = {"ctrl", "auth", "data", "round"};

static void emit(void *ctx, enum g7_chr c, const uint8_t *d, int n)
{
   (void)ctx;
   printf("notify %s ", names[c]);
   for (int i = 0; i < n; i++)
      printf("%02x", d[i]);
   putchar('\n');
   fflush(stdout);
}

static void logline(void *ctx, const char *msg)
{
   (void)ctx;
   printf("log %s\n", msg);
   fflush(stdout);
}

static int chr_of(const char *name)
{
   for (int i = 0; i < G7_NCHR; i++)
      if (!strcmp(name, names[i]))
         return i;
   return -1;
}

static int unhex(const char *h, uint8_t *out, int max)
{
   int n = 0;
   for (; h[0] && h[1] && n < max; h += 2) {
      unsigned v = 0;
      if (sscanf(h, "%2x", &v) != 1)
         break;
      out[n++] = (uint8_t)v;
   }
   return n;
}

int main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: fakeg7 STATE [CODE [START]]\n");
      return 2;
   }
   const char *path = argv[1];
   static struct g7 s;
   g7_init(&s, argc > 2 ? argv[2] : "1234",
           argc > 3 ? strtol(argv[3], NULL, 10) : (long)time(NULL), emit, NULL);
   s.log = logline;
   if (g7_load(&s, path) == 0)
      printf("log loaded %s: code %s, session start %ld, %s, %s\n", path,
             s.p.code, s.p.start, s.p.have_key ? "key held" : "no key",
             s.p.bonded ? "bonded" : "not bonded");
   else if (g7_save(&s, path) != 0) {
      fprintf(stderr, "fakeg7: cannot write %s\n", path);
      return 1;
   }
   fflush(stdout);

   char line[1024];
   while (fgets(line, sizeof line, stdin)) {
      char verb[16] = "", chr[16] = "", hex[900] = "";
      if (sscanf(line, "%15s %15s %899s", verb, chr, hex) < 1)
         continue;
      if (!strcmp(verb, "connect")) {
         g7_connect(&s);
      } else if (!strcmp(verb, "disconnect")) {
         g7_disconnect(&s);
         printf("stats pairings=%d auths=%d bonds=%d egvs=%d records=%d "
                "refusals=%d\n",
                s.st.pairings, s.st.auths, s.st.bonds, s.st.egvs, s.st.records,
                s.st.refusals);
         fflush(stdout);
      } else if (!strcmp(verb, "write")) {
         int c = chr_of(chr);
         uint8_t d[450];
         int n = unhex(hex, d, (int)sizeof d);
         if (c >= 0 && n > 0)
            g7_write(&s, (enum g7_chr)c, d, n, (long)time(NULL));
      }
      if (s.dirty && g7_save(&s, path) != 0)
         logline(NULL, "state not saved");
   }
   return 0;
}
