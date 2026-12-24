package org.sailfishos.nativequick;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.Map;

/**
 * Bidirectional clipboard bridge between Android's ClipboardManager and Sailfish Lipstick's
 * Wayland selection (QGuiApplication::clipboard() / QWaylandCompositor::overrideSelection()).
 *
 * Wire format (both directions): [int32 big-endian byte length][UTF-8 bytes]
 */
final class HostClipboard implements AutoCloseable {
    private static final String TAG = QuickActivity.TAG;
    private static final int MAX_CLIP_BYTES = 512 * 1024;

    private final Context context;
    private final ClipboardManager clipboard;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final Object writeLock = new Object();

    private volatile LocalSocket activeClient;
    private volatile boolean closing;
    private volatile String lastSyncedText = "";
    private volatile long suppressListenerUntilMs;

    private final ClipboardManager.OnPrimaryClipChangedListener clipListener = () -> {
        if (closing) return;
        if (SystemClock.uptimeMillis() < suppressListenerUntilMs) return;
        syncFromAndroidInternal(false);
    };

    HostClipboard(Context context, File work, Map<String, String> env) throws IOException {
        this.context = context.getApplicationContext();
        this.clipboard = (ClipboardManager) this.context.getSystemService(Context.CLIPBOARD_SERVICE);

        String sockPath = new File(work, "clip-bridge").getPath();
        try {
            bound.bind(new LocalSocketAddress(sockPath, LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            bound.close();
            throw e;
        }
        env.put("SFOS_CLIP_BRIDGE", sockPath);

        if (clipboard != null) {
            mainHandler.post(() -> {
                if (!closing) {
                    try { clipboard.addPrimaryClipChangedListener(clipListener); }
                    catch (Throwable ignored) {}
                }
            });
        }

        new Thread(this::acceptLoop, "SailfishClipBridge").start();
        Log.i(TAG, "SFOS_CLIP_BRIDGE=listening");
    }

    /**
     * Android 10+ restricts ClipboardManager.getPrimaryClip() until the Activity holds window focus.
     * Call this when QuickActivity regains window focus so text copied in other Android apps
     * immediately syncs into Sailfish.
     */
    void syncFromAndroid() {
        if (closing || clipboard == null) return;
        mainHandler.postDelayed(() -> {
            if (!closing) syncFromAndroidInternal(false);
        }, 60L);
    }

    private void syncFromAndroidInternal(boolean force) {
        if (closing || clipboard == null) return;
        String text = null;
        try {
            if (!clipboard.hasPrimaryClip()) return;
            ClipData clip = clipboard.getPrimaryClip();
            if (clip == null || clip.getItemCount() <= 0) return;
            CharSequence cs = clip.getItemAt(0).coerceToText(context);
            if (cs != null) text = cs.toString();
        } catch (Throwable ignored) {
            return;
        }
        if (text == null || text.isEmpty()) return;
        if (!force && text.equals(lastSyncedText)) return;
        lastSyncedText = text;
        sendToSailfish(text);
    }

    private void sendToSailfish(String text) {
        LocalSocket client = activeClient;
        if (client == null || closing || text == null || text.isEmpty()) return;
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        if (bytes.length == 0 || bytes.length > MAX_CLIP_BYTES) return;
        synchronized (writeLock) {
            if (activeClient != client || closing) return;
            try {
                DataOutputStream out = new DataOutputStream(client.getOutputStream());
                out.writeInt(bytes.length);
                out.write(bytes);
                out.flush();
            } catch (IOException ignored) {
                activeClient = null;
            }
        }
    }

    private void applyToAndroid(String text) {
        if (closing || clipboard == null || text == null || text.isEmpty()) return;
        if (text.equals(lastSyncedText)) return;
        lastSyncedText = text;
        suppressListenerUntilMs = SystemClock.uptimeMillis() + 600L;
        mainHandler.post(() -> {
            if (closing) return;
            try {
                suppressListenerUntilMs = SystemClock.uptimeMillis() + 600L;
                clipboard.setPrimaryClip(ClipData.newPlainText("Sailfish", text));
            } catch (Throwable t) {
                Log.w(TAG, "写入 Android 剪贴板失败", t);
            }
        });
    }

    private void acceptLoop() {
        while (!closing) {
            LocalSocket client;
            try {
                client = server.accept();
            } catch (IOException e) {
                break;
            }
            LocalSocket prev;
            synchronized (writeLock) {
                prev = activeClient;
                activeClient = client;
            }
            if (prev != null) {
                try { prev.close(); } catch (IOException ignored) {}
            }
            // Push current Android clipboard into Sailfish on connect (when focused).
            mainHandler.post(() -> {
                if (!closing) syncFromAndroidInternal(true);
            });
            try (DataInputStream in = new DataInputStream(client.getInputStream())) {
                while (!closing) {
                    int len = in.readInt();
                    if (len <= 0 || len > MAX_CLIP_BYTES) break;
                    byte[] buf = new byte[len];
                    in.readFully(buf);
                    String text = new String(buf, StandardCharsets.UTF_8);
                    applyToAndroid(text);
                }
            } catch (IOException ignored) {
            } finally {
                synchronized (writeLock) {
                    if (activeClient == client) activeClient = null;
                }
                try { client.close(); } catch (IOException ignored) {}
            }
        }
    }

    @Override public void close() {
        closing = true;
        if (clipboard != null) {
            mainHandler.post(() -> {
                try { clipboard.removePrimaryClipChangedListener(clipListener); }
                catch (Throwable ignored) {}
            });
        }
        LocalSocket client;
        synchronized (writeLock) {
            client = activeClient;
            activeClient = null;
        }
        if (client != null) {
            try { client.close(); } catch (IOException ignored) {}
        }
        try { server.close(); } catch (IOException ignored) {}
        try { bound.close(); } catch (IOException ignored) {}
    }
}
