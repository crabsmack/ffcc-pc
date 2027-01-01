package io.github.crabsmack.ffcc;

import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;

/**
 * The game's library and its list of shaders, completed from the player's disc: the package holds them with the disc's bytes blanked out, and
 * refill.txt (tools/port/package.py write_table) says where each run of them is on the disc. Plain Java, so that
 * tools/port/package_android.py runs this same class on the PC to check a package.
 */
final class Refill {
    interface Files_ {
        InputStream open(String name) throws IOException;
    }

    /** The disc's bytes at a place, as FileChannel.read. */
    interface Disc_ {
        int read(ByteBuffer to, long at) throws IOException;
    }

    /** The disc's bytes don't make the build's file. */
    static final class Mismatch extends IOException {
        Mismatch(String name) {
            super(name + " isn't the build's after its refill");
        }
    }

    private static final String DONE = "refill.done";   // written once every file is in place

    private Refill() {}

    /** The whole stream; null when it is longer than most. */
    static byte[] all(InputStream in, int most) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[1 << 16];
        for (int n; (n = in.read(buf)) > 0; ) {
            out.write(buf, 0, n);
            if (out.size() > most) return null;
        }
        return out.toByteArray();
    }

    /** The rest the game reads beside its library, copied as it is: which release this is; the sections online play compares. */
    private static final String[] PLAIN = { "manifest.json", "ffcc.ranges" };

    private static byte[] plain(Files_ from, String name) {
        try (InputStream in = from.open(name)) {
            return all(in, 16 << 20);
        } catch (IOException e) {
            return null;   // a test build has no manifest
        }
    }

    /** What marks the files as this version's: the table and the manifest. */
    private static byte[] stamp(byte[] table, Files_ from) {
        byte[] m = plain(from, PLAIN[0]);
        return (sha256(table) + (m != null ? sha256(m) : "")).getBytes(StandardCharsets.US_ASCII);
    }

    static boolean done(byte[] table, Files_ from, File dir) {
        try {
            return Arrays.equals(Files.readAllBytes(new File(dir, DONE).toPath()), stamp(table, from));
        } catch (IOException e) {
            return false;
        }
    }

    /** What reads compressed disc images (Image). It is needed before the disc can be read, and all it shares with the disc are runs of zeros. */
    static final String READER = "libdisc.so";

    /** The disc reader into dir, without the disc. */
    static File reader(byte[] table, Files_ from, File dir) throws IOException {
        File to = new File(dir, READER);
        rows(table, READER, from, (b, at) -> {
            int n = b.remaining();
            b.put(new byte[n]);
            return n;
        }, dir);
        return to;
    }

    /** Every file of the table into dir. The disc may be null when the table takes nothing from it (a test build's). */
    static void fill(byte[] table, Files_ from, Disc_ disc, File dir) throws IOException {
        Files.deleteIfExists(new File(dir, DONE).toPath());
        rows(table, null, from, disc, dir);
        for (String name : PLAIN) {
            byte[] b = plain(from, name);
            if (b != null) Files.write(new File(dir, name).toPath(), b);
            else Files.deleteIfExists(new File(dir, name).toPath());
        }
        Files.write(new File(dir, DONE).toPath(), stamp(table, from));
    }

    private static void rows(byte[] table, String only, Files_ from, Disc_ disc, File dir) throws IOException {
        String[] lines = new String(table, StandardCharsets.US_ASCII).split("\n");
        if (!lines[0].equals("ffcc-pc refill 1")) throw new IOException("refill.txt isn't a refill table");
        for (int i = 1; i < lines.length; ) {
            String[] f = lines[i++].split(" ", 6);
            if (!f[0].equals("file") || only != null && !f[5].equals(only)) continue;   // file SIZE SHA256 HOLLOW_SHA256 RUNS NAME
            byte[] b = new byte[Integer.parseInt(f[1])];
            try (DataInputStream in = new DataInputStream(from.open(f[5]))) {
                in.readFully(b);
            }
            for (int end = i + Integer.parseInt(f[4]); i < end; ++i) {   // run OFFSET LENGTH DISC_OFFSET
                String[] r = lines[i].split(" ");
                ByteBuffer to = ByteBuffer.wrap(b, Integer.parseInt(r[1]), Integer.parseInt(r[2]));
                for (long at = Long.parseLong(r[3]); to.hasRemaining(); ) {
                    int n = disc.read(to, at);
                    if (n <= 0) throw new EOFException("the disc image ends early");
                    at += n;
                }
            }
            if (!sha256(b).equals(f[2])) throw new Mismatch(f[5]);
            File to = new File(dir, f[5]), part = new File(dir, f[5] + ".part");
            Files.deleteIfExists(part.toPath());
            try (FileOutputStream out = new FileOutputStream(part)) {
                out.write(b);
                out.getFD().sync();
            }
            if (f[5].endsWith(".so")) part.setReadOnly();   // Android refuses to load code from a file that can still be written
            Files.move(part.toPath(), to.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
    }

    private static String sha256(byte[] b) {
        try {
            StringBuilder hex = new StringBuilder();
            for (byte x : MessageDigest.getInstance("SHA-256").digest(b)) hex.append(String.format("%02x", x));
            return hex.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    /** On the PC: PACKAGE DISC, filled where it lies. */
    public static void main(String[] a) throws IOException {
        File dir = new File(a[0]);
        byte[] table = Files.readAllBytes(new File(dir, "refill.txt").toPath());
        try (FileChannel disc = FileChannel.open(new File(a[1]).toPath(), StandardOpenOption.READ)) {
            Files_ from = name -> Files.newInputStream(new File(dir, name).toPath());
            File reader = reader(table, from, Files.createTempDirectory("refill").toFile());
            reader.setWritable(true);
            reader.delete();
            reader.getParentFile().delete();
            fill(table, from, disc::read, dir);
            System.out.println("refilled: " + done(table, from, dir));
        }
    }
}
