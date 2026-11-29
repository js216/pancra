// SPDX-License-Identifier: GPL-3.0
// PancraBoot.java --- the phone restarted: say that nothing is monitoring
// Copyright 2026 Jakob Kastelic
package com.jk.pancra;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.media.AudioAttributes;
import android.media.RingtoneManager;
import android.util.Log;

/* AFTER A RESTART NOTHING IS WATCHING THE SENSOR, AND THE PHONE LOOKS FINE.
 *
 * The sensor link, the reading log and the alarms all live in the native
 * library, which only the activity loads, and the activity cannot start
 * itself. A phone that restarts on its own in the night -- a crash, a hard
 * reset, an update -- therefore sits on its lock screen until somebody opens
 * the app, with no glucose read and no alarm able to sound, and nothing on
 * it says so.
 *
 * This receiver says so, LOUDLY, at the first moment Android allows anything
 * to run: LOCKED_BOOT_COMPLETED, before the first unlock (directBootAware in
 * the manifest; nothing here touches the app's credential-protected files,
 * which do not exist yet). BOOT_COMPLETED, after the unlock, repeats it with
 * the wording for an unlocked phone. Opening the app cancels it, as it does
 * every MONITORING STOPPED notice (PancraPlatform.startService), which is why
 * it shares that id. */
public final class PancraBoot extends BroadcastReceiver {
    private static final String CH = "pancra-restart";

    @Override public void onReceive(Context ctx, Intent i) {
        try {
            String a = i == null ? null : i.getAction();
            boolean locked = Intent.ACTION_LOCKED_BOOT_COMPLETED.equals(a);
            if (!locked && !Intent.ACTION_BOOT_COMPLETED.equals(a)) return;
            Log.i("pancra", "boot: " + a);
            /* Opened already -- a fast unlock can beat BOOT_COMPLETED here. */
            if (!locked && PancraService.nativeIsReady()) return;
            post(ctx, locked);
        } catch (Throwable t) { Log.i("pancra", "boot: " + t); }
    }

    private static void post(Context ctx, boolean locked) {
        NotificationManager nm = ctx.getSystemService(NotificationManager.class);
        if (nm == null) return;
        if (nm.getNotificationChannel(CH) == null) {
            /* HIGH, WITH A SOUND ON THE ALARM STREAM: the person this is for
             * is asleep, and the notification stream is the one people turn
             * down. */
            NotificationChannel c = new NotificationChannel(
                CH, "Phone restarted", NotificationManager.IMPORTANCE_HIGH);
            c.setDescription("The phone restarted and glucose is not being "
                             + "monitored until Pancra is opened");
            c.setSound(RingtoneManager.getDefaultUri(RingtoneManager.TYPE_ALARM),
                       new AudioAttributes.Builder()
                           .setUsage(AudioAttributes.USAGE_ALARM)
                           .build());
            c.enableVibration(true);
            c.setLockscreenVisibility(Notification.VISIBILITY_PUBLIC);
            nm.createNotificationChannel(c);
        }
        Intent open = new Intent(ctx, android.app.NativeActivity.class);
        open.setAction(Intent.ACTION_MAIN);
        open.addCategory(Intent.CATEGORY_LAUNCHER);
        open.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent pi = PendingIntent.getActivity(ctx, 0, open,
            PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
        String text = locked
            ? "No glucose readings and no alarms. Unlock and open Pancra."
            : "No glucose readings and no alarms. Open Pancra to resume.";
        Notification n = new Notification.Builder(ctx, CH)
            .setSmallIcon(android.R.drawable.stat_notify_error)
            .setContentTitle("PHONE RESTARTED: NOT MONITORING")
            .setContentText(text)
            .setStyle(new Notification.BigTextStyle().bigText(text))
            .setCategory(Notification.CATEGORY_ALARM)
            .setVisibility(Notification.VISIBILITY_PUBLIC)
            .setContentIntent(pi)
            .setOngoing(true)
            .setAutoCancel(false)
            /* The unlock replaces the text; the alert was the locked one. */
            .setOnlyAlertOnce(true)
            .build();
        nm.notify(NotifPolicy.NOTIF_STOPPED, n);
    }
}
