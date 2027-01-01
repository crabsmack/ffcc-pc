package io.github.crabsmack.ffcc;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Bundle;
import android.provider.DocumentsContract;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Comparator;
import java.util.List;
import java.util.stream.Stream;

/**
 * The front door, as port/launcher/launcher.cpp is on a PC: the player's disc, asked for once and checked, then the launcher
 * (LauncherActivity), then the game with the flags the launcher left, then the launcher again.
 */
public class StartActivity extends Activity {
    static final Uri DOWNLOADS = DocumentsContract.buildDocumentUri("com.android.externalstorage.documents", "primary:Download");
    private static final int DISC = 1, LAUNCHER = 2, GAME = 3;
    private SharedPreferences prefs;
    private TextView text;
    private Button go, choose;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (state == null && !isTaskRoot()) {   // opened first by the installer's "Open", now by the icon: the running one comes back as it was
            finish();
            return;
        }
        prefs = getSharedPreferences("ffcc", MODE_PRIVATE);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER);
        text = new TextView(this);
        text.setTextSize(18);
        text.setGravity(Gravity.CENTER);
        text.setMaxWidth(dp(480));
        go = button("Continue", v -> launcher());
        choose = button("Choose disc", v -> pick());
        for (View v : new View[] { text, go, choose }) {
            LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(v == text ? LinearLayout.LayoutParams.WRAP_CONTENT : dp(260),
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            p.setMargins(dp(24), dp(8), dp(24), dp(8));
            box.addView(v, p);
        }
        setContentView(box);
        say("");
        if (state != null) return;   // the launcher or the game lies over this one, and its result is still to come
        leftover();
        if (devDisc()) startActivityForResult(GameActivity.intent(this, null, null), GAME);
        else launcher();
    }

    private void say(String what) {
        text.setText(what);
        go.setVisibility(View.GONE);
        choose.setVisibility(View.GONE);
    }

    /** What the player has to know or do before the launcher. */
    private void ask(String why) {
        text.setText(why);
        go.setVisibility(there() ? View.VISIBLE : View.GONE);
        choose.setVisibility(View.VISIBLE);
        (there() ? go : choose).requestFocus();   // a controller's A
    }

    private boolean there() {
        return disc() != null && Disc.opens(this, disc());
    }

    private void launcher() {
        String why = refused();
        if (why == null && !there()) why = disc() == null ? "Choose the image of your USA disc." : "The disc image isn't where it was. Choose it again.";
        if (why != null) {
            ask(why);
            return;
        }
        say("");
        Uri disc = disc();
        LauncherActivity.plan(this).delete();
        new Thread(() -> {
            String not = GameActivity.complete(this, disc);
            runOnUiThread(() -> {
                if (not != null) ask(not);
                else startActivityForResult(new Intent(this, LauncherActivity.class).setData(disc).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION), LAUNCHER);
            });
        }).start();
    }

    /** The launcher's plan (port/online/launcher_ui.h): what to do, then the game's flags. */
    private void planned() {
        List<String> plan;
        try {
            plan = Files.readAllLines(LauncherActivity.plan(this).toPath(), StandardCharsets.UTF_8);
        } catch (IOException e) {
            ask("The launcher closed by itself.");
            return;
        }
        switch (plan.isEmpty() ? "" : plan.get(0)) {
            case "start":
                startActivityForResult(GameActivity.intent(this, disc(), plan.subList(1, plan.size()).toArray(new String[0])), GAME);
                break;
            case "disc":
                ask(Disc.name(this, disc()));
                pick();
                break;
            case "again":
                launcher();
                break;
            default:
                finish();
        }
    }

    // It opens at Downloads, not at "Recent", which is empty for files copied over from a PC.
    private void pick() {
        try {
            startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE).setType("*/*")
                    .putExtra(DocumentsContract.EXTRA_INITIAL_URI, DOWNLOADS), DISC);
        } catch (ActivityNotFoundException e) {
            ask("This device has no file picker.");
        }
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        if (request == LAUNCHER) {
            planned();
        } else if (request == GAME) {
            launcher();
        } else if (result == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            say("Checking the disc");
            new Thread(() -> {
                String why = Disc.check(this, uri, percent -> runOnUiThread(() -> text.setText("Checking the disc: " + percent + " %")));
                runOnUiThread(() -> checked(uri, why));
            }).start();
        }
    }

    private void checked(Uri uri, String why) {
        if (why != null) {
            ask(why);
            return;
        }
        Uri old = disc();
        try {
            getContentResolver().takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
            if (old != null && !old.equals(uri)) getContentResolver().releasePersistableUriPermission(old, Intent.FLAG_GRANT_READ_URI_PERMISSION);
        } catch (SecurityException e) {
            // this folder gives no lasting permission: the disc is asked for again next time
        }
        prefs.edit().putString("disc", uri.toString()).apply();
        launcher();
    }

    private Uri disc() {
        String s = prefs.getString("disc", null);
        return s != null ? Uri.parse(s) : null;
    }

    /** The game's own check refused the disc (port/status.h, written as it ended). */
    private String refused() {
        File f = new File(GameActivity.files(this), "status.json");
        try {
            if (!f.exists() || !new String(Files.readAllBytes(f.toPath())).contains("\"refused_disc\": 1")) return null;
            Files.delete(f.toPath());
            prefs.edit().remove("disc").apply();
            return "This disc image has changed. Choose it again.";
        } catch (IOException e) {
            return null;
        }
    }

    /** A test build whose dev.env names a disc starts at once (tools/android/emurun.py). */
    private boolean devDisc() {
        if (!BuildConfig.DEBUG) return false;
        try {
            return new String(Files.readAllBytes(new File(GameActivity.files(this), "dev.env").toPath())).contains("FFCC_DISC=");
        } catch (IOException e) {
            return false;
        }
    }

    /** A test build's own earlier folder, which adb may not delete (the app made it). Kept while a dev.env could use it. */
    private void leftover() {
        File dir = new File(GameActivity.files(this), "t_user");
        if (!BuildConfig.DEBUG || !getPackageName().endsWith(".dev") || !dir.isDirectory() || new File(GameActivity.files(this), "dev.env").exists()) return;
        try (Stream<Path> all = Files.walk(dir.toPath())) {   // it doesn't follow links
            for (Path p : all.sorted(Comparator.reverseOrder()).toArray(Path[]::new)) Files.delete(p);
        } catch (IOException e) {
            Log.w("ffcc", "t_user stays: " + e);
        }
    }

    private Button button(String label, View.OnClickListener click) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setOnClickListener(click);
        return b;
    }

    private int dp(int n) {
        return Math.round(n * getResources().getDisplayMetrics().density);
    }
}
