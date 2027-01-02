package io.github.crabsmack.ffcc;

import android.app.NotificationManager;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;
import android.provider.DocumentsContract;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

import org.libsdl.app.SDLActivity;

/**
 * The launcher: the PC's own window (port/online/launcher_ui.cpp), on the whole screen. It runs in a process of its own that ends
 * with it, and leaves its plan in a file, as on a PC: StartActivity reads it and starts the game.
 */
public class LauncherActivity extends SDLActivity {
    private static final int EXPORT = 0x8001, SHARE = 0x8002, LOBBY = 0x8003;   // launcher_ui.cpp's messages

    private boolean lobby, asking;

    static File plan(android.content.Context c) {
        return new File(c.getCacheDir(), "launcher-plan.txt");
    }

    @Override
    public void loadLibraries() {
        super.loadLibraries();
        GameActivity.loaded(this);
    }

    @Override
    protected String[] getLibraries() {
        return new String[] { "main" };
    }

    @Override
    protected void onCreate(Bundle state) {
        Report.watch(this);
        Uri disc = getIntent().getData();
        GameActivity.library = new File(getFilesDir(), "libffcc.so").getAbsolutePath();
        super.onCreate(state);
        try {
            GameActivity.nativeFiles(GameActivity.files(this).getAbsolutePath(), disc != null ? disc.toString() : "",
                    disc != null ? Disc.name(this, disc) : "", GameActivity.about(this),
                    new String[] { "--launcher", "--plan", plan(this).getAbsolutePath() });
        } catch (UnsatisfiedLinkError e) {
            // the library didn't load: SDL's own message is on the screen
        }
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();   // waits for the launcher's thread
        if (isFinishing()) Process.killProcess(Process.myPid());   // the next one starts afresh
    }

    @Override
    protected boolean onUnhandledMessage(int command, Object param) {
        if (command == EXPORT) export();
        else if (command == SHARE) share();
        else if (command == LOBBY) lobby(Integer.valueOf(1).equals(param));
        else return super.onUnhandledMessage(command, param);
        return true;
    }

    /** A lobby was opened or joined, or left. */
    private void lobby(boolean open) {
        lobby = open;
        if (!open) {
            stopService(new Intent(this, OnlineService.Lobby.class));
            return;
        }
        OnlineService.start(this, OnlineService.Lobby.class);
        // Its notice, and the game's, need the player's leave since Android 13. Asked once; the lobby goes on behind the question
        SharedPreferences asked = getSharedPreferences("asked", MODE_PRIVATE);
        if (Build.VERSION.SDK_INT < 33 || asked.getBoolean("notice", false)
                || getSystemService(NotificationManager.class).areNotificationsEnabled()) return;
        asking = true;
        requestPermissions(new String[] { "android.permission.POST_NOTIFICATIONS" }, LOBBY);
    }

    @Override
    public void onRequestPermissionsResult(int request, String[] what, int[] answer) {
        if (request != LOBBY) {
            super.onRequestPermissionsResult(request, what, answer);
            return;
        }
        asking = false;
        if (answer.length == 0) return;   // taken away unanswered
        getSharedPreferences("asked", MODE_PRIVATE).edit().putBoolean("notice", true).commit();   // this process is killed at its end
        if (lobby) OnlineService.start(this, OnlineService.Lobby.class);   // shown now, if it may be
    }

    @Override
    public void finish() {
        super.finish();
        // The host started while the question is open: it goes, or the game would wait for the answer
        if (!asking) return;
        asking = false;
        startActivity(new Intent(this, StartActivity.class).addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP | Intent.FLAG_ACTIVITY_SINGLE_TOP));
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);   // SDL's own file picker
        if (request != EXPORT || result != RESULT_OK || data == null || data.getData() == null) return;
        String why = Saves.copyTo(this, data.getData());
        tell(why != null ? why : "Save exported.");
    }

    private void export() {
        try {
            startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("application/octet-stream").putExtra(Intent.EXTRA_TITLE, Saves.NAME)
                    .putExtra(DocumentsContract.EXTRA_INITIAL_URI, StartActivity.DOWNLOADS), EXPORT);
        } catch (ActivityNotFoundException e) {
            tell("This device has no file picker.");
        }
    }

    /** The last game's log to wherever the player sends it: its start and its end (a message holds no more). */
    private void share() {
        try {
            String s = new String(Files.readAllBytes(new File(GameActivity.files(this), "ffcc.log").toPath()), StandardCharsets.UTF_8);
            if (s.length() > 60000) s = s.substring(0, 10000) + "\n[...]\n" + s.substring(s.length() - 50000);
            startActivity(Intent.createChooser(new Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, s)
                    .putExtra(Intent.EXTRA_SUBJECT, "Crystal Chronicles log"), null));
        } catch (IOException e) {
            tell("There is no log yet: it is the last game's.");
        } catch (ActivityNotFoundException e) {
            tell("The log can't be shared.");
        }
    }

    private void tell(String what) {
        Toast.makeText(this, what, Toast.LENGTH_LONG).show();
    }
}
