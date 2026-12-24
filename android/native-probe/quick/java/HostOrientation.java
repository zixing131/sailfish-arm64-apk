package org.sailfishos.nativequick;

import android.content.ContentResolver;
import android.content.Context;
import android.database.ContentObserver;
import android.hardware.SensorManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.view.OrientationEventListener;

import java.io.File;
import java.io.IOException;
import java.util.Map;

/**
 * Bridges Android physical orientation and the Android system auto-rotation setting
 * (Settings.System.ACCELEROMETER_ROTATION) to Sailfish Lipstick over a local AF_UNIX socket.
 *
 * Wire format: 1 byte per update:
 *   bits 0..3: Qt::ScreenOrientation (1=Portrait, 2=Landscape, 4=InvertedPortrait, 8=InvertedLandscape)
 *   bit  7:    1 when Android auto-rotation is enabled, 0 when locked.
 */
final class HostOrientation implements AutoCloseable {
    private static final String TAG = QuickActivity.TAG;
    private static final int QT_PORTRAIT = 1;
    private static final int QT_LANDSCAPE = 2;
    private static final int QT_INVERTED_PORTRAIT = 4;
    private static final int QT_INVERTED_LANDSCAPE = 8;
    private static final int FLAG_AUTO_ROTATE = 0x80;
    private static final long DEBOUNCE_MS = 180L;

    private final Context context;
    private final ContentResolver resolver;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final Object lock = new Object();

    private volatile LocalSocket activeClient;
    private volatile boolean closing;
    private volatile boolean resumed;
    private volatile boolean autoRotateEnabled;
    private volatile int currentOrient = QT_PORTRAIT;
    private int pendingOrient = QT_PORTRAIT;
    private long pendingSinceMs;
    private int lastSentByte = -1;

    private final OrientationEventListener sensorListener;
    private final ContentObserver settingObserver;

    HostOrientation(Context context, File work, Map<String, String> env) throws IOException {
        this.context = context.getApplicationContext();
        this.resolver = this.context.getContentResolver();

        String sockPath = new File(work, "orient-bridge").getPath();
        try {
            bound.bind(new LocalSocketAddress(sockPath, LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            bound.close();
            throw e;
        }
        env.put("SFOS_ORIENT_BRIDGE", sockPath);

        this.autoRotateEnabled = readAutoRotateSetting();
        this.currentOrient = QT_PORTRAIT;

        this.sensorListener = new OrientationEventListener(this.context, SensorManager.SENSOR_DELAY_NORMAL) {
            @Override public void onOrientationChanged(int degrees) {
                if (closing || !autoRotateEnabled || degrees == ORIENTATION_UNKNOWN) return;
                int mapped = mapDegreesWithHysteresis(degrees, currentOrient);
                if (mapped == currentOrient) {
                    pendingOrient = currentOrient;
                    pendingSinceMs = 0L;
                    return;
                }
                long now = SystemClock.uptimeMillis();
                if (mapped != pendingOrient) {
                    pendingOrient = mapped;
                    pendingSinceMs = now;
                    return;
                }
                if (now - pendingSinceMs >= DEBOUNCE_MS) {
                    currentOrient = mapped;
                    pendingSinceMs = 0L;
                    pushState(false);
                }
            }
        };

        this.settingObserver = new ContentObserver(mainHandler) {
            @Override public void onChange(boolean selfChange) {
                refreshSettingAndSensor();
            }
        };
        try {
            resolver.registerContentObserver(
                    Settings.System.getUriFor(Settings.System.ACCELEROMETER_ROTATION),
                    false, settingObserver);
        } catch (Throwable t) {
            Log.w(TAG, "无法监听 Android 自动旋转开关", t);
        }

        new Thread(this::acceptLoop, "SailfishOrientBridge").start();
        Log.i(TAG, "SFOS_ORIENT_BRIDGE=listening auto=" + (autoRotateEnabled ? 1 : 0));
    }

    private boolean readAutoRotateSetting() {
        try {
            return Settings.System.getInt(resolver, Settings.System.ACCELEROMETER_ROTATION, 0) != 0;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * Maps Android OrientationEventListener clockwise angle (0..359) to Qt::ScreenOrientation
     * matching LipstickCompositor::setScreenOrientationFromSensor():
     *   0 deg   (top up)    -> Portrait (1)
     *   270 deg (right up, 90 CCW standard landscape) -> Landscape (2)
     *   90 deg  (left up,  90 CW  reverse landscape)  -> InvertedLandscape (8)
     *   180 deg (top down)  -> InvertedPortrait (4)
     * Uses +/-25 deg hysteresis zones around 45/135/225/315 to prevent jitter.
     */
    private static int mapDegreesWithHysteresis(int degrees, int prev) {
        int d = degrees % 360;
        if (d < 0) d += 360;
        if (d >= 335 || d <= 25) return QT_PORTRAIT;
        if (d >= 245 && d <= 295) return QT_LANDSCAPE;
        if (d >= 65 && d <= 115) return QT_INVERTED_LANDSCAPE;
        if (d >= 155 && d <= 205) return QT_INVERTED_PORTRAIT;
        return prev;
    }

    void setResumed(boolean active) {
        resumed = active;
        mainHandler.post(this::refreshSettingAndSensor);
    }

    private void refreshSettingAndSensor() {
        if (closing) return;
        boolean enabled = readAutoRotateSetting();
        boolean changed = (enabled != autoRotateEnabled);
        autoRotateEnabled = enabled;
        if (!enabled) {
            currentOrient = QT_PORTRAIT;
            pendingOrient = QT_PORTRAIT;
            pendingSinceMs = 0L;
        }
        try {
            if (resumed && autoRotateEnabled && sensorListener.canDetectOrientation()) {
                sensorListener.enable();
            } else {
                sensorListener.disable();
            }
        } catch (Throwable ignored) {}
        if (changed) {
            Log.i(TAG, "SFOS_ORIENT_AUTO=" + (autoRotateEnabled ? 1 : 0));
        }
        pushState(changed);
    }

    private void pushState(boolean force) {
        int orient = autoRotateEnabled ? currentOrient : QT_PORTRAIT;
        int wire = (autoRotateEnabled ? FLAG_AUTO_ROTATE : 0) | (orient & 0x0F);
        synchronized (lock) {
            if (!force && wire == lastSentByte) return;
            LocalSocket client = activeClient;
            if (client == null || closing) return;
            try {
                client.getOutputStream().write(wire);
                client.getOutputStream().flush();
                lastSentByte = wire;
            } catch (IOException ignored) {
                activeClient = null;
                lastSentByte = -1;
            }
        }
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
            synchronized (lock) {
                prev = activeClient;
                activeClient = client;
                lastSentByte = -1;
            }
            if (prev != null) {
                try { prev.close(); } catch (IOException ignored) {}
            }
            pushState(true);
            try {
                // Keep socket open until peer disconnects.
                while (!closing && client.getInputStream().read() >= 0) {
                    // No upstream commands currently required.
                }
            } catch (IOException ignored) {
            } finally {
                synchronized (lock) {
                    if (activeClient == client) activeClient = null;
                }
                try { client.close(); } catch (IOException ignored) {}
            }
        }
    }

    @Override public void close() {
        closing = true;
        mainHandler.post(() -> {
            try { sensorListener.disable(); } catch (Throwable ignored) {}
            try { resolver.unregisterContentObserver(settingObserver); } catch (Throwable ignored) {}
        });
        LocalSocket client;
        synchronized (lock) {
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
