package com.dotd.game;

import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;

/**
 * Thread-safe HTTPS/HTTP fetcher called from C++ pack_cache background worker threads via JNI.
 * Uses Android's HttpURLConnection (TLS 1.3, system CA roots, HTTP/2 pooling, clean redirects).
 */
public final class DotdPackHttp {
    private static final String TAG = "DotD";
    private static final int CONNECT_TIMEOUT_MS = 10000;
    private static final int READ_TIMEOUT_MS = 20000;
    private static final int STREAM_CHUNK_BYTES = 65536;

    // Implemented in platform/sdl/android_bridge.cpp -> pack_cache::OnHttpChunk().
    private static native boolean nativeOnChunk(long ctxPtr, byte[] buf, int len);

    private DotdPackHttp() {}

    private static HttpURLConnection openGet(String urlStr) throws Exception {
        URL url = new URL(urlStr);
        HttpURLConnection conn = (HttpURLConnection) url.openConnection();
        conn.setRequestMethod("GET");
        conn.setConnectTimeout(CONNECT_TIMEOUT_MS);
        conn.setReadTimeout(READ_TIMEOUT_MS);
        conn.setInstanceFollowRedirects(true);
        conn.setUseCaches(false);
        conn.setRequestProperty("Accept-Encoding", "identity");
        return conn;
    }

    /**
     * Downloads a small/medium resource (manifest.json, usrdir.manifest, or a <=4 MB stream part) into a byte[].
     * Writes HTTP status code into statusOut[0] (0 on transport error). Returns null on error.
     */
    public static byte[] fetchBytes(String urlStr, int[] statusOut) {
        if (statusOut != null && statusOut.length > 0) statusOut[0] = 0;
        HttpURLConnection conn = null;
        try {
            conn = openGet(urlStr);
            int code = conn.getResponseCode();
            if (statusOut != null && statusOut.length > 0) statusOut[0] = code;
            if (code != 200) return null;
            int contentLen = conn.getContentLength();
            ByteArrayOutputStream baos = new ByteArrayOutputStream(contentLen > 0 ? contentLen : 65536);
            try (InputStream in = conn.getInputStream()) {
                byte[] buf = new byte[STREAM_CHUNK_BYTES];
                int n;
                while ((n = in.read(buf)) >= 0) {
                    if (n > 0) baos.write(buf, 0, n);
                }
            }
            return baos.toByteArray();
        } catch (Exception e) {
            Log.w(TAG, "DotdPackHttp.fetchBytes failed (" + urlStr + "): " + e.getMessage());
            return null;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }

    /**
     * Streams a potentially large stream part (up to 16 MB) directly into C++ in 64 KB chunks via nativeOnChunk().
     * Avoids large Java heap allocations and allows immediate early-stop if C++ finishes its slice or pauses.
     */
    public static boolean streamToNative(String urlStr, long ctxPtr, int[] statusOut) {
        if (statusOut != null && statusOut.length > 0) statusOut[0] = 0;
        HttpURLConnection conn = null;
        try {
            conn = openGet(urlStr);
            int code = conn.getResponseCode();
            if (statusOut != null && statusOut.length > 0) statusOut[0] = code;
            if (code != 200) return false;
            try (InputStream in = conn.getInputStream()) {
                byte[] buf = new byte[STREAM_CHUNK_BYTES];
                int n;
                while ((n = in.read(buf)) >= 0) {
                    if (n == 0) continue;
                    if (!nativeOnChunk(ctxPtr, buf, n)) {
                        // Early cancel requested by native (slice done, pause, or error)
                        return false;
                    }
                }
            }
            return true;
        } catch (Exception e) {
            Log.w(TAG, "DotdPackHttp.streamToNative failed (" + urlStr + "): " + e.getMessage());
            return false;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }
}
