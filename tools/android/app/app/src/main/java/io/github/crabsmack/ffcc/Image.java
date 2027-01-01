package io.github.crabsmack.ffcc;

import android.content.Context;
import android.os.ParcelFileDescriptor;

import java.io.Closeable;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;

/** A compressed disc image (RVZ, WIA, GCZ, CISO), read as the plain disc in it (port/compat/linux/android_disc.h, in libdisc.so). */
final class Image implements Closeable, Refill.Disc_ {
    private static boolean loaded;

    /** Once in a process, before anything native here. */
    private static synchronized void load(Context c) throws IOException {
        if (loaded) return;
        File dir = new File(c.getFilesDir(), "reader");
        dir.mkdirs();
        try (InputStream in = c.getAssets().open("refill.txt")) {
            System.load(Refill.reader(Refill.all(in, 64 << 20), c.getAssets()::open, dir).getPath());
        } catch (UnsatisfiedLinkError e) {
            throw new IOException(e);
        }
        loaded = true;
    }

    /** What it holds can't be read. */
    static final class Damaged extends IOException {
    }

    private static native long nativeOpen(int fd, boolean inOrder);
    private static native long nativeSize(long h);
    private static native int nativeRead(long h, long at, byte[] to, int off, int n);
    private static native void nativeClose(long h);

    private final long h;

    Image(Context c, ParcelFileDescriptor f, boolean inOrder) throws IOException {
        load(c);
        h = nativeOpen(f.getFd(), inOrder);
        if (h == 0) throw new Damaged();
    }

    long size() {
        return nativeSize(h);
    }

    int read(long at, byte[] to, int off, int n) throws IOException {
        int got = nativeRead(h, at, to, off, n);
        if (got < 0) throw new Damaged();
        return got;
    }

    @Override
    public int read(ByteBuffer to, long at) throws IOException {
        int got = read(at, to.array(), to.arrayOffset() + to.position(), to.remaining());
        to.position(to.position() + got);
        return got;
    }

    @Override
    public void close() {
        nativeClose(h);
    }
}
