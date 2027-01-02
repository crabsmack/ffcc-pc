package io.github.crabsmack.ffcc;

import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.util.Log;
import android.view.SurfaceHolder;
import android.view.ViewGroup;

import dev.encounter.aurora.AuroraSurface;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Arrays;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

/** The game: SDL3's activity (the window, input, sound) with Aurora's surface. The native side is app_main.cpp. */
public class GameActivity extends SDLActivity {
    static native void nativeAway(boolean away);   // another app is in front: an online game goes on without SDL's events
    /** args: the game's flags or the launcher's; null: a test's dev.env decides (app_main.cpp). */
    static native void nativeFiles(String dir, String disc, String name, String about, String[] args);
    private static final int OPTIONS_MENU = 0x8000;   // android_app.cpp's menu()
    private static native String nativeWhy();   // why libffcc.so didn't load; null: it did
    static String library;   // libffcc.so, for app_main.cpp's JNI_OnLoad
    private TouchControls touch;
    private boolean over;   // the game ended, or Android ended it, while the player was away; the icon brings back only this screen

    /** The app's folder on shared storage: user/ (the saves), the log, dev.env. */
    static File files(Context c) {
        File dir = c.getExternalFilesDir(null);
        return dir != null ? dir : c.getFilesDir();
    }

    /** The log's first line: a report without it can't be placed. */
    static String about(Context c) {
        String version = "?";
        try {
            version = c.getPackageManager().getPackageInfo(c.getPackageName(), 0).versionName;
        } catch (PackageManager.NameNotFoundException e) {
            // this package is always there
        }
        return "app " + version + ", Android " + Build.VERSION.RELEASE + ", " + Build.MANUFACTURER + " " + Build.MODEL;
    }

    /** The game's files, once for each version of the app, into its private folder (Refill). Null, or why not, for the player. */
    static String complete(Context c, Uri disc) {
        File dir = c.getFilesDir();
        try (InputStream in = c.getAssets().open("refill.txt")) {
            byte[] table = Refill.all(in, 64 << 20);
            if (Refill.done(table, c.getAssets()::open, dir)) return null;
            if (disc == null) {
                Refill.fill(table, c.getAssets()::open, null, dir);
                return null;
            }
            try (ParcelFileDescriptor f = c.getContentResolver().openFileDescriptor(disc, "r")) {
                if (Disc.compressed(f)) {
                    try (Image image = new Image(c, f, false)) {
                        Refill.fill(table, c.getAssets()::open, image, dir);
                    }
                } else {
                    FileChannel iso = new FileInputStream(f.getFileDescriptor()).getChannel();
                    Refill.fill(table, c.getAssets()::open, iso::read, dir);
                }
            }
            return null;
        } catch (Refill.Mismatch e) {
            return "This disc image has changed. Choose it again.";
        } catch (IOException | RuntimeException | OutOfMemoryError e) {
            Report.failed(c, e);
            return dir.getUsableSpace() < 100_000_000 ? "The phone's storage is full. Free some space, then try again." : "This file can't be read.";
        }
    }

    static Intent intent(Context c, Uri disc, String[] args) {
        return new Intent(c, GameActivity.class).setData(disc).putExtra("args", args).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
    }

    /** The Options page's touch_controls (port/online/launcher_ui.cpp): settings.ini's line, kept only when they are off. */
    private boolean touchChosen() {
        try {
            return !Files.readAllLines(new File(files(this), "user/settings.ini").toPath(), StandardCharsets.ISO_8859_1).contains("touch=off");
        } catch (IOException e) {
            return true;
        }
    }

    /** SDL shows what is thrown here, and only here: without the game's library its next call would end the app. */
    static void loaded(Context c) {
        String why = nativeWhy();
        if (why == null) return;
        UnsatisfiedLinkError e = new UnsatisfiedLinkError(why);
        Report.failed(c, e);
        throw e;
    }

    @Override
    public void loadLibraries() {
        super.loadLibraries();
        loaded(this);
    }

    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };   // it loads libffcc.so, SDL inside it, at its fixed address
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        return new AuroraSurface(context) {
            @Override
            public void surfaceDestroyed(SurfaceHolder holder) {
                away(true);   // first: SDL pauses the game here
                super.surfaceDestroyed(holder);
            }

            @Override
            public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
                super.surfaceChanged(holder, format, width, height);
                away(false);
            }
        };
    }

    private static void away(boolean yes) {
        try {
            nativeAway(yes);
        } catch (UnsatisfiedLinkError e) {
            // the library didn't load: SDL's own message is on the screen
        }
    }

    @Override
    protected void onStop() {
        away(true);
        super.onStop();
    }

    @Override
    protected void onResume() {
        super.onResume();
        away(false);
    }

    @Override
    protected void onDestroy() {
        away(false);   // SDL tells the game to end
        super.onDestroy();
        if (over) Process.killProcess(Process.myPid());   // the next game starts afresh
    }

    @Override
    protected void onCreate(Bundle state) {
        Report.watch(this);
        Uri disc = getIntent().getData();
        complete(this, disc);   // done already, unless Android brings back a game from before an update of the app
        over = state != null;
        library = new File(getFilesDir(), "libffcc.so").getAbsolutePath();
        super.onCreate(state);
        if (over) {   // back to the launcher: a plan is for one game, and an online one's host may be gone
            finish();
            return;
        }
        try {
            nativeFiles(files(this).getAbsolutePath(), disc != null ? disc.toString() : "", "", about(this), getIntent().getStringArrayExtra("args"));
        } catch (UnsatisfiedLinkError e) {
            return;   // the library didn't load: SDL's own message is on the screen
        }
        String[] args = getIntent().getStringArrayExtra("args");
        if (args != null && Arrays.asList(args).contains("--netplay")) OnlineService.start(this, OnlineService.class);
        touch = new TouchControls(this, touchChosen());
        mLayout.addView(touch, new ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    @Override
    protected boolean onUnhandledMessage(int command, Object param) {
        if (command != OPTIONS_MENU || touch == null) return super.onUnhandledMessage(command, param);
        touch.menu(Integer.valueOf(1).equals(param));
        return true;
    }
}
