package io.github.crabsmack.ffcc;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.net.URL;

import javax.net.ssl.SSLParameters;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;

/**
 * HTTPS and TLS connections for the native side (port/compat/linux/android_net.cpp), by Android's own code: its list of
 * authorities, and the name in the certificate checked against the address. Nothing throws: `why` says what failed.
 */
final class Net {
    String why = "";
    int status;                 // http(): the answer's
    byte[] body = new byte[0];
    private Socket socket;

    private static String said(Exception e) {
        return e.getClass().getSimpleName() + (e.getMessage() != null ? ": " + e.getMessage() : "");
    }

    /** A connection to send() on and receive() from; tls false: this phone's own addresses only, the tests' server. */
    static Net open(String host, int port, boolean tls, int ms) {
        Net n = new Net();
        Socket plain = new Socket();
        try {
            plain.connect(new InetSocketAddress(host, port), ms);
            if (!tls && !plain.getInetAddress().isLoopbackAddress()) throw new IOException("not an encrypted address");
            plain.setTcpNoDelay(true);
            plain.setSoTimeout(ms);
            n.socket = plain;
            if (tls) {
                SSLSocket s = (SSLSocket) ((SSLSocketFactory) SSLSocketFactory.getDefault()).createSocket(plain, host, port, true);
                SSLParameters p = s.getSSLParameters();
                p.setEndpointIdentificationAlgorithm("HTTPS");   // a bare TLS connection doesn't check the name by itself
                s.setSSLParameters(p);
                s.startHandshake();
                n.socket = s;
            }
        } catch (Exception e) {
            n.why = said(e);
            try {
                plain.close();
            } catch (IOException ignored) {
            }
        }
        return n;
    }

    /** How many bytes came within ms: 0 none yet, -1 the connection's end. */
    int receive(byte[] into, int ms) {
        try {
            socket.setSoTimeout(Math.max(1, ms));
            return socket.getInputStream().read(into);
        } catch (SocketTimeoutException e) {
            return 0;
        } catch (Exception e) {
            why = said(e);
            return -1;
        }
    }

    boolean send(byte[] what) {
        try {
            socket.getOutputStream().write(what);
            return true;
        } catch (Exception e) {
            why = said(e);
            return false;
        }
    }

    void close() {
        try {
            socket.close();
        } catch (Exception ignored) {
        }
    }

    /** A GET, or a POST when there is something to post. */
    static Net http(String url, byte[] post, String type, String agent, int ms) {
        Net n = new Net();
        HttpURLConnection c = null;
        try {
            c = (HttpURLConnection) new URL(url).openConnection();
            c.setConnectTimeout(ms / 2);
            c.setReadTimeout(ms);
            c.setUseCaches(false);
            c.setRequestProperty("User-Agent", agent);
            if (post.length > 0) {
                c.setDoOutput(true);
                c.setRequestProperty("Content-Type", type);
                c.setFixedLengthStreamingMode(post.length);
                c.getOutputStream().write(post);
            }
            n.status = c.getResponseCode();
            InputStream in = n.status >= 400 ? c.getErrorStream() : c.getInputStream();
            if (in != null) {
                ByteArrayOutputStream all = new ByteArrayOutputStream();
                byte[] b = new byte[16384];
                for (int got; (got = in.read(b)) > 0; ) all.write(b, 0, got);
                n.body = all.toByteArray();
            }
        } catch (Exception e) {
            n.status = 0;
            n.why = said(e);
        } finally {
            if (c != null) c.disconnect();
        }
        return n;
    }
}
