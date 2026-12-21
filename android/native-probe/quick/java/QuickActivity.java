package org.sailfishos.nativequick;

import android.app.Activity;
import android.app.KeyguardManager;
import android.content.Intent;
import android.provider.Settings;
import android.os.SystemClock;
import android.os.UserManager;
import android.graphics.Color;
import android.os.Bundle;
import android.system.Os;
import android.util.Log;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.MotionEvent;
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
    // A recreated Activity can start before its predecessor has finished closing dconf and audio.
    private static final Semaphore sessionLease = new Semaphore(1);
    private final Semaphore ticks = new Semaphore(0);
    private final NativeTouch touch = new NativeTouch(QuickSurface.WIDTH, QuickSurface.HEIGHT);
    private final Thread session = new Thread(this::serve, TAG);
    volatile Process child;
    static boolean deviceChecks;
    volatile ProcessBuilder checkRuntime;
    final StringBuffer checkTouches = new StringBuffer();
    volatile NativeAudio audio;
    volatile HostCamera camera;
    private volatile HostVideos videos;
    private volatile HostNetwork network;
    private volatile long lastRelease;
    private volatile boolean resumed;
    private boolean askedCamera, pairedRequested;
    private volatile boolean focused;
    private volatile boolean closing;
    QuickSurface screen;
    private TextView status;
    Button retry;
    private boolean desktop, testPackage;
    private volatile int keyguard = 2;

    private void checkKeyguard() {
        if (!desktop) return;
        var manager = getSystemService(KeyguardManager.class);
        boolean secure = manager != null && manager.isDeviceSecure();
        boolean locked = !secure || manager.isDeviceLocked() || manager.isKeyguardLocked()
                || !getSystemService(UserManager.class).isUserUnlocked();
        keyguard = (secure ? 1 : 0) | (locked ? 2 : 0);
        if (retry != null) retry.setVisibility(locked ? android.view.View.GONE : android.view.View.VISIBLE);
        if (locked) {
            screen.setVisibility(android.view.View.INVISIBLE);
            status.setText("请先在 Android 设置并解锁安全锁屏，再启动 Sailfish Native");
            status.setVisibility(android.view.View.VISIBLE);
        } else if (retry != null) {
            status.setVisibility(android.view.View.GONE);
        } else {
            screen.setVisibility(android.view.View.VISIBLE);
            if (child != null && child.isAlive()) status.setVisibility(android.view.View.GONE);
        }
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        var layout = new FrameLayout(this);
        layout.setFitsSystemWindows(true);
        testPackage = new File(getApplicationInfo().nativeLibraryDir, "libsf_networkcheck.so").isFile();
        screen = new QuickSurface(this, testPackage && !deviceChecks);
        screen.setOnTouchListener((v, event) -> touch(event));
        layout.addView(screen, new FrameLayout.LayoutParams(-1, -1));
        status = new TextView(this);
        status.setGravity(Gravity.CENTER);
        status.setTextColor(Color.WHITE);
        status.setTextSize(16);
        status.setText("正在启动 Sailfish Qt Quick…");
        var title = new FrameLayout.LayoutParams(-1, -2, Gravity.TOP);
        title.topMargin = Math.round(24 * getResources().getDisplayMetrics().density);
        layout.addView(status, title);
        setContentView(layout);
        desktop = getPackageName().equals("org.sailfishos.nativedesktop") || getPackageName().equals("org.sailfishos.nativechecks");
        if (android.os.Build.VERSION.SDK_INT >= 33)
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, this::finish);
    }

    @Override public void onResume() {
        super.onResume();
        checkKeyguard();
        resumed = !desktop || keyguard == 1;
        if (audio != null) audio.setResumed(resumed);
        if (network != null) network.refreshRadios();
        if ((!desktop || keyguard == 1) && session.getState() == Thread.State.NEW) session.start();
        screen.onResume();
        Choreographer.getInstance().postFrameCallback(this);
    }

    boolean videoForeground() {
        return resumed && focused && keyguard == 1 && !closing;
    }

    boolean cameraForeground() {
        return videoForeground() && !deviceChecks
                && "org.sailfishos.nativedesktop".equals(getPackageName());
    }

    void askCameraPermission() {
        runOnUiThread(() -> {
            if (!cameraForeground() || askedCamera) return;
            askedCamera = true;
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

    private void openRadio(int message) {
        if (!resumed || !focused || keyguard != 1 || closing || lastRelease == 0
                || SystemClock.uptimeMillis() - lastRelease > 1500) return;
        lastRelease = 0;
        if (deviceChecks || testPackage || !"org.sailfishos.nativedesktop".equals(getPackageName())) {
            Log.i(TAG, "SFOS_RADIO_TEST_BLOCKED=" + message);
            return;
        }
        try {
            if (message == -2) startActivity(new Intent(Settings.Panel.ACTION_WIFI));
            else if (message == -4) startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS));
            else if (android.os.Build.VERSION.SDK_INT >= 31 && HostNetwork.bluetooth(this) == 1)
                requestPermissions(new String[]{android.Manifest.permission.BLUETOOTH_CONNECT}, 2);
            else if (message == -5) {
                pairedRequested = true;
                if (network != null) network.pairedDevices(true);
            } else startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS));
        } catch (android.content.ActivityNotFoundException | SecurityException e) {
            android.widget.Toast.makeText(this, "请在 Android 系统设置中管理无线连接", android.widget.Toast.LENGTH_SHORT).show();
        }
    }

    @Override public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(request, permissions, results);
        boolean allowed = results.length == 1 && results[0] == android.content.pm.PackageManager.PERMISSION_GRANTED;
        if (request == 3) {
            android.widget.Toast.makeText(this, allowed ? "已授权麦克风，请重新按下录像键" : "未授权麦克风，没有开始录像",
                    android.widget.Toast.LENGTH_SHORT).show();
            return;
        }
        if (request == 2) {
            if (network != null) network.refreshRadios();
            if (!allowed) android.widget.Toast.makeText(this, "未授权附近设备，无法读取蓝牙状态", android.widget.Toast.LENGTH_SHORT).show();
            return;
        }
        if (request != 1) return;
        android.widget.Toast.makeText(this, allowed ? "已授权，请返回旗鱼相机" : "未授权相机，可在 Android 应用设置中开启",
                android.widget.Toast.LENGTH_SHORT).show();
    }

    @Override public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        focused = hasFocus;
        if (pairedRequested && network != null) network.pairedDevices(videoForeground());
        if (!focused) {
            lastRelease = 0;
            if (camera != null) camera.pause();
            if (videos != null) videos.pause();
        }
    }

    @Override public void doFrame(long time) {
        if (closing || !session.isAlive()) return;
        if (ticks.availablePermits() == 0) ticks.release();
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override public void onPause() {
        Choreographer.getInstance().removeFrameCallback(this);
        resumed = false;
        lastRelease = 0;
        if (camera != null) camera.pause();
        if (videos != null) videos.pause();
        if (audio != null) audio.setResumed(false);
        if (pairedRequested && network != null) network.pairedDevices(false);
        touch.cancel();
        if (desktop) {
            keyguard |= 2;
            ticks.release();
        }
        screen.onPause();
        super.onPause();
    }

    @Override public void onDestroy() {
        closing = true;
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
            touch.cancel();
            if (ticks.availablePermits() == 0) ticks.release();
            return true;
        }
        if (action == MotionEvent.ACTION_DOWN) {
            if (!rect.contains(e.getX(), e.getY())) return false;
            if (desktop) screen.requestUnbufferedDispatch(e);
            if (testPackage && !deviceChecks) Log.i(TAG, "SFOS_DOWN=" + e.getEventTime() * 1000000L);
        }
        int id = e.getPointerId(e.getActionIndex());
        boolean down = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN;
        boolean up = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP;
        if (!down && !up && action != MotionEvent.ACTION_MOVE) return false;
        for (int i = 0; i < e.getPointerCount(); ++i) {
            int point = e.getPointerId(i);
            touch.set(point, (e.getX(i) - rect.left) / rect.width(), (e.getY(i) - rect.top) / rect.height(), down && point == id);
        }
        touch.finish(down ? id : -1, up ? id : -1);
        if (action == MotionEvent.ACTION_UP) {
            lastRelease = e.getEventTime();
            if (testPackage && !deviceChecks) Log.i(TAG, "SFOS_UP=" + e.getEventTime() * 1000000L);
        }
        // Send new touches immediately instead of waiting an extra display period.
        if (ticks.availablePermits() == 0) ticks.release();
        return true;
    }

    private void showRetry(String reason) {
        runOnUiThread(() -> {
            if (closing || isFinishing() || isDestroyed()) return;
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
            screen.setVisibility(android.view.View.INVISIBLE);
            status.setVisibility(android.view.View.GONE);
            retry = new Button(this);
            retry.setText(reason + "\n重新启动");
            retry.setOnClickListener(button -> {
                if (!resumed || !focused || closing || (desktop && keyguard != 1)) return;
                button.setEnabled(false);
                recreate(); // A fresh Activity acquires the session lease after the old workers close.
            });
            ((FrameLayout) status.getParent()).addView(retry, new FrameLayout.LayoutParams(-2, -2, Gravity.CENTER));
            checkKeyguard();
        });
    }

    private void serve() {
        try {
            if (!sessionLease.tryAcquire(8, TimeUnit.SECONDS)) {
                showRetry("上次会话还未退出，请稍后重试");
                return;
            }
        } catch (InterruptedException e) { return; }
        try { runSession(); }
        finally { sessionLease.release(); }
    }

    private void runSession() {
        File work = null;
        HostPower power = null;
        try {
            work = Files.createTempDirectory(getCacheDir().toPath(), "quick-").toFile();
            File libraryDirectory = new File(getApplicationInfo().nativeLibraryDir);
            if (desktop) {
                DesktopFiles.unpack(getAssets().open("desktop.zip"), work.toPath(), libraryDirectory.toPath());
                var mounts = work.toPath().resolve("my-mtab");
                var table = new File("/proc/self/mounts").toPath();
                if (Files.isReadable(table)) Files.createSymbolicLink(mounts, table);
                else Files.createFile(mounts); // No guest partitions to enumerate if Android hides the mount list.
                var symbols = Files.createDirectories(work.toPath().resolve("xkb/symbols/jolla_vndr"));
                try (var input = getAssets().open("sbj")) { Files.copy(input, symbols.resolve("sbj")); }
                runOnUiThread(() -> status.setText("正在启动 Sailfish Lipstick…"));
            }
            File module = new File(work, "QtQuick.2");
            Files.createDirectory(module.toPath());
            for (String asset : new String[]{"Main.qml", "Panel.qml", "qmldir", "LiberationSans-Regular.ttf"}) {
                try (var input = getAssets().open(asset)) {
                    Files.copy(input, new File(asset.equals("qmldir") ? module : work, asset).toPath());
                }
            }
            for (String section : getAssets().list("xkb")) {
                String base = "xkb/" + section;
                File dir = new File(work, base);
                Files.createDirectories(dir.toPath());
                for (String file : getAssets().list(base)) {
                    try (var input = getAssets().open(base + "/" + file)) {
                        Files.copy(input, new File(dir, file).toPath());
                    }
                }
            }
            var config = new File(work, "fonts.conf");
            Files.write(config.toPath(), ("<fontconfig><dir>/system/fonts</dir><cachedir>" + getCacheDir() + "</cachedir></fontconfig>")
                    .getBytes(java.nio.charset.StandardCharsets.UTF_8));
            File integration = new File(work, "wayland-graphics-integration-server");
            Files.createDirectory(integration.toPath());
            File clientPlugin = new File(work, "wayland-graphics-integration-client");
            Files.createDirectory(clientPlugin.toPath());
            File gio = new File(work, "gio");
            Files.createDirectory(gio.toPath());
            File media = new File(work, "mediaservice");
            if (desktop) Files.createDirectory(media.toPath());
            File generic = new File(work, "generic");
            Files.createDirectory(generic.toPath());
            for (File file : libraryDirectory.listFiles()) {
                String name = file.getName();
                if (!name.startsWith("libsf_") || !name.endsWith(".so")) continue;
                String base = name.substring(6, name.length() - 3);
                if (base.equals("dconf")) base = "dconf-cli"; // XDG_RUNTIME_DIR/dconf is the runtime directory.
                File folder = switch (base) {
                    case "libqtquick2plugin.so" -> module;
                    case "libsfosshm.so" -> integration;
                    case "libwayland-egl.so" -> clientPlugin;
                    case "libsfosdata.so" -> generic;
                    case "libsfoscamera.so" -> media;
                    case "libdconfsettings.so" -> gio;
                    default -> work;
                };
                Os.symlink(file.getPath(), new File(folder, base).getPath());
            }
            var pb = new ProcessBuilder(new File(work, "ld-linux-aarch64.so.1").getPath(),
                "--inhibit-cache", new File(work, "quick").getPath()).directory(work);
            var env = pb.environment();
            env.clear();
            for (String name : new String[]{"LD_LIBRARY_PATH", "HOME", "TMPDIR", "XDG_RUNTIME_DIR", "QT_QPA_PLATFORM_PLUGIN_PATH"})
                env.put(name, work.getPath());
            env.put("XKB_CONFIG_ROOT", new File(work, "xkb").getPath());
            env.put("FONTCONFIG_FILE", config.getPath());
            env.put("QT_QPA_PLATFORM", "offscreen");
            env.put("QML_DISABLE_DISK_CACHE", "1");
            env.put("QT_PLUGIN_PATH", work.getPath());
            env.put("QT_WAYLAND_CLIENT_BUFFER_INTEGRATION", "sfos-shm");
            ByteBuffer[] buffers = null;
            if (desktop) {
                env.put("SFOS_DESKTOP", "1");
                // NativeTouch already coalesces moves before Wayland delivery.
                env.put("QML_NO_TOUCH_COMPRESSION", "1");
                float width = screen.bounds.width();
                if (width > 0) {
                    int slop = android.view.ViewConfiguration.get(this).getScaledTouchSlop();
                    env.put("SFOS_DRAG_DISTANCE", Integer.toString(Math.max(1, Math.round(slop * QuickSurface.WIDTH / width))));
                }
                if (deviceChecks) env.put("SFOS_DEVICE_TESTS", "1");
                network = new HostNetwork(this, work, env);
                try { power = new HostPower(this, work, network.handler); }
                catch (IOException | SecurityException e) { Log.w(TAG, "电池状态不可用", e); }
                try { camera = new HostCamera(this, work); }
                catch (IOException | RuntimeException e) { Log.w(TAG, "相机服务不可用", e); }
                try {
                    videos = new HostVideos(this, deviceChecks ? work.toPath().resolve("gallery-test") : getFilesDir().toPath(), work.toPath());
                } catch (IOException | RuntimeException e) { Log.w(TAG, "视频索引不可用", e); }
                env.put("HOME", getFilesDir().getPath());
                env.put("XDG_CONFIG_HOME", getFilesDir() + "/.config");
                env.put("XDG_CACHE_HOME", getCacheDir().getPath());
                env.put("GIO_EXTRA_MODULES", gio.getPath());
                env.put("QT_LOGGING_TO_CONSOLE", "1");
                var profile = new File(work, "profile");
                String databases = "user-db:user\nfile-db:" + work + "/etc/dconf/db/vendor-variant\nfile-db:" + work
                    + "/etc/dconf/db/vendor\nfile-db:" + work + "/etc/dconf/db/nemo\nfile-db:" + work + "/display.db\n";
                Files.write(profile.toPath(), databases.getBytes(java.nio.charset.StandardCharsets.UTF_8));
                env.put("DCONF_PROFILE", profile.getPath());
                env.put("XDG_DATA_DIRS", work + "/usr/share");
                env.put("GSETTINGS_SCHEMA_DIR", work + "/usr/share/glib-2.0/schemas");
                env.put("QML2_IMPORT_PATH", work + "/usr/lib64/qt5/qml:" + work);
                env.put("QT_PLUGIN_PATH", work + ":" + work + "/usr/lib64/qt5/plugins");
                env.put("LANG", "C.UTF-8");
                env.put("LANGUAGE", "zh_CN:en");
                // POSIX TZ expresses the offset west of UTC, the inverse of Android's offset.
                int minutes = java.util.TimeZone.getDefault().getOffset(System.currentTimeMillis()) / 60000;
                env.put("TZ", String.format(java.util.Locale.ROOT, "UTC%s%d:%02d", minutes < 0 ? "+" : "-",
                        Math.abs(minutes) / 60, Math.abs(minutes) % 60));
                int length = QuickSurface.WIDTH * QuickSurface.HEIGHT * 4;
                try (var file = new java.io.RandomAccessFile(new File(work, "frames"), "rw")) {
                    file.setLength(2L * length);
                    var channel = file.getChannel();
                    var mode = java.nio.channels.FileChannel.MapMode.READ_ONLY;
                    buffers = new ByteBuffer[]{channel.map(mode, 0, length), channel.map(mode, length, length)};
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
                        if (deviceChecks && line.startsWith("SFOS_TOUCH_MASK="))
                            checkTouches.append(line.substring("SFOS_TOUCH_MASK=".length())).append(',');
                        if (line.startsWith("SFOS_") || deviceChecks) Log.i(TAG, line);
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
                    if (!pending) ticks.acquire();
                    pending = touch.write(request, desktop ? keyguard : 0);
                    out.write(request.array());
                    out.flush();
                    if (desktop) {
                        int message = in.readInt();
                        if (message == -1) continue;
                        if (message >= -5 && message <= -2) {
                            runOnUiThread(() -> openRadio(message));
                            continue;
                        }
                        int slot = QuickFrame.desktopSlot(message);
                        screen.publishDesktop(buffers[slot], message >> 1);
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
                        runOnUiThread(() -> status.setText("Sailfish Qt Quick  ·  ARM64\n拖动青色圆环测试触摸"));
                    }
                }
            }
        } catch (Exception e) {
            if (!closing) {
                if (child != null) try { child.waitFor(300, TimeUnit.MILLISECONDS); }
                catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); }
                Log.e(TAG, "原生窗口退出" + (child != null && !child.isAlive() ? " exit=" + child.exitValue() : ""), e);
                showRetry(child == null ? "原生会话启动失败" : "原生会话已中断");
            }
        } finally {
            if (child != null) {
                try { if (!child.waitFor(2, TimeUnit.SECONDS)) child.destroyForcibly(); }
                catch (InterruptedException e) { child.destroyForcibly(); }
            }
            if (camera != null) camera.close();
            if (videos != null) videos.close();
            if (audio != null) audio.close();
            if (power != null) power.close();
            if (network != null) network.close();
            if (work != null) {
                try (var paths = Files.walk(work.toPath())) {
                    paths.sorted(java.util.Comparator.reverseOrder()).forEach(path -> path.toFile().delete());
                } catch (IOException e) { Log.w(TAG, "临时目录未清理", e); }
            }
        }
    }
}
