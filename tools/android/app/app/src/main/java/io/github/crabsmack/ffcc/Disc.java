package io.github.crabsmack.ffcc;

import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.provider.OpenableColumns;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;

/** The player's disc image, by the address Android's file picker gives it. */
final class Disc {
    interface Progress {
        void at(int percent);
    }

    private Disc() {}

    /** Null when it is the USA disc, else why not, for the player. The game checks it once more (port/main.cpp check_disc). */
    static String check(Context c, Uri uri, Progress progress) {
        long t0 = SystemClock.elapsedRealtime();
        try (ParcelFileDescriptor f = c.getContentResolver().openFileDescriptor(uri, "r")) {
            if (f == null) return "This file can't be opened.";
            try {
                Os.lseek(f.getFileDescriptor(), 0, OsConstants.SEEK_SET);
            } catch (ErrnoException e) {   // an online folder hands out a stream: the game reads all over the disc
                return "This file isn't on the phone itself. Copy it to the phone's storage, then choose it there.";
            }
            byte[] head = new byte[HEAD];
            String why = head(f, head) < HEAD ? "This isn't a GameCube disc image." : ofFile(head);
            if (why != null) return why;
            MessageDigest sha = MessageDigest.getInstance("SHA-1");
            if (compressed(f)) {
                try (Image image = new Image(c, f, true)) {
                    why = image.read(0, head, 0, HEAD) < HEAD ? CHANGED : ofHeader(head);
                    if (why == null && image.size() != BuildConfig.DISC_SIZE) why = CHANGED;
                    if (why != null) return why;
                    hash(sha, image::read, progress);
                }
            } else {
                why = ofHeader(head);
                if (why != null) return why;
                long size = f.getStatSize();
                if (size != BuildConfig.DISC_SIZE)
                    return size < BuildConfig.DISC_SIZE ? DAMAGED : CHANGED;
                hash(sha, new FileInputStream(f.getFileDescriptor()).getChannel()::read, progress);
            }
            StringBuilder hex = new StringBuilder();
            for (byte b : sha.digest()) hex.append(String.format("%02x", b));
            if (!hex.toString().equals(BuildConfig.DISC_SHA1)) return CHANGED;
            // the game's own record of a checked disc, so that it doesn't read the whole disc again
            File user = new File(GameActivity.files(c), "user");
            user.mkdirs();
            try (FileOutputStream out = new FileOutputStream(new File(user, "disc-sha1.txt"))) {
                String line = uri + "|" + f.getStatSize() + "|" + Os.fstat(f.getFileDescriptor()).st_mtime + " " + hex;
                out.write(line.getBytes(StandardCharsets.UTF_8));
            }
            Log.i("ffcc", "disc checked in " + (SystemClock.elapsedRealtime() - t0) / 1000.0 + " s");
            return null;
        } catch (Image.Damaged e) {
            return DAMAGED;
        } catch (IOException | SecurityException | ErrnoException | NoSuchAlgorithmException e) {
            return "This file can't be read.";
        } catch (RuntimeException | OutOfMemoryError e) {   // the app that holds the file failed
            Report.failed(c, e);
            return "This file can't be read. Copy it to the phone's storage, then choose it there.";
        }
    }

    private static void hash(MessageDigest sha, Refill.Disc_ disc, Progress progress) throws IOException {
        ByteBuffer buf = ByteBuffer.wrap(new byte[1 << 20]);
        int shown = -1;
        for (long at = 0; at < BuildConfig.DISC_SIZE; ) {
            buf.clear();
            int n = disc.read(buf, at);
            if (n <= 0) throw new EOFException("the disc image ends early");
            sha.update(buf.array(), 0, n);
            at += n;
            int percent = (int) (at * 100 / BuildConfig.DISC_SIZE);
            if (percent != shown) progress.at(shown = percent);
        }
    }

    private static final int HEAD = 0x400;

    private static int head(ParcelFileDescriptor f, byte[] to) throws IOException {
        FileChannel in = new FileInputStream(f.getFileDescriptor()).getChannel();
        ByteBuffer b = ByteBuffer.wrap(to);
        for (int n; b.hasRemaining() && (n = in.read(b, b.position())) > 0; );
        return b.position();
    }

    /** It doesn't begin as a GameCube disc does. */
    static boolean compressed(ParcelFileDescriptor f) throws IOException {
        byte[] h = new byte[HEAD];
        return head(f, h) == HEAD && !disc(h);
    }

    private static boolean disc(byte[] h) {
        return (h[0x1C] & 0xFF) == 0xC2 && h[0x1D] == 0x33 && (h[0x1E] & 0xFF) == 0x9F && h[0x1F] == 0x3D;
    }

    private static final String DAMAGED = "This disc image is incomplete or damaged. Copy it to the phone again.";
    private static final String CHANGED = "This disc image isn't an exact copy of the USA disc.";

    private static String ofFile(byte[] h) {
        String id = new String(h, 0, 6, StandardCharsets.ISO_8859_1);
        if (new String(h, 0x200, 4, StandardCharsets.ISO_8859_1).equals("NKIT")) return "NKit images don't hold the whole disc. Convert it to a plain .iso first.";
        if (id.startsWith("PK") || id.startsWith("7z") || id.startsWith("Rar")) return "This is an archive. Unpack it and choose the disc image inside.";
        return disc(h) || id.startsWith("RVZ\1") || id.startsWith("WIA\1") || id.startsWith("CISO") || id.startsWith("\1\300\13\261")
                ? null : "This isn't a GameCube disc image.";
    }

    private static String ofHeader(byte[] h) {
        String id = new String(h, 0, 6, StandardCharsets.ISO_8859_1);
        if (!disc(h)) return "This isn't a GameCube disc image.";
        if (id.startsWith("GCCJ")) return "This is the Japanese disc. The game needs the USA disc.";
        if (id.startsWith("GCCP")) return "This is the European disc. The game needs the USA disc.";
        return id.equals("GCCE01") ? null : "This is a different game's disc.";
    }

    /** Whether a remembered disc is still there. */
    static boolean opens(Context c, Uri uri) {
        try (ParcelFileDescriptor f = c.getContentResolver().openFileDescriptor(uri, "r")) {
            return f != null && f.getStatSize() > 0;
        } catch (IOException | RuntimeException e) {
            return false;
        }
    }

    static String name(Context c, Uri uri) {
        try (Cursor q = c.getContentResolver().query(uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (q != null && q.moveToFirst() && q.getString(0) != null) return q.getString(0);
        } catch (RuntimeException e) {
            // a name is only shown
        }
        return "";
    }
}
