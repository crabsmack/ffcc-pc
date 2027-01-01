package io.github.crabsmack.ffcc;

import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;
import android.util.Log;

/**
 * Keeps an online game running while the player is in another app: Android stops a program nobody sees after about a minute, and
 * the others would wait for it. It does nothing itself: its process is the game's, and Lobby's the launcher's.
 */
public class OnlineService extends Service {
    /** An open lobby: its host leaves the app to send the code. */
    public static final class Lobby extends OnlineService {
    }

    private PowerManager.WakeLock awake;

    /** While the app is in front: Android allows it only then. */
    static void start(Activity a, Class<? extends OnlineService> which) {
        try {
            a.startService(new Intent(a, which));
        } catch (RuntimeException e) {
            Log.w("ffcc", "the online game stops when the app is left", e);
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int id) {
        getSystemService(NotificationManager.class).createNotificationChannel(new NotificationChannel("online", "Online play", NotificationManager.IMPORTANCE_LOW));
        Notification n = new Notification.Builder(this, "online").setSmallIcon(R.drawable.icon_mono).setOngoing(true)
                .setContentTitle(this instanceof Lobby ? "Your online lobby is open" : "Your online game is running")
                .setContentIntent(PendingIntent.getActivity(this, 0, getPackageManager().getLaunchIntentForPackage(getPackageName()), PendingIntent.FLAG_IMMUTABLE)).build();
        try {
            if (Build.VERSION.SDK_INT >= 34) startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
            else startForeground(1, n);
        } catch (RuntimeException e) {
            Log.w("ffcc", "the online game stops when the app is left", e);
            stopSelf();
            return START_NOT_STICKY;
        }
        if (awake == null) {
            awake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "ffcc:online");   // also with the screen off
            awake.acquire();
        }
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        if (awake != null) awake.release();
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
