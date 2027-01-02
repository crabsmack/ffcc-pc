package io.github.crabsmack.ffcc;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.os.Build;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.PrintWriter;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Date;

/** What a player can attach to a report when the app closed by itself: java-crash.log, and exits.log with native-crash.pb, in its folder. */
final class Report {
    private Report() {}

    /** From here on this process leaves the exception that ends it in java-crash.log. */
    static void watch(Context c) {
        Context app = c.getApplicationContext();
        Thread.UncaughtExceptionHandler before = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler((thread, e) -> {
            failed(app, e);
            if (before != null) before.uncaughtException(thread, e);
        });
    }

    static void failed(Context c, Throwable e) {
        Log.e("ffcc", "failed", e);
        try (PrintWriter out = new PrintWriter(new File(GameActivity.files(c), "java-crash.log"), "UTF-8")) {
            out.println(GameActivity.about(c) + ", " + new Date());
            e.printStackTrace(out);
        } catch (IOException | RuntimeException x) {
            // nowhere to write
        }
    }

    /** How the app's processes ended lately, those that ended by themselves (Android 11; the native call chain since 12). */
    static void exits(Context c) {
        if (Build.VERSION.SDK_INT < 30) return;
        StringBuilder say = new StringBuilder();
        boolean traced = false;
        try {
            for (ApplicationExitInfo x : c.getSystemService(ActivityManager.class).getHistoricalProcessExitReasons(null, 0, 8)) {
                int why = x.getReason();
                boolean own = why == ApplicationExitInfo.REASON_CRASH || why == ApplicationExitInfo.REASON_CRASH_NATIVE || why == ApplicationExitInfo.REASON_ANR
                        || why == ApplicationExitInfo.REASON_INITIALIZATION_FAILURE || why == ApplicationExitInfo.REASON_LOW_MEMORY
                        || why == ApplicationExitInfo.REASON_SIGNALED && x.getStatus() != 9 || why == ApplicationExitInfo.REASON_EXIT_SELF && x.getStatus() != 0;
                if (!own) continue;
                say.append(new Date(x.getTimestamp())).append(' ').append(x.getProcessName()).append(" reason ").append(why).append(" status ").append(x.getStatus())
                        .append(" memory ").append(x.getRss() / 1024).append(" MB: ").append(x.getDescription()).append('\n');
                if (why == ApplicationExitInfo.REASON_CRASH_NATIVE && !traced) {
                    try (InputStream in = x.getTraceInputStream()) {
                        if (in != null) {
                            Files.copy(in, new File(GameActivity.files(c), "native-crash.pb").toPath(), StandardCopyOption.REPLACE_EXISTING);
                            traced = true;
                        }
                    }
                }
            }
            if (say.length() == 0) return;
            try (PrintWriter out = new PrintWriter(new File(GameActivity.files(c), "exits.log"), "UTF-8")) {
                out.println(GameActivity.about(c));
                out.print(say);
            }
        } catch (IOException | RuntimeException e) {
            Log.w("ffcc", "no exit reasons: " + e);
        }
    }
}
