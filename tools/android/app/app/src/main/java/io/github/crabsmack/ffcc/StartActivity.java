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
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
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
    private LinearLayout box;
    private Look look;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        if (state == null && !isTaskRoot()) {   // opened first by the installer's "Open", now by the icon: the running one comes back as it was
            finish();
            return;
        }
        Report.watch(this);
        prefs = getSharedPreferences("ffcc", MODE_PRIVATE);
        look = new Look(this);
        box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setGravity(Gravity.CENTER_HORIZONTAL);
        box.setBackground(look.panel());
        box.setPadding(look.px(44), look.px(30), look.px(44), look.px(34));
        ImageView crystal = new ImageView(this);
        crystal.setImageResource(R.drawable.icon_front);
        crystal.setScaleType(ImageView.ScaleType.CENTER_CROP);
        TextView title = line(22, Look.TITLE);
        title.setText("Crystal Chronicles");
        text = line(18, Look.INK);
        text.setMaxWidth(look.px(440));
        go = button("Continue", v -> launcher());
        choose = button("Choose disc", v -> pick());
        add(crystal, look.px(72), look.px(72), 0);
        add(title, LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT, 2);
        add(text, LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT, 8);
        add(go, look.px(260), LinearLayout.LayoutParams.WRAP_CONTENT, 6);
        add(choose, look.px(260), LinearLayout.LayoutParams.WRAP_CONTENT, 6);
        ScrollView all = new ScrollView(this);   // a long message on a low screen
        all.setFillViewport(true);
        all.setBackgroundColor(Look.GROUND);
        LinearLayout middle = new LinearLayout(this);
        middle.setGravity(Gravity.CENTER);
        middle.addView(box, new LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        all.addView(middle);
        setContentView(all);
        say("");
        if (state != null) return;   // the launcher or the game lies over this one, and its result is still to come
        leftover();
        new Thread(() -> Report.exits(this)).start();
        if (devDisc()) startActivityForResult(GameActivity.intent(this, null, null), GAME);
        else launcher();
    }

    private TextView line(float size, int ink) {
        TextView t = new TextView(this);
        t.setTextSize(size);
        t.setTextColor(ink);
        t.setGravity(Gravity.CENTER);
        return t;
    }

    private void add(View v, int wide, int high, int apart) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(wide, high);
        p.setMargins(0, look.px(apart), 0, look.px(apart));
        box.addView(v, p);
    }

    private void say(String what) {
        text.setText(what);
        box.setVisibility(what.isEmpty() ? View.INVISIBLE : View.VISIBLE);   // on the way to the launcher or the game: the ground alone
        go.setVisibility(View.GONE);
        choose.setVisibility(View.GONE);
    }

    /** What the player has to know or do before the launcher. */
    private void ask(String why) {
        say(why);
        boolean there = there();
        go.setVisibility(there ? View.VISIBLE : View.GONE);
        choose.setVisibility(View.VISIBLE);
        look.dress(choose, !there);               // green: what to do next
        (there ? go : choose).requestFocus();     // a controller's A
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
            ask("The launcher closed by itself. The log files in Android/data/" + getPackageName() + "/files say why.");
            text.postDelayed(() -> new Thread(() -> Report.exits(this)).start(), 2000);   // Android notes it a moment later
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
        b.setTextSize(18);
        look.dress(b, true);
        b.setOnClickListener(click);
        return b;
    }
}
