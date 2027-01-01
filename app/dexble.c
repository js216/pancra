// SPDX-License-Identifier: GPL-3.0
// dexble.c --- BLE transport: JNI glue between Ble.java and the driver
// Copyright 2026 Jakob Kastelic

/* pancra BLE transport: the thin JNI layer between the Ble.java dumb pipe and
 * the transport-agnostic protocol driver (dexproto.c + dexlink.c). It
 * implements the drv_* hooks via Ble's static methods and forwards Ble's
 * callbacks into the driver.
 *
 * All driver work happens synchronously inside a native callback (or the pair
 * kickoff). Each transport call resolves a JNIEnv for ITS OWN thread via
 * any_env(): GATT callbacks arrive on binder threads, and a JNIEnv is only
 * valid on the thread that produced it, so one may never be stashed in a
 * global and reused from another. Driver state is serialised by driver_lock().
 */
#include "alarm.h" /* pancra_alarm_check: a crossing rings on THIS thread */
#include "blejni.h"
#include "bletrans.h"
#include "bondtable.h"
#include "calib.h"  /* calib_cal_result: the sensor's answer to a write */
#include "ct.h"     /* ct_wipe: a refused key must not be left in a buffer */
#include "devtag.h" /* a log may not carry an address; see there */
#include "dexdriver.h"
#include "dexlibc.h"
#include "dexport.h"    /* the host port: what the driver asks of us */
#include "jbridge.h"    /* jb_checked: the one exception verdict this app has */
#include "linkhealth.h" /* pancra_scanwin: the timed scan window */
#include "linkinfo.h"   /* pancra_rssi / pancra_devinfo: the other two hooks */
#include "log.h"        /* LOGI/LOGW: the ONE declaration */
#include "logsload.h"   /* pancra_clock_watch: a set clock re-reads the logs */
#include "meter.h"
#include "reading.h"
#include "remote.h" /* pancra_remote_ok: the push worker's acknowledgement */
#include "shell.h"  /* shell_service_tick: the heartbeat's one entry point */
#include "status.h"
#include "store.h" /* store_note_screen: the screen beside each reading */
#include "syncjni.h"
#include "thread.h" /* the leaf lock over the in-memory codes */
#include "tzoff.h"  /* tz_refresh: Android says the zone changed */
#include "util.h"
#include <jni.h>
#include <jni_md.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h> /* strcmp: whose sensor a saved code is for */
/* NO <stdio.h>: nothing in this file formats a string. An include list is a
 * claim about what a translation unit does, so an entry with no user in the
 * file is a false one. */

static jclass g_ble;
static jobject g_ctx;
static jmethodID m_adapter_on; /* Ble.adapterOn: may be 0, read as "on" */
static jmethodID m_link_up;    /* Ble.linkUp: may be 0, read as "not up" */
static jmethodID m_phone_temp; /* Ble.phoneTemp: may be 0, read as unknown */
static jmethodID m_connect, m_subscribe, m_write, m_readrssi, m_read,
    m_startsvc, m_disconnect, m_createbond, m_bondwatch, m_screenwatch,
    m_clockwatch;
/* The platform adapter's class, borrowed from the bridge that owns it (it is
 * a global ref there, so this one holds nothing of its own). startService is
 * the only method on it this file calls. */
static jclass g_plat;
static char g_keypath[256];
static char g_macpath[256];
static char g_codepath[256];

/* THE CODE FILES, ALSO IN MEMORY, for the device page's CODE row and the
 * advert path's candidate test: both ask on every frame or advert and must
 * not read a file to answer. Kept by the functions that write the files, and
 * filled by dexble_init. A leaf lock: no other lock is taken while it is
 * held. */
static struct {
   char mac[18];
   char code[9];
} g_code_mem[LINK_MAX];
static struct mutex g_code_mem_lk = MUTEX_INIT;

static void code_mem_set(int link, const char *mac, const char *code)
{
   mutex_lock(&g_code_mem_lk);
   str_snapshot(g_code_mem[link].mac, sizeof g_code_mem[link].mac, mac);
   str_snapshot(g_code_mem[link].code, sizeof g_code_mem[link].code, code);
   mutex_unlock(&g_code_mem_lk);
}

/* THE MEMORY COPY IS THE FILE AS IT READS BACK: the address it names, and
 * the code drv_code_load accepts for that address, or none (a refused code
 * leaves "<address>,"). No file, or one that does not begin with an address
 * and a comma, is an empty entry; one that names an address with no usable
 * code keeps the address and no code. */
static void code_mem_fill(int link)
{
   char mac[24];
   char code[12];
   if (!drv_code_owner(link, mac, (int)sizeof mac)) {
      code_mem_set(link, "", "");
      return;
   }
   if (!drv_code_load(link, mac, code, (int)sizeof code))
      code[0] = 0;
   code_mem_set(link, mac, code);
}

/* Per-link key, MAC and code files. Several CGMs can be bonded at once and
 * each holds a different shared key, so each link has its own files. Link 0
 * uses the unsuffixed names, so a single-link install's files are link 0's. */
static const char *link_path(char *out, int cap, const char *base, int link)
{
   int i = 0;
   while (base[i] && i < cap - 4) {
      out[i] = base[i];
      i++;
   }
   if (link != LINK_CGM) {
      out[i++] = '.';
      out[i++] = (char)('0' + (link % 10));
   }
   out[i] = 0;
   return out;
}

static JavaVM *g_vm;       /* for a JNIEnv on any thread */
static jclass g_alarm_cls; /* com.jk.pancra.Alarm */
static jmethodID m_alarm_trigger, m_alarm_silence, m_alarm_beep, m_alarm_chirp,
    m_alarm_nudge, m_alarm_morse, m_alarm_blocked;

/* a JNIEnv valid on the calling thread (main-loop touches and binder callbacks
 * both drive the alarm), attaching if necessary */
static JNIEnv *any_env(void);

/* Public wrapper: main.c needs a thread-correct env for the timezone lookup,
 * which runs on a BLE binder thread during a meter import. */
JNIEnv *dexble_env(void)
{
   return any_env();
}

/* The app Context, as a global ref that outlives the activity.
 *
 * the notification path used g_act->clazz, which is NULL once the
 * activity is destroyed -- so the one glucose display left to the user froze.
 * This ref is created in dexble_register and never released. */
jobject dexble_ctx(void)
{
   return g_ctx;
}

static JNIEnv *any_env(void)
{
   JNIEnv *e = 0;
   if (!g_vm)
      return 0;
   if ((*g_vm)->GetEnv(g_vm, (void **)&e, JNI_VERSION_1_6) == JNI_OK)
      return e;
   if ((*g_vm)->AttachCurrentThread(g_vm, (void **)&e, 0) == 0)
      return e;
   return 0;
}

/* Returns 1 only if Java was actually reached.
 *
 * Returning void makes a failure to reach Alarm.trigger invisible -- and
 * alarm_apply_ex has already committed the level as "announced", so its
 * idempotence check suppresses every later attempt and the hypo stays silent
 * for its whole duration. That is precisely the failure the staged try/catch
 * inside Alarm.java was written to eliminate, reintroduced one layer below
 * where the staging cannot reach it. Reporting failure lets the caller decline
 * to commit, so the level-based design self-corrects on the next tick. */
int dexble_alarm(int kind, int sound, int vibrate)
{ /* kind: 0 low, 1 high, 2 stale */
   JNIEnv *e = any_env();
   if (!e || !g_alarm_cls || !m_alarm_trigger) {
      LOGI("alarm: cannot fire (e=%p cls=%p m=%p)", (void *)e,
           (void *)g_alarm_cls, (void *)m_alarm_trigger);
      return 0;
   }
   LOGI("alarm: fire trigger kind=%d sound=%d vib=%d", kind, sound, vibrate);
   (*e)->CallStaticVoidMethod(e, g_alarm_cls, m_alarm_trigger, g_ctx,
                              (jint)kind, (jboolean)sound, (jboolean)vibrate);
   if ((*e)->ExceptionCheck(e)) {
      LOGI("alarm: java threw");
      (*e)->ExceptionClear(e);
      return 0;
   }
   return 1;
}

/* One short beep (NEW DATAPOINT alert). Best-effort: a missed beep is harmless,
 * unlike the glucose alarm. */
void dexble_beep(void)
{
   JNIEnv *e = any_env();
   if (!e || !g_alarm_cls || !m_alarm_beep) {
      LOGI("beep: not wired (e=%p cls=%p m=%p)", (void *)e, (void *)g_alarm_cls,
           (void *)m_alarm_beep);
      return;
   }
   LOGI("beep: fire");
   (*e)->CallStaticVoidMethod(e, g_alarm_cls, m_alarm_beep, g_ctx);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
}

/* One pitch-bent chirp (NEW DATAPOINT alert in CHIRP mode). `st10` is tenths
 * of a semitone, signed; 0 sounds exactly like the beep. Best-effort, same as
 * dexble_beep. */
void dexble_chirp(int st10)
{
   JNIEnv *e = any_env();
   if (!e || !g_alarm_cls || !m_alarm_chirp) {
      LOGI("chirp: not wired (e=%p cls=%p m=%p)", (void *)e,
           (void *)g_alarm_cls, (void *)m_alarm_chirp);
      return;
   }
   LOGI("chirp: fire st10=%d", st10);
   (*e)->CallStaticVoidMethod(e, g_alarm_cls, m_alarm_chirp, g_ctx, (jint)st10);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
}

/* WHAT THE PHONE IS DOING TO THE ALARM'S SOUND (bletrans.h), asked once a
 * second on the main thread and kept for the frame to read: the question is
 * three binder calls, which a frame on the drawing path should not make. */
static _Atomic int g_alarm_block;

void dexble_alarm_block_poll(void)
{
   JNIEnv *e = any_env();
   if (!e || !g_alarm_cls || !m_alarm_blocked)
      return;
   jint r = (*e)->CallStaticIntMethod(e, g_alarm_cls, m_alarm_blocked, g_ctx);
   if ((*e)->ExceptionCheck(e)) {
      (*e)->ExceptionClear(e);
      return;
   }
   if (r != atomic_load(&g_alarm_block))
      LOGI("alarm sound blocked by the phone: %d", (int)r);
   atomic_store(&g_alarm_block, r > 0 ? (int)r : 0);
}

int dexble_alarm_block(void)
{
   return atomic_load(&g_alarm_block);
}

/* One keyed message (NEW DATAPOINT alert in MORSE mode). `elems` is the
 * element string from morse_encode; Java owns the tempo. Best-effort, same as
 * dexble_beep.
 *
 * NewStringUTF returns NULL with an exception PENDING on OOM, and any further
 * JNI call on this thread would then be illegal -- so the throw is cleared
 * here rather than left for whatever the binder thread does next. */
void dexble_morse(const char *elems)
{
   JNIEnv *e = any_env();
   if (!e || !g_alarm_cls || !m_alarm_morse) {
      LOGI("morse: not wired (e=%p cls=%p m=%p)", (void *)e,
           (void *)g_alarm_cls, (void *)m_alarm_morse);
      return;
   }
   jstring s = (*e)->NewStringUTF(e, elems);
   if (!s) {
      if ((*e)->ExceptionCheck(e))
         (*e)->ExceptionClear(e);
      return;
   }
   LOGI("morse: fire %s", elems);
   (*e)->CallStaticVoidMethod(e, g_alarm_cls, m_alarm_morse, g_ctx, s);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   (*e)->DeleteLocalRef(e, s);
}

/* One NUDGE (a threshold crossing on the wider, one-time band). `kind` is
 * 0 low, 1 high. Best-effort, same as dexble_beep: the nudge is by definition
 * the alert the user is allowed to miss, and it must never be able to throw
 * into the caller, which is the alarm evaluator. */
void dexble_nudge(int kind, int sound, int vibrate)
{
   JNIEnv *e = any_env();
   if (!e || !g_alarm_cls || !m_alarm_nudge) {
      LOGI("nudge: not wired (e=%p cls=%p m=%p)", (void *)e,
           (void *)g_alarm_cls, (void *)m_alarm_nudge);
      return;
   }
   LOGI("nudge: fire kind=%d sound=%d vib=%d", kind, sound, vibrate);
   (*e)->CallStaticVoidMethod(e, g_alarm_cls, m_alarm_nudge, g_ctx, (jint)kind,
                              sound ? JNI_TRUE : JNI_FALSE,
                              vibrate ? JNI_TRUE : JNI_FALSE);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
}

/* Returns 1 only if Java was reached. Symmetric with dexble_alarm, and for the
 * same reason: the callers commit the "silent" state BEFORE calling, so a
 * silent no-op here leaves a looping USAGE_ALARM MediaPlayer running with
 * g_alarm_want == AL_NONE (no later apply issues another silence) and
 * g_alarm_sounding == 0 (every further tap falls through to the UI). That is
 * an alarm that plays until the process dies -- the worst outcome in this
 * file's own risk model. */
int dexble_alarm_silence(void)
{
   JNIEnv *e = any_env();
   if (!e || !g_alarm_cls || !m_alarm_silence)
      return 0;
   (*e)->CallStaticVoidMethod(e, g_alarm_cls, m_alarm_silence, g_ctx);
   if ((*e)->ExceptionCheck(e)) {
      /* Java threw, so the player is still running. Reporting success here
       * contradicted the contract stated above and produced exactly the
       * outcome it names: the caller has already committed the silent state,
       * so g_alarm_want is AL_NONE (no later apply issues another silence)
       * and g_alarm_sounding is 0 (every further tap falls through to the
       * UI), and the tone plays until the process dies. Symmetric with
       * dexble_alarm, which has always got this right. */
      LOGW("alarm: java threw on silence; alarm may still be sounding");
      (*e)->ExceptionClear(e);
      return 0;
   }
   return 1;
}

/* ---- drv_* transport hooks ---- */
void drv_connect(int link, const char *mac)
{
   JNIEnv *e = any_env();
   if (!e)
      return;
   /* NULL means OOM with an exception PENDING; the next JNI call on this thread
    * would then be illegal (VM abort under CheckJNI). subscribe/write guard the
    * same NewStringUTF pattern; connect -- reached on every pair/reconnect --
    * did not. */
   jstring m = (*e)->NewStringUTF(e, mac);
   if (!m) {
      if ((*e)->ExceptionCheck(e))
         (*e)->ExceptionClear(e);
      return;
   }
   jstring err =
       (*e)->CallStaticObjectMethod(e, g_ble, m_connect, g_ctx, m, (jint)link);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(
          e); /* don't leave it pending for the next JNI call */
   (*e)->DeleteLocalRef(e, m);
   if (err) {
      /* GetStringUTFChars can itself return NULL on OOM; s then flows into
       * LOGI("%s") and set_status -> NULL deref. */
      const char *s = (*e)->GetStringUTFChars(e, err, 0);
      if (s) {
         LOGI("connect: %s", s);
         set_status(s);
         (*e)->ReleaseStringUTFChars(e, err, s);
      }
      (*e)->DeleteLocalRef(e, err);
   }
}

/* The bond table lives in bondtable.c.
 *
 * IT IS NOT IN THIS FILE. The bridge is one translation unit holding every
 * native method and a JavaVM, so anything inside it can only be exercised with
 * a JVM under it. The table needs none of that -- a fixed array, a lock, and
 * two functions over strings -- so it lives in bondtable.c, where a plain host
 * build can link it and run a reader and a writer at the lock this comment is
 * about. */

/* A BLUETOOTH ADDRESS IS LOGGED ONLY AS devtag.h's PER-RUN TAG. logcat is
 * readable by anyone holding the phone with adb enabled, and it is exactly
 * what a bug report collects and mails off; even the last two bytes of a MAC
 * single out one device among the handful anybody owns, and they are as
 * stable as the whole address. */

/* THE SCREEN, as Java's receiver sees it: 0 off, 1 on and locked, 2
 * unlocked. Kept for the readings log (store_note_screen) and said in the log,
 * so a gap in the readings can be lined up with the screen going off. */
static void jni_screen(JNIEnv *e, jclass cls, jint state)
{
   (void)e;
   (void)cls;
   store_note_screen((int)state);
   LOGI("screen: %s", state == 0 ? "off" : state == 1 ? "locked" : "unlocked");
}

/* THE WALL CLOCK WAS SET, OR THE ZONE CHANGED: the offset every new row is
 * stamped with is read again now rather than at the next five-minute check,
 * and a clock that moved has the logs re-read against it. */
static void jni_clock(JNIEnv *e, jclass cls)
{
   (void)cls;
   tz_refresh(e);
   pancra_clock_watch();
   shell_ui_dirty();
}

static void jni_bond_state(JNIEnv *e, jobject cls, jstring mac, jint state)
{
   (void)cls;
   if (!mac)
      return;
   const char *m = (*e)->GetStringUTFChars(e, mac, 0);
   if (!m)
      return;
   bond_state_set(m, (int)state);
   char dt[DEVTAG_LEN];
   LOGI("bond: dev %s state=%d", devtag(m, dt), (int)state);
   (*e)->ReleaseStringUTFChars(e, mac, m);
}

int dexble_create_bond(const char *mac)
{
   char dt[DEVTAG_LEN];
   JNIEnv *e = any_env();
   if (!e || !m_createbond || !mac || !mac[0])
      return 0;
   jstring m = (*e)->NewStringUTF(e, mac);
   if (!m) {
      if ((*e)->ExceptionCheck(e))
         (*e)->ExceptionClear(e);
      return 0;
   }
   jstring err = (*e)->CallStaticObjectMethod(e, g_ble, m_createbond, g_ctx, m);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   (*e)->DeleteLocalRef(e, m);
   if (!err) {
      LOGI("createBond dev %s: requested", devtag(mac, dt));
      return 1;
   }
   const char *s = (*e)->GetStringUTFChars(e, err, 0);
   if (s) {
      LOGI("createBond dev %s: %s", devtag(mac, dt), s);
      set_status(s);
      (*e)->ReleaseStringUTFChars(e, err, s);
   }
   (*e)->DeleteLocalRef(e, err);
   return 0;
}

void dexble_subscribe(int link, const char *uuid, int indicate)
{
   JNIEnv *e = any_env();
   if (!e)
      return;
   /* NULL means OOM with an exception PENDING, and any further JNI call on a
    * thread with a pending exception is illegal -- so the failure would not
    * stay contained to this one operation. dexble_write already guards this
    * exact pattern; subscribe and the devinfo reads did not. */
   jstring u = (*e)->NewStringUTF(e, uuid);
   if (!u) {
      if ((*e)->ExceptionCheck(e))
         (*e)->ExceptionClear(e);
      return;
   }
   (*e)->CallStaticVoidMethod(e, g_ble, m_subscribe, (jint)link, u,
                              (jboolean)indicate);
   /* Clear before returning, for the reason dexble_write spells out: this is
    * reached from jni_connected, which goes on to make further JNI calls with
    * the exception still pending (illegal -- CheckJNI aborts) and then returns
    * into onServicesDiscovered, which has no catch of its own. That is an
    * uncaught throw on a Bluetooth binder thread, i.e. the death of the
    * process holding the CGM link and the alarm. */
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   (*e)->DeleteLocalRef(e, u);
}

void dexble_write(int link, const char *uuid, const uint8_t *d, int n,
                  int no_resp)
{
   JNIEnv *e = any_env();
   if (!e)
      return;
   jstring u    = (*e)->NewStringUTF(e, uuid);
   jbyteArray a = (*e)->NewByteArray(e, n);
   /* Both allocations can fail under memory pressure, and SetByteArrayRegion
    * on a NULL array ABORTS the VM rather than throwing. notify_update guards
    * the identical pattern; this path did not. */
   if (!u || !a) {
      (*e)->ExceptionClear(e);
      if (u)
         (*e)->DeleteLocalRef(e, u);
      if (a)
         (*e)->DeleteLocalRef(e, a);
      return;
   }
   (*e)->SetByteArrayRegion(e, a, 0, n, (const jbyte *)d);
   (*e)->CallStaticVoidMethod(e, g_ble, m_write, (jint)link, u, a,
                              (jboolean)no_resp);
   /* Leaving an exception pending makes the NEXT JNI call on this thread
    * illegal; Ble.write's queue/link path is not wrapped in a catch-all. */
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   (*e)->DeleteLocalRef(e, u);
   (*e)->DeleteLocalRef(e, a);
}

/* The Dexcom driver owns LINK_CGM; these keep its existing hook names. */
void drv_subscribe(int link, const char *uuid, int indicate)
{
   dexble_subscribe(link, uuid, indicate);
}

void drv_write(int link, const char *uuid, const uint8_t *d, int n, int no_resp)
{
   dexble_write(link, uuid, d, n, no_resp);
}

/* Drop the link now rather than waiting for the peer to time out. The meter
 * driver needs this: holding a meter connected keeps it awake past its own
 * auto-power-off and burns its coin cell for nothing. */
void dexble_link_close(int link)
{
   JNIEnv *e = any_env();
   if (!e || !m_disconnect)
      return;
   (*e)->CallStaticVoidMethod(e, g_ble, m_disconnect, (jint)link);
   /* Clear rather than leave pending: this runs on a binder thread that will
    * make further JNI calls, and a pending exception makes all of them
    * illegal. */
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
}

void drv_status(const char *s)
{
   set_status(s);
}

static void ble_read_rssi(int link)
{
   JNIEnv *e = any_env();
   if (!e || !m_readrssi)
      return;
   linkinfo_rssi_asked(link);
   (*e)->CallStaticVoidMethod(e, g_ble, m_readrssi,
                              (jint)link); /* result -> onRssi */
   if ((*e)->ExceptionCheck(e)) /* never return to Java with one pending */
      (*e)->ExceptionClear(e);
}

/* One-shot read of the Device Information Service (0x180A) strings the Stelo
 * actually exposes: model 0x2A24, firmware 0x2A26, manufacturer 0x2A29. (It has
 * no 0x2A25 serial / 0x2A28 software characteristic.) Results arrive on onRead.
 */
static void dexble_devinfo_on(int link);

/* Read the Device Information Service on an EXPLICIT LINK. There was a
 * no-argument wrapper beside this that read LINK_CGM, left over from when
 * there was one link -- an ambient version of a link-addressed operation,
 * which is the exact shape the driver boundary was rebuilt to remove: the
 * meter's model and firmware are not the CGM's, and a caller that forgot to
 * say which link recorded one device's strings against another's row, in an
 * append-only file. Nothing called it. */
void dexble_request_devinfo_link(int link)
{
   dexble_devinfo_on(link);
}

static void dexble_devinfo_on(int link)
{
   JNIEnv *e = any_env();
   if (!e || !m_read)
      return;
   static const char *uuids[4] = {
       "00002a24-0000-1000-8000-00805f9b34fb", /* model number   */
       "00002a26-0000-1000-8000-00805f9b34fb", /* firmware rev.  */
       "00002a29-0000-1000-8000-00805f9b34fb", /* manufacturer   */
       "00002a25-0000-1000-8000-00805f9b34fb", /* serial number  */
   };
   for (int i = 0; i < (int)(sizeof uuids / sizeof uuids[0]); i++) {
      jstring u = (*e)->NewStringUTF(e, uuids[i]);
      if (!u) {
         if ((*e)->ExceptionCheck(e))
            (*e)->ExceptionClear(e);
         return;
      }
      (*e)->CallStaticVoidMethod(e, g_ble, m_read, (jint)link,
                                 u); /* result -> onRead */
      /* Per iteration: a pending exception makes the NEXT NewStringUTF
       * illegal, so this cannot wait until the loop ends. */
      if ((*e)->ExceptionCheck(e))
         (*e)->ExceptionClear(e);
      (*e)->DeleteLocalRef(e, u);
   }
}

/* THE ANSWER IS PASSED STRAIGHT BACK, not summarised here. Whether a reading
 * was kept is a fact only the history knows, and the driver is the only
 * caller that needs it -- see drv_glucose in dexdriver.h for what it does
 * with it. */
int drv_glucose(int link, int mg, int trend, int age, uint32_t clock)
{
   return pancra_glucose(link, mg, trend, age, (long)clock);
}

void drv_cal_result(int link, int result, int sensor_id, int mg_dl,
                    unsigned gen)
{
   (void)link; /* the queue is keyed by SENSOR id, not by link */
   /* The token is passed straight through: the driver kept it only so this
    * answer could name the write it belongs to, and the queue -- which is the
    * only thing that knows what is queued now -- decides whether it matches. */
   calib_cal_result(result, sensor_id, mg_dl, gen);
}

int drv_backfill(int link, int mg, int trend, int age)
{
   return pancra_backfill(link, mg, trend, age);
}

/* ---- READING A SAVED CREDENTIAL, EXACTLY -----------------------------
 *
 * The two files below decide whether this phone reconnects to a sensor
 * without pairing again, and both are read at startup from storage that can
 * fail in ordinary ways: a torn write from a power cut mid-save, a card that
 * returns short reads, a file somebody edited. A loader that takes what it
 * gets is worse than one that refuses, because what follows a WRONG key or a
 * WRONG address is not an error message -- it is an app that fails to
 * authenticate, or bonds to somebody else's Dexcom, with nothing on screen
 * saying which.
 *
 * SO THE RULE IS: exactly the expected bytes, and nothing after them.
 *
 * `read` MAY RETURN LESS THAN ASKED for reasons that are not failures -- a
 * signal (EINTR), a slow device -- so one read is not a length check. This
 * loops until the buffer is full, the file ends, or the read fails, which is
 * what makes "the file is exactly N bytes" a statement rather than a guess.
 * Returns the count, or -1. */
static long read_full(int fd, void *buf, long want)
{
   unsigned char *p = buf;
   long got         = 0;
   while (got < want) {
      long r = read(fd, p + got, (unsigned long)(want - got));
      if (r > 0) {
         got += r;
         continue;
      }
      if (r == 0)
         break; /* end of file: the caller decides whether that is short */
      if (errno == EINTR)
         continue; /* not a failure, and not a short file either */
      return -1;
   }
   return got;
}

/* 1 when `key` holds the saved session key, 0 when it does not -- and on 0
 * the buffer is CLEARED rather than left holding whatever was read. A caller
 * that ignored the answer would otherwise authenticate with a prefix of a
 * key, or with the previous link's, and be refused by the sensor with no
 * explanation available to anybody. */
int drv_key_load(int link, uint8_t key[16])
{
   char pth[264];
   int fd = open(link_path(pth, sizeof pth, g_keypath, link), O_RDONLY);
   if (fd < 0)
      return 0;
   uint8_t buf[17]; /* 16 + one byte to prove there is no seventeenth */
   long r = read_full(fd, buf, (long)sizeof buf);
   close(fd);
   /* EXACTLY SIXTEEN. Fewer is a truncated save; more is not this file's
    * format, and a key file that has grown is a file this app did not write.
    * Either way the pairing has to be done again -- which is visible, unlike
    * a key that is silently half right. */
   if (r != 16) {
      if (r > 16)
         LOGW("link %d: saved key is longer than a key -- ignoring it", link);
      else if (r >= 0)
         LOGW("link %d: saved key is %ld bytes, not 16 -- ignoring it", link,
              r);
      ct_wipe(buf, sizeof buf);
      ct_wipe(key, 16);
      return 0;
   }
   for (int i = 0; i < 16; i++)
      key[i] = buf[i];
   ct_wipe(buf, sizeof buf);
   return 1;
}

int drv_key_save(int link, const uint8_t key[16])
{
   char pth[264];
   link_path(pth, sizeof pth, g_keypath, link);
   if (atomic_replace(pth, key, 16) == REPLACE_FAILED) {
      /* NO PATH. It is the app's private data directory, which is a
       * filesystem layout detail the reader cannot act on and logcat has no
       * business publishing; the link number already names the file. */
      LOGW("link %d: session key NOT SAVED", link);
      return -1;
   }
   return 0;
}

/* ---- FORGETTING A CREDENTIAL IS A DURABLE ACT --------------
 *
 * These were `unlink(...)` with the result thrown away, under a caller that
 * then wiped memory and logged "key/bond dropped". Two different lies were
 * possible:
 *
 *   - the unlink FAILED (a read-only data directory, an I/O error) and the
 *     file survived. Memory said unpaired, the screen said unpaired, and the
 *     next launch loaded the key back off the disk and reconnected to a
 *     sensor the user had told the app to forget.
 *   - the unlink SUCCEEDED but nothing fsynced the directory, so a power cut
 *     in the next few seconds left the entry there. Same outcome, rarer.
 *
 * ENOENT IS NOT A FAILURE and is the ordinary case: forgetting a sensor that
 * never paired, or forgetting twice. It is reported as success, because the
 * file is gone, which is what was asked.
 *
 * THE DIRECTORY IS SYNCED, for the same reason atomic_replace does it: on
 * these filesystems the unlink is a directory operation, and a directory
 * entry is not durable until the directory is. A clear whose unlink fails is
 * REPORTED as a failure rather than assumed to have worked.
 *
 * 0 = the credential is gone and the disk agrees; -1 = it may still be there.
 */
static int credential_clear(const char *path)
{
   if (unlink(path) != 0 && errno != ENOENT)
      return -1;
   /* A directory that cannot be synced leaves the removal in doubt, and "in
    * doubt" is a failure here: the caller is about to tell the user the
    * sensor is forgotten. */
   return fsync_dir_of(path) == 0 ? 0 : -1;
}

int drv_key_clear(int link)
{
   char pth[264];
   if (credential_clear(link_path(pth, sizeof pth, g_keypath, link)) != 0) {
      LOGW("link %d: session key NOT CLEARED", link); /* no path: see above */
      return -1;
   }
   return 0;
} /* stale key: force a fresh pairing */

/* Persist the bonded sensor's MAC next to the key, so after a restart we
 * reconnect ONLY to that exact sensor (never grab another Dexcom in range). */
/* A CANONICAL BLUETOOTH ADDRESS, and nothing else: six pairs of upper-case
 * hex separated by colons, seventeen characters exactly. It is what Android
 * hands us and what every comparison in this app is against, so a file
 * holding anything else -- lower case, a trailing newline, a truncated pair
 * -- is a file that will never match the device it names, and the sensor
 * would appear to be gone for ever with nothing to say why. */
static int mac_text_ok(const char *s, long n)
{
   if (n != 17)
      return 0;
   for (int i = 0; i < 17; i++) {
      char c = s[i];
      if ((i % 3) == 2) {
         if (c != ':')
            return 0;
         continue;
      }
      int hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') ||
                (c >= 'a' && c <= 'f');
      if (!hex)
         return 0;
   }
   return 1;
}

/* 1 when `mac` holds the saved address. On 0 the buffer is emptied: a caller
 * that went on to use it would reconnect to a partial address, which either
 * matches nothing or -- worse -- is a prefix another device shares. */
int drv_mac_load(int link, char *mac, int n)
{
   char pth[264];
   if (n < 18)
      return 0; /* cannot hold an address and its terminator */
   int fd = open(link_path(pth, sizeof pth, g_macpath, link), O_RDONLY);
   if (fd < 0)
      return 0;
   char buf[19]; /* 17 + one byte to prove there is no eighteenth, + NUL */
   long r = read_full(fd, buf, 18);
   close(fd);
   if (!mac_text_ok(buf, r)) {
      LOGW("link %d: saved address is not one -- ignoring it", link);
      mac[0] = 0;
      return 0;
   }
   for (int i = 0; i < 17; i++)
      mac[i] = buf[i];
   mac[17] = 0;
   return 1;
}

int drv_mac_save(int link, const char *mac)
{
   char pth[264];
   link_path(pth, sizeof pth, g_macpath, link);
   int len = 0;
   while (mac[len])
      len++;
   if (atomic_replace(pth, mac, len) == REPLACE_FAILED) {
      LOGW("link %d: sensor address NOT SAVED", link); /* no path: see above */
      return -1;
   }
   return 0;
}

/* THE CODE THIS LINK'S SENSOR WAS PAIRED WITH, beside its key and address,
 * stored WITH THAT SENSOR'S ADDRESS: "<address>,<code>". The settings hold
 * only the code typed last, which belongs to whichever sensor was added last;
 * a sensor that has to run the J-PAKE again -- its key lost, or a pairing cut
 * short by a restart -- needs its own. Links without an address are handed out
 * by rank, so the file is only ever answered for the address it names. */
int drv_code_save(int link, const char *mac, const char *code)
{
   char pth[264];
   char b[32];
   int k = 0;
   for (int i = 0; mac[i] && k < 17; i++)
      b[k++] = mac[i];
   b[k++] = ',';
   for (int i = 0; code[i] && k < (int)sizeof b; i++)
      b[k++] = code[i];
   link_path(pth, sizeof pth, g_codepath, link);
   if (atomic_replace(pth, b, k) == REPLACE_FAILED) {
      LOGW("link %d: pairing code NOT SAVED", link);
      return -1;
   }
   code_mem_fill(link);
   return 0;
}

int drv_code_load(int link, const char *mac, char *code, int n)
{
   char pth[264];
   if (n < 2 || !mac)
      return 0;
   code[0] = 0;
   int fd  = open(link_path(pth, sizeof pth, g_codepath, link), O_RDONLY);
   if (fd < 0)
      return 0;
   char buf[27]; /* an address, a comma, eight digits, and one to refuse */
   long r = read_full(fd, buf, (long)sizeof buf);
   close(fd);
   /* AN ADDRESS, A COMMA AND FOUR TO EIGHT DIGITS, or there is no code to
    * give: a refused code is saved as "<address>," with none, anything else
    * is not a file this app wrote, and a wrong code costs one of the
    * sensor's attempts. */
   long nd = r - 18;
   if (nd < 4 || nd > 8 || nd >= n || !mac_text_ok(buf, 17) || buf[17] != ',')
      return 0;
   for (int i = 0; i < 17; i++)
      if (buf[i] != mac[i])
         return 0; /* another sensor's code */
   for (long i = 0; i < nd; i++)
      if (buf[18 + i] < '0' || buf[18 + i] > '9')
         return 0;
   for (long i = 0; i < nd; i++)
      code[i] = buf[18 + i];
   code[nd] = 0;
   return 1;
}

int drv_code_owner(int link, char *mac, int n)
{
   char pth[264];
   if (n < 18)
      return 0;
   mac[0] = 0;
   int fd = open(link_path(pth, sizeof pth, g_codepath, link), O_RDONLY);
   if (fd < 0)
      return 0;
   char buf[18];
   long r = read_full(fd, buf, (long)sizeof buf);
   close(fd);
   if (r != 18 || !mac_text_ok(buf, 17) || buf[17] != ',')
      return 0;
   for (int i = 0; i < 17; i++)
      mac[i] = buf[i];
   mac[17] = 0;
   return 1;
}

int drv_code_clear(int link)
{
   char pth[264];
   const int rc =
       credential_clear(link_path(pth, sizeof pth, g_codepath, link));
   /* From the file either way: a clear can remove it and still report a
    * failure (the directory sync), and memory must say what the disk says. */
   code_mem_fill(link);
   if (rc != 0) {
      LOGW("link %d: pairing code NOT CLEARED", link);
      return -1;
   }
   return 0;
}

int drv_mac_clear(int link)
{
   char pth[264];
   if (credential_clear(link_path(pth, sizeof pth, g_macpath, link)) != 0) {
      LOGW("link %d: sensor address NOT CLEARED", link);
      return -1;
   }
   return 0;
}

/* ---- Ble.java callbacks (each stashes its env, then drives the state machine)
 * ---- */
/* Which protocol owns each link. The link id -- not the characteristic -- is
 * the routing key, so two sensors that share a GATT layout (Stelo and G7 do)
 * can be connected at once without their events being confused. */
/* (WHICH LINK CARRIES A METER is not kept here. As a bitmask here AND a table
 * in meter.c it is the same fact in two places, each written under the
 * driver's lock from another module. It is the driver's: see
 * driver_link_set_meter, and driver_route_* for the callbacks that read it.)
 */
static void jni_connected(JNIEnv *e, jclass c, jint link)
{
   (void)c;
   /* THE ROUTING IS THE DRIVER'S. Reading the meter bit here and branching
    * means holding the driver's lock across both halves -- the decision and
    * the dispatch have to be one critical section -- and doing that from the
    * transport is reaching for another module's lock. So: one call, and what
    * is left for this side is whatever reaches Java, which must happen with
    * that lock released. */
   enum driver_after after = driver_route_connected(link);
   if (after == DRV_AFTER_CLOSE) {
      dexble_link_close(link);
      return;
   }
   if (after == DRV_AFTER_RSSI_METER) {
      /* Read THIS link explicitly: ble_read_rssi targets the CGM link, which
       * is not the meter here. The result returns via onRssi -> jni_rssi ->
       * pancra_meter_rssi. */
      if (e && m_readrssi) {
         (*e)->CallStaticVoidMethod(e, g_ble, m_readrssi, link);
         if ((*e)->ExceptionCheck(e)) /* we return into Java from here */
            (*e)->ExceptionClear(e);
      }
   } else if (after == DRV_AFTER_RSSI) {
      ble_read_rssi(link);
   }
}

static void jni_disconnected(JNIEnv *e, jclass c, jint link, jint s)
{
   (void)c;
   (void)e;
   driver_route_disconnected(link, s);
}

static void jni_written(JNIEnv *e, jclass c, jint link, jstring ju, jint s)
{
   (void)c;
   (void)e;
   const char *u = (*e)->GetStringUTFChars(e, ju, 0);
   if (!u) { /* OOM, exception pending -- u would NULL-deref in strcmp */
      (*e)->ExceptionClear(e);
      return;
   }
   /* The meter protocol is request/response and drives itself off
    * notifications, so a write ack needs no action there -- but the TEST and
    * the dispatch must still be one step: a stale read feeds a METER's ack
    * into the Dexcom state machine on a link with no session, or drops a real
    * CGM ack, and the J-PAKE handshake is driven by exactly those acks. */
   driver_route_written(link, u, s);
   (*e)->ReleaseStringUTFChars(e, ju, u);
}

static void jni_notify(JNIEnv *e, jclass c, jint link, jstring ju,
                       jbyteArray jd)
{
   (void)c;
   (void)e;
   const char *u = (*e)->GetStringUTFChars(e, ju, 0);
   /* NULL means OOM with an exception pending. u goes straight into
    * driver_on_notify, whose first act is strcmp(uuid, ...) -- a NULL deref on
    * a BLE thread. jni_on_advert already guards exactly this. */
   if (!u) {
      (*e)->ExceptionClear(e);
      return;
   }
   jsize n = jd ? (*e)->GetArrayLength(e, jd) : 0;
   /* THE PORT'S OWN CEILING, ENFORCED AT THE PORT. DEX_NOTIFY_MAX
    * (app/dexport.h) is what the driver is told a notification can be, and
    * this is the clamp that makes that true; the two are the same constant so
    * that a transport with a bigger MTU cannot raise one without the other.
    * The driver's decoding array is sized from the same number. */
   uint8_t buf[DEX_NOTIFY_MAX];
   if (n > (jsize)sizeof buf)
      n = (jsize)sizeof buf;
   if (n > 0)
      (*e)->GetByteArrayRegion(e, jd, 0, n, (jbyte *)buf);
   driver_route_notify(link, u, buf, n);
   /* Evaluate the alarm here -- on this BLE thread, but only AFTER the driver
    * lock is released.
    *
    * It cannot go inside the dispatch: Alarm.trigger blocks for hundreds of
    * milliseconds and driver_lock is a no-timeout spin lock the main looper
    * also takes. It must not be left to the UI timer either: that timer lives
    * on the ACTIVITY's looper and is destroyed on back-press or task-swipe,
    * while the foreground service keeps this transport running for days -- so
    * a hypo would be decoded and logged with no sound, no vibration, and no
    * way to silence one already ringing. Alarms must not depend on a visible
    * activity. */
   pancra_alarm_check();
   (*e)->ReleaseStringUTFChars(e, ju, u);
}

/* Service heartbeat. The stale-data alarm is triggered by the ABSENCE of
 * readings, so something must evaluate it on a timer -- and that timer cannot
 * live on the activity's looper, which is destroyed on back-press while the
 * foreground service keeps running. */
static void jni_tick(JNIEnv *e, jclass c)
{
   (void)e;
   (void)c;
   /* ONE CALL. This named six functions from six modules, in an order that
    * mattered, inside the BLE transport -- the layer with the least business
    * knowing which workflows the app has. WHAT the heartbeat drives is the
    * shell's list (shell.h); that this thread is where it happens is the
    * transport's fact, and that is all this function knows. */
   shell_service_tick();
}

/* The service's tick thread: the 5-minute beep, and how long until it should
 * be asked again (reading.h). */
static jint jni_beep5_tick(JNIEnv *e, jclass c)
{
   (void)e;
   (void)c;
   return (jint)pancra_beep5_tick();
}

/* The service's tick thread: the timed scan window (linkhealth.h), as
 * "WAIT_MS|LINK:MAC,LINK:MAC" -- how long until it should be asked again, and
 * the links whose window is open. NULL, with the exception pending, only when
 * the string cannot be made. */
static jstring jni_scan_window(JNIEnv *e, jclass c)
{
   (void)c;
   char out[288];
   pancra_scanwin(out, (int)sizeof out);
   return (*e)->NewStringUTF(e, out);
}

/* Ble.remotePush's worker thread: the server acknowledged a push (2xx). */
static void jni_remote_ok(JNIEnv *e, jclass c)
{
   (void)e;
   (void)c;
   pancra_remote_ok();
}

static void jni_rssi(JNIEnv *e, jclass c, jint link, jint rssi)
{
   (void)e;
   (void)c;
   /* Only the TEST needs to be atomic here, and the query is: the dispatch
    * below calls back into main.c, which takes locks of its own, and there is
    * no reason to widen a critical section over that. */
   if (!driver_link_is_meter(link))
      pancra_rssi(link, rssi);
   else
      pancra_meter_rssi(rssi); /* meter's last-sync signal strength */
}

static void jni_read(JNIEnv *e, jclass c, jint link, jstring ju, jbyteArray jd)
{
   (void)c;
   (void)e;
   const char *u = (*e)->GetStringUTFChars(e, ju, 0);
   if (!u) {
      (*e)->ExceptionClear(e);
      return;
   }
   jsize n = jd ? (*e)->GetArrayLength(e, jd) : 0;
   char buf[64];
   if (n > 63)
      n = 63;
   if (n > 0)
      (*e)->GetByteArrayRegion(e, jd, 0, n, (jbyte *)buf);
   buf[n < 0 ? 0 : n] = 0;
   pancra_devinfo(link, u, buf);
   (*e)->ReleaseStringUTFChars(e, ju, u);
}

/* ---- public API (called from the app side) ---- */
void dexble_init(const char *data_dir)
{
   int i = 0;
   for (; data_dir[i] && i < 200; i++)
      g_keypath[i] = data_dir[i];
   const char *f = "/stelo.key";
   for (int j = 0; f[j]; j++)
      g_keypath[i++] = f[j];
   g_keypath[i] = 0;
   int k        = 0;
   for (; data_dir[k] && k < 200; k++)
      g_macpath[k] = data_dir[k];
   const char *g = "/stelo.mac";
   for (int j = 0; g[j]; j++)
      g_macpath[k++] = g[j];
   g_macpath[k] = 0;
   int c        = 0;
   for (; data_dir[c] && c < 200; c++)
      g_codepath[c] = data_dir[c];
   const char *cf = "/stelo.code";
   for (int j = 0; cf[j]; j++)
      g_codepath[c++] = cf[j];
   g_codepath[c] = 0;
   for (int l = 0; l < LINK_MAX; l++)
      code_mem_fill(l);
   driver_init();
}

int dexble_register(JNIEnv *e, jclass ble, jobject ctx)
{
   if (!e || !ble || !ctx)
      return 0;
   /* JNINativeMethod.name/signature are char* (a JNI API wart); hold the text
    * in mutable arrays so no const is cast away (-Wcast-qual +
    * -Wwrite-strings). */
   static char n0[]  = "onConnected";
   static char s0[]  = "(I)V";
   static char n1[]  = "onDisconnected";
   static char s1[]  = "(II)V";
   static char n2[]  = "onNotify";
   static char s2[]  = "(ILjava/lang/String;[B)V";
   static char n3[]  = "onWritten";
   static char s3[]  = "(ILjava/lang/String;I)V";
   static char n4[]  = "onRssi";
   static char s4[]  = "(II)V";
   static char n5[]  = "onRead";
   static char s5[]  = "(ILjava/lang/String;[B)V";
   static char n6[]  = "onTick";
   static char s6[]  = "()V";
   static char n7[]  = "onRemoteOk";
   static char s7[]  = "()V";
   static char n8[]  = "onBondState";
   static char s8[]  = "(Ljava/lang/String;I)V";
   static char n12[] = "onScreen";
   static char s12[] = "(I)V";
   static char n14[] = "onClock";
   static char s14[] = "()V";
   static char n15[] = "onBeep5Tick";
   static char s15[] = "()I";
   static char n16[] = "onScanWindow";
   static char s16[] = "()Ljava/lang/String;";
   /* The sync client's entry points. They BLOCK for several round trips --
    * syncRestore for one per missing bucket, so potentially hundreds -- so
    * Java only ever calls them on its push worker, never here. */
   static char n9[]                 = "syncRun";
   static char s9[]                 = "()I";
   static char n10[]                = "syncPair";
   static char s10[]                = "(Ljava/lang/String;Ljava/lang/String;)I";
   static char n11[]                = "syncRestore";
   static char s11[]                = "()I";
   static char n13[]                = "logsReload";
   static char s13[]                = "()V";
   static const JNINativeMethod m[] = {
       {n0,  s0,  (void *)jni_connected      },
       {n1,  s1,  (void *)jni_disconnected   },
       {n2,  s2,  (void *)jni_notify         },
       {n3,  s3,  (void *)jni_written        },
       {n4,  s4,  (void *)jni_rssi           },
       {n5,  s5,  (void *)jni_read           },
       {n6,  s6,  (void *)jni_tick           },
       {n7,  s7,  (void *)jni_remote_ok      },
       {n8,  s8,  (void *)jni_bond_state     },
       {n12, s12, (void *)jni_screen         },
       {n14, s14, (void *)jni_clock          },
       {n15, s15, (void *)jni_beep5_tick     },
       {n16, s16, (void *)jni_scan_window    },
       {n9,  s9,  (void *)syncjni_run        },
       {n10, s10, (void *)syncjni_pair       },
       {n11, s11, (void *)syncjni_restore    },
       {n13, s13, (void *)syncjni_logs_reload},
   };
   /* BUILT IN LOCALS, PUBLISHED AS A PAIR, AND ONLY ONCE THE NATIVES ARE ON
    * THE CLASS.
    *
    * Assigning the two global refs straight into g_ble and g_ctx, unchecked,
    * before anything else is attempted has three consequences, and the
    * process never recovers from any of them, because a global reference
    * lives as long as the process does:
    *
    *   - A FAILED NewGlobalRef LEAVES AN EXCEPTION PENDING. It fails by
    *     running out of memory, and the next line then calls NewGlobalRef
    *     again with an OutOfMemoryError pending -- illegal, and under CheckJNI
    *     (on for a debuggable build and for anyone attached with a debugger)
    *     an immediate `JNI DETECTED ERROR IN APPLICATION` abort. The app dies
    *     on the launch that first hits memory pressure, with the tombstone
    *     naming NewGlobalRef and no hint that the previous one was the
    *     failure.
    *   - A FAILED RegisterNatives KEEPS THE REFS ANYWAY. `return 0` leaves
    *     g_ble and g_ctx set, so an app that has just reported BLE REG FAILED
    *     -- with no native methods bound at all -- nevertheless holds, and
    *     publishes through dexble_ctx(), a Context that every later caller
    *     takes as proof the transport is up.
    *   - A RETRY OVERWRITES THEM. init_java runs again when the activity is
    *     recreated in the same process (a back-press does exactly that), and
    *     a plain assignment drops the previous pair on the floor: two
    *     permanently unreachable global refs per relaunch, against a table
    *     with a hard ceiling and an abort behind it.
    *
    * So: construct into locals, refuse on the first failure with BOTH deleted,
    * and publish the pair in one step at the point where Java can begin
    * calling back into C -- which is the instant RegisterNatives succeeds, and
    * not before. */
   jclass gble  = (*e)->NewGlobalRef(e, ble);
   jobject gctx = 0;
   if (gble) /* not if it failed: the second call would be the illegal one */
      gctx = (*e)->NewGlobalRef(e, ctx);
   if (!gble || !gctx)
      goto refuse;

   /* The COUNT, not a literal that has to be remembered: registering 8 of 9
    * leaves onBondState unbound, and the first bond transition then takes the
    * process down with an UnsatisfiedLinkError from a binder thread. */
   if ((*e)->RegisterNatives(e, ble, m, (jint)(sizeof m / sizeof m[0])) != 0)
      goto refuse;

   /* PUBLISHED. From here a binder thread may call jni_notify and read g_ctx,
    * so the pair has to be live before the first callback -- which is why
    * this is the moment, and why the id lookups below cannot be waited for.
    * The previous pair (a relaunch) is released after the swap, never before:
    * a reader between the two stores must see a valid ref, not a freed one. */
   {
      jclass old_ble  = g_ble;
      jobject old_ctx = g_ctx;
      g_ble           = gble;
      g_ctx           = gctx;
      if (old_ble)
         (*e)->DeleteGlobalRef(e, old_ble);
      if (old_ctx)
         (*e)->DeleteGlobalRef(e, old_ctx);
   }
   m_connect = (*e)->GetStaticMethodID(
       e, ble, "connect",
       "(Landroid/content/Context;Ljava/lang/String;I)Ljava/lang/String;");
   m_subscribe =
       (*e)->GetStaticMethodID(e, ble, "subscribe", "(ILjava/lang/String;Z)V");
   m_write =
       (*e)->GetStaticMethodID(e, ble, "write", "(ILjava/lang/String;[BZ)V");
   m_readrssi   = (*e)->GetStaticMethodID(e, ble, "readRssi", "(I)V");
   m_adapter_on = (*e)->GetStaticMethodID(e, ble, "adapterOn",
                                          "(Landroid/content/Context;)Z");
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   m_link_up = (*e)->GetStaticMethodID(
       e, ble, "linkUp", "(Landroid/content/Context;Ljava/lang/String;)Z");
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   m_phone_temp = (*e)->GetStaticMethodID(e, ble, "phoneTemp",
                                          "(Landroid/content/Context;)I");
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   m_disconnect = (*e)->GetStaticMethodID(e, ble, "disconnect", "(I)V");
   /* A missed method id leaves a pending NoSuchMethodError; making any further
    * JNI call with one pending is illegal and aborts under CheckJNI. Clear it
    * here so a lookup failure degrades to a null id rather than taking the
    * process down on the next call. */
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   m_read = (*e)->GetStaticMethodID(e, ble, "read", "(ILjava/lang/String;)V");
   /* ON THE PLATFORM CLASS, not on Ble. Starting the foreground service is a
    * platform policy -- it is what keeps this process alive to read a sensor
    * at all -- and it moved out with the rest of them (PancraPlatform.java).
    * jb_bind runs before dexble_register (see init_java), so the class is
    * already bound here; a NULL one leaves m_startsvc NULL, which the caller
    * below already treats as "not wired". */
   {
      jclass plat = jb_platform_class();
      m_startsvc = plat
                       ? (*e)->GetStaticMethodID(e, plat, "startService",
                                                 "(Landroid/content/Context;)V")
                       : 0;
      g_plat     = plat;
   }
   m_createbond = (*e)->GetStaticMethodID(
       e, ble, "createBond",
       "(Landroid/content/Context;Ljava/lang/String;)Ljava/lang/String;");
   m_bondwatch = (*e)->GetStaticMethodID(e, ble, "bondWatch",
                                         "(Landroid/content/Context;)V");
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   m_screenwatch = (*e)->GetStaticMethodID(e, ble, "screenWatch",
                                           "(Landroid/content/Context;)V");
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   m_clockwatch = (*e)->GetStaticMethodID(e, ble, "clockWatch",
                                          "(Landroid/content/Context;)V");
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   /* Start watching bond state right away, not at the first createBond: the
    * sensor can begin pairing on its own (a reconnect after the bond was
    * cleared does exactly that), and those are the transitions the user most
    * needs told about. */
   if (m_bondwatch)
      (*e)->CallStaticVoidMethod(e, g_ble, m_bondwatch, g_ctx);
   if ((*e)->ExceptionCheck(e)) /* no JNI call with one pending */
      (*e)->ExceptionClear(e);
   if (m_screenwatch)
      (*e)->CallStaticVoidMethod(e, g_ble, m_screenwatch, g_ctx);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   if (m_clockwatch)
      (*e)->CallStaticVoidMethod(e, g_ble, m_clockwatch, g_ctx);
   if ((*e)->ExceptionCheck(e))
      (*e)->ExceptionClear(e);
   if (m_startsvc && g_plat)
      (*e)->CallStaticVoidMethod(e, g_plat, m_startsvc,
                                 g_ctx); /* keep alive in bg */
   (*e)->GetJavaVM(e, &g_vm);
   /* The sync transport has a class of its own now (PancraNet); what it
    * shares with this file is the VM and the moment. */
   syncjni_wire(e, g_ctx);
   /* Every id we will later call, not just most of them: a missing
    * m_disconnect would leave dexble_link_close a silent no-op, holding a
    * meter awake past its own power-off -- the one thing otble.h says must
    * never happen. */
   return m_connect && m_subscribe && m_write && m_readrssi && m_read &&
          m_disconnect && m_startsvc && m_createbond && m_bondwatch;

refuse:
   /* NOTHING WAS PUBLISHED, so nothing is left behind. jb_checked describes
    * the OutOfMemoryError (or whatever RegisterNatives raised -- it throws
    * NoSuchMethodError when a native's signature no longer matches Ble.java,
    * which is the ordinary consequence of libpancra and classes.dex being out
    * of step) and clears it, because the caller goes on to draw a status row,
    * and a pending exception would abort at whichever JNI call came first.
    *
    * DeleteGlobalRef is one of the few JNI calls that is legal with an
    * exception pending, so the order here -- clear, then release -- is a
    * courtesy to the log rather than a requirement. Both are released whether
    * one or both were taken. */
   (void)jb_checked(e, "dexble_register");
   if (gctx)
      (*e)->DeleteGlobalRef(e, gctx);
   if (gble)
      (*e)->DeleteGlobalRef(e, gble);
   LOGI("BLE natives NOT registered; no global refs published");
   return 0;
}

/* Wire the Alarm class. FindClass here would resolve via the framework loader,
 * which can't see app classes, so main.c loads it via the activity's
 * classloader (find_app_class) and hands it in. */
void dexble_set_alarm(JNIEnv *e, jclass alarm_cls)
{
   if (!alarm_cls) {
      LOGI("alarm class not wired (null)");
      return;
   }
   g_alarm_cls     = (*e)->NewGlobalRef(e, alarm_cls);
   m_alarm_trigger = (*e)->GetStaticMethodID(e, alarm_cls, "trigger",
                                             "(Landroid/content/Context;IZZ)V");
   m_alarm_silence = (*e)->GetStaticMethodID(e, alarm_cls, "silence",
                                             "(Landroid/content/Context;)V");
   m_alarm_beep    = (*e)->GetStaticMethodID(e, alarm_cls, "beep",
                                             "(Landroid/content/Context;)V");
   m_alarm_nudge   = (*e)->GetStaticMethodID(e, alarm_cls, "nudge",
                                             "(Landroid/content/Context;IZZ)V");
   m_alarm_chirp   = (*e)->GetStaticMethodID(e, alarm_cls, "chirp",
                                             "(Landroid/content/Context;I)V");
   m_alarm_morse   = (*e)->GetStaticMethodID(
       e, alarm_cls, "morse", "(Landroid/content/Context;Ljava/lang/String;)V");
   m_alarm_blocked = (*e)->GetStaticMethodID(e, alarm_cls, "blocked",
                                             "(Landroid/content/Context;)I");
   /* A missed method id leaves a pending NoSuchMethodError, and ANY further
    * JNI call with one pending is illegal -- a VM abort under CheckJNI. The
    * caller goes on to load settings and build strings, so the throw would
    * surface far from here. dexble_register states this rule and obeys it;
    * this function never did, and it performs six lookups, any of which
    * can miss if libpancra and classes.dex are ever out of step. Each id is
    * separately NULL-checked at every use site, so clearing is safe. */
   if ((*e)->ExceptionCheck(e)) {
      (*e)->ExceptionClear(e);
      LOGI("alarm class: a method id is missing (dex/so mismatch?)");
   }
   LOGI("alarm class wired (trigger=%p silence=%p chirp=%p nudge=%p morse=%p)",
        (void *)m_alarm_trigger, (void *)m_alarm_silence, (void *)m_alarm_chirp,
        (void *)m_alarm_nudge, (void *)m_alarm_morse);
}

void dexble_pair(int link, const char *mac, const char *code)
{
   driver_start(link, mac, code);
}

void dexble_pair_if(int link, const char *mac, const char *code, unsigned gen)
{
   driver_start_if(link, mac, code, gen);
}

int dexble_code_save(int link, const char *mac, const char *code)
{
   if (link < 0 || link >= LINK_MAX || !mac || !code)
      return -1;
   return drv_code_save(link, mac, code);
}

int dexble_code_load(int link, const char *mac, char *code, int n)
{
   if (link < 0 || link >= LINK_MAX || !mac || !code)
      return 0;
   return drv_code_load(link, mac, code, n);
}

int dexble_code_file(int link)
{
   if (link < 0 || link >= LINK_MAX)
      return 0;
   mutex_lock(&g_code_mem_lk);
   const int have = g_code_mem[link].mac[0] != 0;
   mutex_unlock(&g_code_mem_lk);
   return have;
}

int dexble_code_for(const char *mac, char *code, int n)
{
   if (!mac || !mac[0] || !code || n < 1)
      return 0;
   int have = 0;
   code[0]  = 0;
   mutex_lock(&g_code_mem_lk);
   for (int l = 0; l < LINK_MAX && !have; l++)
      if (strcmp(g_code_mem[l].mac, mac) == 0) {
         str_snapshot(code, n, g_code_mem[l].code);
         have = 1;
      }
   mutex_unlock(&g_code_mem_lk);
   return have;
}

int dexble_code_owner(int link, char *mac, int n)
{
   if (link < 0 || link >= LINK_MAX || !mac)
      return 0;
   return drv_code_owner(link, mac, n);
}

/* Whether the Bluetooth adapter is on. An unanswerable question (no JNIEnv,
 * no method, Java threw) reads as "on", so this can only ever hold a connect
 * back when the adapter has said it is off. */
static int adapter_on(JNIEnv *e)
{
   if (!e || !g_ble || !m_adapter_on)
      return 1;
   jboolean on = (*e)->CallStaticBooleanMethod(e, g_ble, m_adapter_on, g_ctx);
   if ((*e)->ExceptionCheck(e)) {
      (*e)->ExceptionClear(e);
      return 1;
   }
   return on ? 1 : 0;
}

int dexble_adapter_on(void)
{
   return adapter_on(any_env());
}

int dexble_link_up(const char *mac)
{
   JNIEnv *e = any_env();
   if (!e || !g_ble || !m_link_up || !mac || !mac[0])
      return 0;
   jstring js = (*e)->NewStringUTF(e, mac);
   if (!js) {
      if ((*e)->ExceptionCheck(e))
         (*e)->ExceptionClear(e);
      return 0;
   }
   jboolean up = (*e)->CallStaticBooleanMethod(e, g_ble, m_link_up, g_ctx, js);
   int threw   = (*e)->ExceptionCheck(e);
   if (threw)
      (*e)->ExceptionClear(e);
   (*e)->DeleteLocalRef(e, js);
   return !threw && up ? 1 : 0;
}

int dexble_phone_temp(int *tenths_c)
{
   JNIEnv *e = any_env();
   if (!e || !g_ble || !m_phone_temp || !tenths_c)
      return 0;
   jint t    = (*e)->CallStaticIntMethod(e, g_ble, m_phone_temp, g_ctx);
   int threw = (*e)->ExceptionCheck(e);
   if (threw)
      (*e)->ExceptionClear(e);
   /* Integer.MIN_VALUE is "could not be read"; a battery outside -100..150
    * degrees is a broken report, not a temperature. */
   if (threw || t < -1000 || t > 1500)
      return 0;
   *tenths_c = (int)t;
   return 1;
}

/* Open the meter's link. It is a plain connect: the meter driver takes over
 * from onConnected and tears the link down itself when it is finished. */
int dexble_meter_connect(int link, const char *mac)
{
   /* Select the meter's link only for the duration of the connect, under the
    * lock, so a concurrent CGM reconnect cannot observe the swap and route a
    * sensor into the meter's protocol driver. */
   if (link < 0 || link >= LINK_MAX)
      return 0;
   /* Report whether the request actually reached Java. drv_connect is
    * best-effort and returns nothing, so a missing JNIEnv (Bluetooth off, or
    * before the transport is wired) looks exactly like success unless this
    * says otherwise -- and the caller then records the meter as armed
    * forever. */
   JNIEnv *e = any_env();
   if (!e)
      return 0;
   /* BLUETOOTH OFF: NOT ARMED. The stack discards a connect issued while the
    * adapter is off, and says nothing when the adapter comes back, so the
    * meter would stay marked armed with no request behind it and miss every
    * fingerstick until the app restarted. Refused here, the caller releases
    * the link and the meter tick arms it again once the adapter is on. */
   if (!adapter_on(e))
      return 0;
   /* ONE step for both: routing the link to the meter protocol and issuing
    * the connect must not be observable half-done by a concurrent CGM
    * reconnect -- a connect on a link whose routing has not landed yet
    * delivers the meter's first notification to the Dexcom state machine. */
   driver_meter_connect(link, mac, drv_connect);
   return 1;
}

void dexble_reconnect(int link)
{ /* stall watchdog: force a fresh connect on a SPECIFIC link */
   /* NAMED, not ambient. Acting on whatever context was last selected -- and
    * the GATT callbacks select without restoring -- kicks whichever link a
    * binder thread last touched whenever a second sensor or a meter sync is
    * in flight, spuriously reconnecting a healthy link while leaving the
    * stalled one stranded until the next throttle window. */
   driver_kick(link);
}
