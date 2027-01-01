package io.github.crabsmack.ffcc;

import android.content.Context;
import android.net.Uri;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/** The player's save, a copy out through Android's own picker: no file manager may open the app's folder. In: the launcher's Import. */
final class Saves {
    static final String NAME = "01-GCCE-FFCC.gci";

    private Saves() {}

    /** A copy to the place the player chose. Null, or why not. */
    static String copyTo(Context c, Uri uri) {
        File save = new File(GameActivity.files(c), "user/USA/Card A/" + NAME);
        try (InputStream in = new FileInputStream(save); OutputStream out = c.getContentResolver().openOutputStream(uri, "wt")) {
            out.write(Refill.all(in, 17 << 20));
            return null;
        } catch (IOException | RuntimeException e) {
            Log.w("ffcc", "save", e);
            return "The copy couldn't be written.";
        }
    }
}
