package org.sailfishos.nativequick;

import android.app.Activity;
import android.content.Intent;
import android.provider.Settings;
import android.os.SystemClock;
import android.graphics.Color;
import android.os.Bundle;
import android.util.Log;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.TextView;

import java.io.BufferedInputStream;
import java.io.BufferedReader;
import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import org.sailfishos.vmprobe.NativeTouch;
import java.util.concurrent.Semaphore;
import java.util.concurrent.TimeUnit;

public final class QuickActivity extends Activity implements Choreographer.FrameCallback {
    static final String TAG = "SailfishQuick";
    static final String ACTION_SOFTWARE = "org.sailfishos.nativequick.ACTION_SOFTWARE";
    // A recreated Activity can start before its predecessor has finished closing dconf and audio.
    private static final Semaphore sessionLease = new Semaphore(1);
    private NativeTouch touch;
    private final Thread session = new Thread(this::serve, TAG);
    volatile Process child;
    volatile File sessionWork;
    static boolean deviceChecks;
    static DisplayPolicy checkDisplay;
    volatile ProcessBuilder checkRuntime;
    final StringBuffer checkTouches = new StringBuffer();
    volatile NativeAudio audio;
    volatile HostCamera camera;
    private volatile HostVideos videos;
    private volatile HostNetwork network;
    private volatile HostBluetooth bluetooth;
    private volatile HostLocation location;
    private volatile HostOrientation orientation;
    private volatile HostClipboard clipboard;
    private volatile long lastRelease;
    private long nextMove;
    private volatile boolean resumed;
    private boolean pairedRequested, pendingSoftware;
    private long lastCameraPermAsk, lastBtPermAsk, lastLocPermAsk;
    private volatile boolean focused;
    private volatile boolean closing;
    private volatile boolean vsyncPosted;
    private volatile int idleTicks;
    QuickSurface screen;
    private TextView status;
    Button retry;
    private android.app.AlertDialog exitDialog;
    private boolean desktop, testPackage;
    private DisplayPolicy displayPolicy;
    private int gestureInset, preferredRefreshMhz = 120000;
    private float lastBackTouchY = -1f, lastTouchDownY = -1f;
    private long lastTouchDownTime;
    private String sfosCutouts = "", sfosRoundedCorners = "";
    private volatile int keyguard = 1;

    private void syncForegroundSurface() {
        if (!desktop) return;
        keyguard = 1;
        if (retry != null) {
            retry.setVisibility(android.view.View.VISIBLE);
            status.setVisibility(android.view.View.GONE);
            screen.setVisibility(android.view.View.INVISIBLE);
        } else {
            screen.setVisibility(android.view.View.VISIBLE);
            if (child != null && child.isAlive()) status.setVisibility(android.view.View.GONE);
        }
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        var layout = new FrameLayout(this);
        testPackage = new File(getApplicationInfo().nativeLibraryDir, "libsf_networkcheck.so").isFile();
        desktop = getPackageName().equals("org.sailfishos.nativedesktop") || getPackageName().equals("org.sailfishos.nativechecks");
        layout.setFitsSystemWindows(!desktop);
        if (desktop) {
            if (android.os.Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);
            var attrs = getWindow().getAttributes();
            attrs.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
            getWindow().setAttributes(attrs);
        }
        displayPolicy = deviceChecks && checkDisplay != null ? checkDisplay : DisplayPolicy.load(this);
        var metrics = getWindowManager().getCurrentWindowMetrics();
        var bounds = displayPolicy.viewport(metrics);
        if (desktop) {
            var window = metrics.getBounds();
            int bottom = window.height() - bounds.bottom;
            layout.setPadding(bounds.left, bounds.top, window.width() - bounds.right, bottom);
            var insets = metrics.getWindowInsets();
            var gestures = insets.getInsetsIgnoringVisibility(WindowInsets.Type.mandatorySystemGestures());
            gestureInset = Math.max(0, Math.max(gestures.top - bounds.top, gestures.bottom - bottom));
            var cutout = insets.getDisplayCutout();
            if (cutout != null) {
                var rects = new java.util.ArrayList<String>();
                for (var rect : cutout.getBoundingRects()) {
                    var clipped = new android.graphics.Rect(rect);
                    if (clipped.intersect(bounds) && clipped.width() > 0 && clipped.height() > 0) {
                        rects.add("[" + (clipped.left - bounds.left) + ", " + (clipped.top - bounds.top)
                                + ", " + clipped.width() + ", " + clipped.height() + "]");
                    }
                }
                if (!rects.isEmpty()) sfosCutouts = "[" + String.join(", ", rects) + "]";
            }
            if (android.os.Build.VERSION.SDK_INT >= 31) {
                var corners = new java.util.ArrayList<String>();
                int[] positions = {
                        android.view.RoundedCorner.POSITION_TOP_LEFT,
                        android.view.RoundedCorner.POSITION_TOP_RIGHT,
                        android.view.RoundedCorner.POSITION_BOTTOM_LEFT,
                        android.view.RoundedCorner.POSITION_BOTTOM_RIGHT
                };
                boolean[] atEdge = {
                        bounds.left == 0 && bounds.top == 0,
                        bounds.right == window.width() && bounds.top == 0,
                        bounds.left == 0 && bounds.bottom == window.height(),
                        bounds.right == window.width() && bounds.bottom == window.height()
                };
                for (int i = 0; i < positions.length; i++) {
                    if (!atEdge[i]) continue;
                    var rc = insets.getRoundedCorner(positions[i]);
                    if (rc != null && rc.getRadius() > 0) {
                        int r = rc.getRadius();
                        int cx = (i == 1 || i == 3) ? -r : r;
                        int cy = (i == 2 || i == 3) ? -r : r;
                        corners.add("[" + cx + ", " + cy + ", " + r + "]");
                    }
                }
                if (!corners.isEmpty()) sfosRoundedCorners = "[" + String.join(", ", corners) + "]";
            }
            Log.i(TAG, "SFOS_BOUNDS=" + bounds.toShortString() + " gestures=" + gestureInset
                    + " cutouts=" + sfosCutouts + " corners=" + sfosRoundedCorners);
        }
        screen = new QuickSurface(this, desktop ? bounds.width() : 360, desktop ? bounds.height() : 720, testPackage && !deviceChecks);
        screen.setTargetRefreshHz(preferredRefreshMhz / 1000f);
        touch = new NativeTouch(screen.canvasWidth, screen.canvasHeight);
        screen.setOnTouchListener((v, event) -> touch(event));
        layout.addView(screen, new FrameLayout.LayoutParams(-1, -1));
        status = new TextView(this);
        status.setGravity(Gravity.CENTER);
        status.setTextColor(Color.WHITE);
        status.setTextSize(16);
        status.setText(Tr.s("正在启动凤尾鱼…", "Starting Sailfish Native…"));
        var title = new FrameLayout.LayoutParams(-1, -2, Gravity.TOP);
        title.topMargin = Math.round(24 * getResources().getDisplayMetrics().density);
        layout.addView(status, title);
        setContentView(layout);
        if (desktop) {
            getWindow().getDecorView().addOnLayoutChangeListener((v, l, t, r, b, oldL, oldT, oldR, oldB) -> {
                if (r - l != oldR - oldL || b - t != oldB - oldT) applyGestureExclusion();
            });
            getWindow().getDecorView().post(this::applyGestureExclusion);
        }
        applyBars();
        // Grant the highest display mode group as the VRR upper ceiling (0..120/144 Hz) so OEM VRR
        // does not cap the app at 60 Hz; QuickSurface dynamically votes 120/144 Hz on touch/scroll
        // and releases to 0 (LTPO/60 Hz power-saving) when idle.
        var display = getDisplay();
        if (desktop && display != null) {
            var current = display.getMode();
            android.view.Display.Mode bestMode = current;
            float chosen = current.getRefreshRate();
            for (var mode : display.getSupportedModes()) {
                if (mode.getPhysicalWidth() != current.getPhysicalWidth()
                        || mode.getPhysicalHeight() != current.getPhysicalHeight()) continue;
                float hz = mode.getRefreshRate();
                if (hz <= 144.5f && hz > chosen + 0.5f) {
                    chosen = hz;
                    bestMode = mode;
                }
            }
            if (chosen > 0f) {
                preferredRefreshMhz = Math.round(chosen * 1000f);
                screen.setTargetRefreshHz(chosen);
                var attrs = getWindow().getAttributes();
                attrs.preferredDisplayModeId = bestMode.getModeId();
                attrs.preferredRefreshRate = chosen;
                getWindow().setAttributes(attrs);
                Log.i(TAG, "SFOS_DISPLAY_VRR id=" + bestMode.getModeId() + " max_hz=" + chosen);
            } else {
                preferredRefreshMhz = Math.round(current.getRefreshRate() * 1000f);
            }
        }
        if (android.os.Build.VERSION.SDK_INT >= 34) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                    new android.window.OnBackAnimationCallback() {
                        @Override public void onBackStarted(android.window.BackEvent backEvent) {
                            lastBackTouchY = backEvent != null ? backEvent.getTouchY() : -1f;
                        }
                        @Override public void onBackProgressed(android.window.BackEvent backEvent) {
                            if (backEvent != null) lastBackTouchY = backEvent.getTouchY();
                        }
                        @Override public void onBackCancelled() {
                            lastBackTouchY = -1f;
                        }
                        @Override public void onBackInvoked() {
                            handleBackEvent(lastBackTouchY);
                            lastBackTouchY = -1f;
                        }
                    });
        } else if (android.os.Build.VERSION.SDK_INT >= 33) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, () -> handleBackEvent(-1f));
        }
        if (ACTION_SOFTWARE.equals(getIntent().getAction())) pendingSoftware = true;
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if (intent != null && ACTION_SOFTWARE.equals(intent.getAction())) {
            pendingSoftware = true;
            if (videoForeground()) {
                pendingSoftware = false;
                SoftwareDialog.show(this);
            }
        }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        if (!SoftwareDialog.result(this, request, result, data)) super.onActivityResult(request, result, data);
    }

    @Override public void onResume() {
        super.onResume();
        if (desktop && !(deviceChecks && checkDisplay != null)) {
            var saved = DisplayPolicy.load(this);
            if (saved.fullscreen != displayPolicy.fullscreen || saved.visibleBars() != displayPolicy.visibleBars()) {
                recreate();
                return;
            }
            if (saved.blockBackGesture != displayPolicy.blockBackGesture
                    || saved.gestureInterceptPercent != displayPolicy.gestureInterceptPercent) {
                displayPolicy = saved;
                applyGestureExclusion();
            }
        }
        syncForegroundSurface();
        resumed = true;
        if (audio != null) audio.setResumed(true);
        if (network != null) network.refreshRadios();
        if (bluetooth != null) bluetooth.sendAdapterState();
        if (location != null) location.refreshState();
        if (orientation != null) orientation.setResumed(true);
        if (session.getState() == Thread.State.NEW) session.start();
        if (pendingSoftware && videoForeground()) {
            pendingSoftware = false;
            SoftwareDialog.show(this);
        }
        screen.onResume();
        if (desktop) touch.signal(false);
        idleTicks = 0;
        vsyncPosted = true;
        Choreographer.getInstance().postFrameCallback(this);
    }

    private void wakeVsync() {
        idleTicks = 0;
        if (!resumed || closing || vsyncPosted) return;
        vsyncPosted = true;
        runOnUiThread(() -> {
            if (!resumed || closing) { vsyncPosted = false; return; }
            Choreographer.getInstance().postFrameCallback(this);
        });
    }

    boolean videoForeground() {
        return resumed && focused && !closing;
    }

    boolean cameraForeground() {
        return videoForeground() && !deviceChecks
                && "org.sailfishos.nativedesktop".equals(getPackageName());
    }

    void askCameraPermission() {
        runOnUiThread(() -> {
            if (!cameraForeground()) return;
            long now = SystemClock.uptimeMillis();
            if (now - lastCameraPermAsk < 10_000) return;
            lastCameraPermAsk = now;
            requestPermissions(new String[]{android.Manifest.permission.CAMERA}, 1);
        });
    }

    boolean allowRecording(boolean microphone) {
        long tap = lastRelease;
        if (!cameraForeground() || testPackage || tap == 0 || SystemClock.uptimeMillis() - tap > 1500) return false;
        lastRelease = 0;
        if (!microphone || checkSelfPermission(android.Manifest.permission.RECORD_AUDIO)
                == android.content.pm.PackageManager.PERMISSION_GRANTED) return true;
        runOnUiThread(() -> {
            if (cameraForeground()) requestPermissions(new String[]{android.Manifest.permission.RECORD_AUDIO}, 3);
        });
        return false;
    }

    void requestBluetoothPermissions() {
        runOnUiThread(() -> {
            if (!videoForeground() || deviceChecks || testPackage) return;
            long now = SystemClock.uptimeMillis();
            if (now - lastBtPermAsk < 10_000) return;
            lastBtPermAsk = now;
            if (android.os.Build.VERSION.SDK_INT >= 31) {
                requestPermissions(new String[]{
                        android.Manifest.permission.BLUETOOTH_CONNECT,
                        android.Manifest.permission.BLUETOOTH_SCAN,
                        android.Manifest.permission.BLUETOOTH_ADVERTISE
                }, 4);
            } else {
                requestPermissions(new String[]{android.Manifest.permission.ACCESS_FINE_LOCATION}, 4);
            }
        });
    }

    void requestLocationPermissions() {
        runOnUiThread(() -> {
            if (!videoForeground() || deviceChecks || testPackage) return;
            long now = SystemClock.uptimeMillis();
            if (now - lastLocPermAsk < 10_000) return;
            lastLocPermAsk = now;
            requestPermissions(new String[]{
                    android.Manifest.permission.ACCESS_FINE_LOCATION,
                    android.Manifest.permission.ACCESS_COARSE_LOCATION
            }, 5);
        });
    }

    void setWindowBrightness(float fraction) {
        runOnUiThread(() -> {
            if (closing || isFinishing() || isDestroyed()) return;
            var lp = getWindow().getAttributes();
            lp.screenBrightness = fraction;
            getWindow().setAttributes(lp);
            Log.i(TAG, "SFOS_BRIGHTNESS=" + (fraction < 0f ? "auto" : String.valueOf(Math.round(fraction * 100f))));
        });
    }

    private void startSettingsWithFallback(String primaryAction, String fallbackAction) {
        try {
            startActivity(new Intent(primaryAction));
        } catch (android.content.ActivityNotFoundException | SecurityException e) {
            if (fallbackAction != null) {
                startActivity(new Intent(fallbackAction));
            } else {
                throw e;
            }
        }
    }

    private void openRadio(int message) {
        if (!resumed || !focused || closing || lastRelease == 0
                || SystemClock.uptimeMillis() - lastRelease > 2500) return;
        lastRelease = 0;
        if (deviceChecks || testPackage || !"org.sailfishos.nativedesktop".equals(getPackageName())) {
            Log.i(TAG, "SFOS_RADIO_TEST_BLOCKED=" + message);
            return;
        }
        try {
            if (message == -6) startSettingsWithFallback(Settings.Panel.ACTION_INTERNET_CONNECTIVITY, Settings.ACTION_WIRELESS_SETTINGS);
            else if (message == -2) startSettingsWithFallback(Settings.Panel.ACTION_WIFI, Settings.ACTION_WIFI_SETTINGS);
            else if (message == -4) startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS));
            else if (message == -7) startSettingsWithFallback(Settings.ACTION_AIRPLANE_MODE_SETTINGS, Settings.ACTION_WIRELESS_SETTINGS);
            else if (message == -8) {
                boolean hasLoc = checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION)
                        == android.content.pm.PackageManager.PERMISSION_GRANTED
                        || checkSelfPermission(android.Manifest.permission.ACCESS_COARSE_LOCATION)
                        == android.content.pm.PackageManager.PERMISSION_GRANTED;
                if (!hasLoc) requestLocationPermissions();
                else startActivity(new Intent(Settings.ACTION_LOCATION_SOURCE_SETTINGS));
            } else if (message == -9) startActivity(new Intent(Settings.ACTION_DISPLAY_SETTINGS));
            else if (android.os.Build.VERSION.SDK_INT >= 31 && HostNetwork.bluetooth(this) == 1)
                requestPermissions(new String[]{
                        android.Manifest.permission.BLUETOOTH_CONNECT,
                        android.Manifest.permission.BLUETOOTH_SCAN,
                        android.Manifest.permission.BLUETOOTH_ADVERTISE
                }, 2);
            else if (message == -5) {
                pairedRequested = true;
                if (network != null) network.pairedDevices(true);
            } else startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS));
        } catch (android.content.ActivityNotFoundException | SecurityException e) {
            android.widget.Toast.makeText(this, Tr.s("请在 Android 系统设置中管理该项", "Manage this in Android settings"), android.widget.Toast.LENGTH_SHORT).show();
        }
    }

    @Override public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(request, permissions, results);
        boolean allowed = results.length > 0;
        for (int r : results) {
            if (r != android.content.pm.PackageManager.PERMISSION_GRANTED) { allowed = false; break; }
        }
        if (request == 3) {
            android.widget.Toast.makeText(this, allowed ? Tr.s("已授权麦克风，请重新按下录像键", "Microphone allowed. Press record again") : Tr.s("未授权麦克风，没有开始录像", "Microphone not allowed, so recording did not start"),
                    android.widget.Toast.LENGTH_SHORT).show();
            return;
        }
        if (request == 5) {
            boolean anyLoc = checkSelfPermission(android.Manifest.permission.ACCESS_FINE_LOCATION)
                    == android.content.pm.PackageManager.PERMISSION_GRANTED
                    || checkSelfPermission(android.Manifest.permission.ACCESS_COARSE_LOCATION)
                    == android.content.pm.PackageManager.PERMISSION_GRANTED;
            if (location != null) location.onPermissionResult(anyLoc);
            if (!anyLoc) android.widget.Toast.makeText(this, Tr.s("未授权位置信息，GPS 定位不可用", "Location not allowed, so GPS is unavailable"), android.widget.Toast.LENGTH_SHORT).show();
            return;
        }
        if (request == 2 || request == 4) {
            if (network != null) network.refreshRadios();
            if (bluetooth != null) bluetooth.sendAdapterState();
            if (!allowed) android.widget.Toast.makeText(this, Tr.s("未授权附近设备，蓝牙和 BLE 桥接不可用", "Nearby devices not allowed, so Bluetooth is unavailable"), android.widget.Toast.LENGTH_SHORT).show();
            else if (request == 4) android.widget.Toast.makeText(this, Tr.s("已授权附近设备，请重新开启蓝牙或 Quick Share", "Nearby devices allowed. Turn Bluetooth or Quick Share on again"), android.widget.Toast.LENGTH_SHORT).show();
            return;
        }
        if (request != 1) return;
        android.widget.Toast.makeText(this, allowed ? Tr.s("已授权相机权限，请重试", "Camera allowed. Try again") : Tr.s("未授权相机，可在 Android 应用设置中开启", "Camera not allowed. You can allow it in Android app settings"),
                android.widget.Toast.LENGTH_SHORT).show();
    }

    @Override public boolean dispatchTouchEvent(MotionEvent ev) {
        if (ev != null && ev.getActionMasked() == MotionEvent.ACTION_DOWN) {
            lastTouchDownY = ev.getRawY();
            lastTouchDownTime = SystemClock.uptimeMillis();
        }
        return super.dispatchTouchEvent(ev);
    }

    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() {
        handleBackEvent(-1f);
    }

    private void handleBackEvent(float backEventY) {
        float y = backEventY >= 0f ? backEventY
                : (SystemClock.uptimeMillis() - lastTouchDownTime < 1500 ? lastTouchDownY : -1f);
        int h = getWindow().getDecorView().getHeight();
        if (desktop && displayPolicy != null && displayPolicy.blockBackGesture && h > 0) {
            float margin = (100 - displayPolicy.gestureInterceptPercent) / 200f;
            float yStart = h * margin;
            float yEnd = h * (1f - margin);
            if (displayPolicy.gestureInterceptPercent >= 100 || (y >= 0f && y >= yStart && y <= yEnd)) {
                Log.i(TAG, "SFOS_BACK_INTERCEPTED y=" + Math.round(y) + " band="
                        + Math.round(yStart) + ".." + Math.round(yEnd) + "/" + h
                        + " pct=" + displayPolicy.gestureInterceptPercent + " action=goToSwitcher");
                if (touch != null) {
                    touch.goToSwitcher();
                    wakeVsync();
                }
                return;
            }
        }
        if (desktop && !deviceChecks && !testPackage) {
            if (exitDialog != null && exitDialog.isShowing()) return;
            exitDialog = new android.app.AlertDialog.Builder(this)
                    .setTitle(Tr.s("离开凤尾鱼", "Leave Sailfish Native"))
                    .setMessage(Tr.s("确定要离开凤尾鱼吗？", "Close Sailfish OS and leave the app?"))
                    .setNegativeButton(Tr.s("取消", "Cancel"), null)
                    .setPositiveButton(Tr.s("确定", "Leave"), (d, w) -> finish())
                    .create();
            exitDialog.show();
            return;
        }
        finish();
    }

    private void applyGestureExclusion() {
        if (!desktop || android.os.Build.VERSION.SDK_INT < 29) return;
        var decor = getWindow().getDecorView();
        int w = decor.getWidth(), h = decor.getHeight();
        if (w <= 0 || h <= 0) return;
        if (!displayPolicy.blockBackGesture) {
            decor.setSystemGestureExclusionRects(java.util.Collections.emptyList());
            Log.i(TAG, "SFOS_GESTURE_EXCLUSION=off");
            return;
        }
        int pct = displayPolicy.gestureInterceptPercent;
        float margin = (100 - pct) / 200f;
        int yStart = Math.round(h * margin);
        int yEnd = Math.round(h * (1f - margin));
        int edge = Math.min(Math.min(w, h) / 4, Math.round(48 * getResources().getDisplayMetrics().density));
        // Android only permits system gesture exclusion on the left/right edges (top/bottom are mandatorySystemGestures).
        var rects = java.util.Arrays.asList(
                new android.graphics.Rect(0, yStart, edge, yEnd),
                new android.graphics.Rect(w - edge, yStart, w, yEnd)
        );
        decor.setSystemGestureExclusionRects(rects);
        Log.i(TAG, "SFOS_GESTURE_EXCLUSION=on pct=" + pct + " edge=" + edge
                + " y=" + yStart + ".." + yEnd + "/" + h);
    }

    private void applyBars() {
        if (!desktop) return;
        var bars = getWindow().getInsetsController();
        if (bars == null) return;
        bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        int visible = displayPolicy.visibleBars();
        bars.show(visible);
        bars.hide(WindowInsets.Type.systemBars() & ~visible);
        applyGestureExclusion();
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyBars();
            if (resumed) {
                syncForegroundSurface();
                if (desktop && touch != null) touch.signal(false);
                wakeVsync();
            }
            if (clipboard != null) clipboard.syncFromAndroid();
        }
        focused = hasFocus;
        if (pairedRequested && network != null) network.pairedDevices(videoForeground());
        if (hasFocus && pendingSoftware && videoForeground()) {
            pendingSoftware = false;
            SoftwareDialog.show(this);
        }
        if (!focused) {
            lastRelease = 0;
            if (camera != null) camera.pause();
            if (videos != null) videos.pause();
        }
    }

    @Override public void doFrame(long time) {
        if (closing || !session.isAlive()) {
            vsyncPosted = false;
            return;
        }
        touch.signal(false);
        if (desktop && !deviceChecks && !testPackage && idleTicks >= 30 && !touch.isActive()) {
            vsyncPosted = false;
            return;
        }
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override public void onPause() {
        vsyncPosted = false;
        Choreographer.getInstance().removeFrameCallback(this);
        resumed = false;
        lastRelease = 0;
        if (camera != null) camera.pause();
        if (videos != null) videos.pause();
        if (audio != null) audio.setResumed(false);
        if (orientation != null) orientation.setResumed(false);
        if (pairedRequested && network != null) network.pairedDevices(false);
        touch.cancel();
        if (desktop) {
            keyguard |= 2;
            touch.signal(false);
        }
        screen.onPause();
        super.onPause();
    }

    @Override public void onDestroy() {
        closing = true;
        if (exitDialog != null) {
            try { exitDialog.dismiss(); } catch (Throwable ignored) {}
            exitDialog = null;
        }
        session.interrupt();
        Process p = child;
        if (p != null) new Thread(() -> {
            try {
                p.getOutputStream().close();
                if (!p.waitFor(2, TimeUnit.SECONDS)) p.destroyForcibly();
            } catch (IOException | InterruptedException e) { p.destroy(); }
        }, "QuickStop").start();
        super.onDestroy();
    }

    private boolean touch(MotionEvent e) {
        var rect = screen.bounds;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL || rect.isEmpty()) {
            if (desktop) screen.onTouchActivity(false);
            touch.cancel();
            touch.signal(false);
            return true;
        }
        if (action == MotionEvent.ACTION_DOWN) {
            if (!rect.contains(e.getX(), e.getY())) return false;
            if (desktop) {
                screen.requestUnbufferedDispatch(e);
                screen.onTouchActivity(true);
            }
            nextMove = 0;
            if (testPackage && !deviceChecks) Log.i(TAG, "SFOS_DOWN=" + e.getEventTime() * 1000000L);
        }
        int id = e.getPointerId(e.getActionIndex());
        boolean down = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN;
        boolean up = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP;
        if (!down && !up && action != MotionEvent.ACTION_MOVE) return false;
        if (desktop) {
            if (down || action == MotionEvent.ACTION_MOVE) screen.onTouchActivity(true);
            else if (action == MotionEvent.ACTION_UP) screen.onTouchActivity(false);
        }
        for (int i = 0; i < e.getPointerCount(); ++i) {
            int point = e.getPointerId(i);
            touch.set(point, (e.getX(i) - rect.left) / rect.width(), (e.getY(i) - rect.top) / rect.height(), down && point == id);
        }
        touch.finish(down ? id : -1, up ? id : -1);
        if (action == MotionEvent.ACTION_UP) {
            lastRelease = e.getEventTime();
            if (testPackage && !deviceChecks) Log.i(TAG, "SFOS_UP=" + e.getEventTime() * 1000000L);
        }
        // Wake immediately for edges and the first motion. Coalesce faster moves only below 3 ms for 120+ Hz fluidity.
        if (down || up || e.getEventTime() >= nextMove) {
            if (!down && !up) nextMove = e.getEventTime() + 3;
            touch.signal(false);
        }
        wakeVsync();
        return true;
    }

    /** Sailfish reads its language only at session start, so a language change needs a new session. */
    private void restartForLocale() {
        runOnUiThread(() -> {
            if (closing || isFinishing() || isDestroyed()) return;
            android.widget.Toast.makeText(this, Tr.s("语言已更改，正在重新启动…", "Language changed. Restarting…"),
                    android.widget.Toast.LENGTH_SHORT).show();
            // The log line can arrive just before locale.conf is closed, so leave it time to reach the disk.
            status.postDelayed(() -> {
                if (!closing && !isFinishing() && !isDestroyed()) recreate();
            }, 800);
        });
    }

    private void showRetry(String reason) {
        runOnUiThread(() -> {
            if (closing || isFinishing() || isDestroyed()) return;
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            screen.setVisibility(android.view.View.INVISIBLE);
            status.setVisibility(android.view.View.GONE);
            retry = new Button(this);
            retry.setText(reason + Tr.s("\n重新启动", "\nRestart"));
            retry.setOnClickListener(button -> {
                if (!resumed || !focused || closing) return;
                button.setEnabled(false);
                recreate(); // A fresh Activity acquires the session lease after the old workers close.
            });
            ((FrameLayout) status.getParent()).addView(retry, new FrameLayout.LayoutParams(-2, -2, Gravity.CENTER));
            syncForegroundSurface();
        });
    }

    private void serve() {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DISPLAY);
        try {
            if (!sessionLease.tryAcquire(8, TimeUnit.SECONDS)) {
                showRetry(Tr.s("上次会话还未退出，请稍后重试", "The last session is still closing. Try again shortly"));
                return;
            }
        } catch (InterruptedException e) { return; }
        try { runSession(); }
        finally { sessionLease.release(); }
    }

    private void runSession() {
        File work = null;
        HostPower power = null;
        long ahbPool = 0L;
        int directWakeFd = -1;
        Thread wakeThread = null;
        try {
            work = Files.createTempDirectory(getCacheDir().toPath(), "quick-").toFile();
            var pb = QuickRuntime.prepare(this, work, desktop);
            sessionWork = work;
            var env = pb.environment();
            ByteBuffer[] buffers = null;
            if (desktop) {
                runOnUiThread(() -> status.setText(Tr.s("正在启动 Sailfish Lipstick…", "Starting Sailfish Lipstick…")));
                float width = screen.bounds.width();
                // Native-resolution clients already have a pixel-calibrated Qt drag threshold.
                if (width > 0 && width != screen.canvasWidth) {
                    int slop = android.view.ViewConfiguration.get(this).getScaledTouchSlop();
                    env.put("SFOS_DRAG_DISTANCE", Integer.toString(Math.max(1, Math.round(slop * screen.canvasWidth / width))));
                }
                if (deviceChecks) env.put("SFOS_DEVICE_TESTS", "1");
                else if (testPackage) env.put("SFOS_TRACE_TIMERS", "1");
                network = new HostNetwork(this, work, env);
                if (!deviceChecks) {
                    try { bluetooth = new HostBluetooth(this, work); }
                    catch (IOException | RuntimeException e) { Log.w(TAG, "蓝牙桥接不可用", e); }
                    try { location = new HostLocation(this, work); }
                    catch (IOException | RuntimeException e) { Log.w(TAG, "GPS 定位桥接不可用", e); }
                    try {
                        orientation = new HostOrientation(this, work, env);
                        orientation.setResumed(resumed);
                    } catch (IOException | RuntimeException e) { Log.w(TAG, "自动旋转桥接不可用", e); }
                    try {
                        clipboard = new HostClipboard(this, work, env);
                        if (focused) clipboard.syncFromAndroid();
                    } catch (IOException | RuntimeException e) { Log.w(TAG, "剪贴板桥接不可用", e); }
                }
                try { power = new HostPower(this, work, network.handler); }
                catch (IOException | SecurityException e) { Log.w(TAG, "电池状态不可用", e); }
                try { camera = new HostCamera(this, work); }
                catch (IOException | RuntimeException e) { Log.w(TAG, "相机服务不可用", e); }
                try {
                    videos = new HostVideos(this, deviceChecks ? work.toPath().resolve("gallery-test") : getFilesDir().toPath(), work.toPath());
                } catch (IOException | RuntimeException e) { Log.w(TAG, "视频索引不可用", e); }
                env.put("SFOS_GESTURE_INSET", Integer.toString(gestureInset));
                if (!sfosCutouts.isEmpty()) env.put("SFOS_CUTOUTS", sfosCutouts);
                if (!sfosRoundedCorners.isEmpty()) env.put("SFOS_ROUNDED_CORNERS", sfosRoundedCorners);
                env.put("SFOS_REFRESH_MHZ", Integer.toString(preferredRefreshMhz));
                float browserDpr = Math.max(1.5f, Math.min(4.0f, screen.canvasWidth / 390f));
                env.put("SFOS_BROWSER_DPR", String.format(java.util.Locale.ROOT, "%.2f", browserDpr));
                buffers = QuickRuntime.mapFrames(work, env, screen.canvasWidth, screen.canvasHeight);
                screen.setDirectBuffers(QuickRuntime.mapDirect(work, env, screen.canvasWidth, screen.canvasHeight));
                if (!deviceChecks && !testPackage) {
                    String ahbSock = new File(work, "ahb-display").getPath();
                    ahbPool = QuickSurface.allocAhbPool(screen.canvasWidth, screen.canvasHeight, ahbSock);
                    if (ahbPool != 0L) {
                        env.put("SFOS_AHB_SOCKET", ahbSock);
                        screen.setAhbPool(ahbPool);
                        Log.i(TAG, "SFOS_AHB_POOL=ready " + screen.canvasWidth + "x" + screen.canvasHeight);
                    }
                }
                String wakePath = new File(work, "direct-wake").getPath();
                directWakeFd = QuickSurface.createWakeSocket(wakePath);
                if (directWakeFd >= 0) {
                    env.put("SFOS_DIRECT_WAKE", wakePath);
                    final int wfd = directWakeFd;
                    wakeThread = new Thread(() -> {
                        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_DISPLAY);
                        while (!closing && QuickSurface.waitWake(wfd) > 0) {
                            if (videoForeground()) {
                                screen.publishDirect();
                                idleTicks = 0;
                                wakeVsync();
                            }
                        }
                    }, "DirectWake");
                    wakeThread.start();
                }
            }
            if (closing) return;
            if (desktop) {
                try {
                    audio = new NativeAudio(this, work, env);
                    audio.setResumed(resumed);
                } catch (IOException e) { Log.w(TAG, "无法启动 PulseAudio", e); }
            }
            if (closing) return;
            Process process = child = pb.start();
            new Thread(() -> {
                try (var reader = new BufferedReader(new InputStreamReader(process.getErrorStream()))) {
                    for (String line; (line = reader.readLine()) != null;) {
                        if (line.equals("SFOS_DIRECT_READY")) {
                            if (videoForeground()) {
                                screen.publishDirect();
                                idleTicks = 0;
                                wakeVsync();
                            }
                            continue;
                        }
                        if (line.equals("SFOS_FRAME_READY")) {
                            if (videoForeground()) {
                                touch.signal(true);
                                wakeVsync();
                            }
                            continue;
                        }
                        if (line.startsWith("SFOS_SET_LOCALE=") && !deviceChecks) restartForLocale();
                        if (deviceChecks && line.startsWith("SFOS_TOUCH_MASK="))
                            checkTouches.append(line.substring("SFOS_TOUCH_MASK=".length())).append(',');
                        if (testPackage && (line.equals("SFOS_CURSOR_TICK") || line.equals("SFOS_CLOCK_TICK") || line.equals("SFOS_STATUS_TICK")))
                            Log.i(TAG, line + "=" + System.nanoTime());
                        else if (line.startsWith("SFOS_") || deviceChecks || line.startsWith("Wayland client exited: ")
                                || ((line.contains("org.sailfishos.store.") || line.contains("Store::") || line.contains("qt.network.ssl")
                                        || line.contains("SignOn") || line.contains("signon")
                                        || line.contains("error while loading") || line.contains("cannot open shared object")
                                        || line.contains("undefined symbol") || line.contains("is not installed")
                                        || line.contains("is not a type") || line.contains("not found")
                                        || line.contains("Aborted") || line.contains("Segmentation")
                                        || line.contains("maliit") || line.contains("souniao") || line.contains("birdzhang")
                                        || line.contains("moyu") || line.contains("rime") || line.contains("Rime")
                                        || line.contains("MESA:") || line.contains("kbase:") || line.contains("panvk")
                                        || line.contains("musicfox") || line.contains("qrc:/") || line.contains("qml:")
                                        || line.contains("ambience") || line.contains("Ambience")
                                        || line.contains("FileManager") || line.contains("InstallManager")
                                        || line.contains("DbManager") || line.contains("QSql")
                                        || line.contains("Daemon") || line.contains("daemon")
                                        || line.contains("Failed to load") || line.contains("Failed to create")
                                        || line.contains("ASSERT") || line.contains("Fatal")
                                        || line.contains("quickshare") || line.contains("QuickShare")
                                        || line.contains("sailfish-office") || line.contains("Calligra")
                                        || line.contains("Poppler") || line.contains("Traceback")
                                        || line.contains("Cannot load") || line.contains("Pragma") || line.contains("file:///"))
                                    && !line.toLowerCase(java.util.Locale.ROOT).contains("token")
                                    && !line.toLowerCase(java.util.Locale.ROOT).contains("password")
                                    && !line.toLowerCase(java.util.Locale.ROOT).contains("bearer")
                                    && !line.toLowerCase(java.util.Locale.ROOT).contains("secret")
                                    && !line.toLowerCase(java.util.Locale.ROOT).contains("authorization")))
                            Log.i(TAG, line);
                    }
                } catch (IOException e) { if (!closing) Log.w(TAG, "Qt 日志中断", e); }
            }, "QuickLog").start();
            var frame = new QuickFrame();
            var request = ByteBuffer.allocate(NativeTouch.BYTES);
            boolean started = false;
            try (var in = new DataInputStream(new BufferedInputStream(process.getInputStream()));
                 var out = process.getOutputStream()) {
                boolean pending = false;
                while (!closing) {
                    // A quick press and release can share one wakeup. Send both packets without waiting for another vsync.
                    if (!pending) touch.awaitTick();
                    pending = touch.write(request, desktop ? keyguard : 0);
                    out.write(request.array());
                    out.flush();
                    if (desktop) {
                        int message = in.readInt();
                        if (message == -1) {
                            if (idleTicks < 100) idleTicks++;
                            continue;
                        }
                        idleTicks = 0;
                        if (message >= -10 && message <= -2) {
                            runOnUiThread(() -> openRadio(message));
                            continue;
                        }
                        int slot = QuickFrame.desktopSlot(message, screen.canvasHeight);
                        screen.publishDesktop(buffers[slot], message);
                        if (!started) {
                            started = true;
                            if (deviceChecks) checkRuntime = pb;
                            Log.i(TAG, "SFOS_NATIVE_DESKTOP_FRAME slot=" + slot);
                            runOnUiThread(() -> status.setVisibility(android.view.View.GONE));
                        }
                        continue;
                    }
                    frame.read(in);
                    screen.publish(frame);
                    if (!started) {
                        started = true;
                        Log.i(TAG, "SFOS_QUICK_FRAME items=" + frame.size / 6);
                        runOnUiThread(() -> status.setText(Tr.s("Sailfish Qt Quick  ·  ARM64\n拖动青色圆环测试触摸", "Sailfish Qt Quick  ·  ARM64\nDrag the cyan ring to test touch")));
                    }
                }
            }
        } catch (Exception e) {
            if (!closing) {
                if (child != null) try { child.waitFor(300, TimeUnit.MILLISECONDS); }
                catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); }
                Log.e(TAG, "原生窗口退出" + (child != null && !child.isAlive() ? " exit=" + child.exitValue() : ""), e);
                showRetry(child == null ? Tr.s("原生会话启动失败", "The Sailfish session failed to start") : Tr.s("原生会话已中断", "The Sailfish session stopped"));
            }
        } finally {
            if (child != null) {
                try { if (!child.waitFor(2, TimeUnit.SECONDS)) child.destroyForcibly(); }
                catch (InterruptedException e) { child.destroyForcibly(); }
            }
            if (directWakeFd >= 0) {
                QuickSurface.closeFd(directWakeFd);
                directWakeFd = -1;
            }
            if (wakeThread != null) {
                try { wakeThread.join(500); } catch (InterruptedException ignored) {}
            }
            if (ahbPool != 0L) {
                screen.releaseAhbPool(ahbPool);
                ahbPool = 0L;
            }
            if (camera != null) camera.close();
            if (videos != null) videos.close();
            if (audio != null) audio.close();
            if (power != null) power.close();
            if (location != null) { location.close(); location = null; }
            if (orientation != null) { orientation.close(); orientation = null; }
            if (clipboard != null) { clipboard.close(); clipboard = null; }
            if (bluetooth != null) bluetooth.close();
            if (network != null) network.close();
            sessionWork = null;
            if (work != null) QuickRuntime.clean(work);
        }
    }
}
