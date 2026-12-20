package org.sailfishos.nativequick;

import android.app.Activity;
import android.graphics.Color;
import android.os.Bundle;
import android.system.Os;
import android.util.Log;
import android.view.Choreographer;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.WindowManager;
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
import java.util.ArrayDeque;
import java.util.concurrent.Semaphore;
import java.util.concurrent.TimeUnit;

public final class QuickActivity extends Activity implements Choreographer.FrameCallback {
    static final String TAG = "SailfishQuick";
    private final Semaphore ticks = new Semaphore(0);
    private final ArrayDeque<int[]> events = new ArrayDeque<>();
    private final Thread session = new Thread(this::serve, TAG);
    private volatile Process child;
    private volatile boolean closing;
    private QuickSurface screen;
    private TextView status;
    private int finger = -1;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        var layout = new FrameLayout(this);
        layout.setFitsSystemWindows(true);
        screen = new QuickSurface(this);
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
        session.start();
    }

    @Override public void onResume() {
        super.onResume();
        screen.onResume();
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override public void doFrame(long time) {
        if (closing || !session.isAlive()) return;
        if (ticks.availablePermits() == 0) ticks.release();
        Choreographer.getInstance().postFrameCallback(this);
    }

    @Override public void onPause() {
        Choreographer.getInstance().removeFrameCallback(this);
        synchronized (events) {
            events.clear();
            events.add(new int[]{4, 0, 0});
            finger = -1;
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
        if (action == MotionEvent.ACTION_DOWN) {
            if (!rect.contains(e.getX(), e.getY())) return false;
            finger = e.getPointerId(0);
        }
        int i = e.findPointerIndex(finger);
        int op;
        if (action == MotionEvent.ACTION_CANCEL) op = 4;
        else if (i < 0 || rect.isEmpty()) return true;
        else if (action == MotionEvent.ACTION_DOWN) op = 1;
        else if (action == MotionEvent.ACTION_MOVE) op = 2;
        else if ((action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) && i == e.getActionIndex()) op = 3;
        else return true;
        int x = op == 4 ? 0 : (int)((e.getX(i) - rect.left) * QuickSurface.WIDTH / rect.width());
        int y = op == 4 ? 0 : (int)((e.getY(i) - rect.top) * QuickSurface.HEIGHT / rect.height());
        if (op >= 3) finger = -1;
        synchronized (events) {
            if (op == 2 && !events.isEmpty() && events.peekLast()[0] == 2) events.removeLast();
            if (events.size() >= 32) {
                events.clear();
                events.add(new int[]{4, 0, 0});
                finger = -1;
            } else events.add(new int[]{op, Math.max(0, Math.min(x, QuickSurface.WIDTH - 1)),
                                              Math.max(0, Math.min(y, QuickSurface.HEIGHT - 1))});
        }
        return true;
    }

    private void serve() {
        File work = null;
        try {
            work = Files.createTempDirectory(getCacheDir().toPath(), "quick-").toFile();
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
            Files.write(config.toPath(), ("<fontconfig><cachedir>" + work + "</cachedir></fontconfig>")
                    .getBytes(java.nio.charset.StandardCharsets.UTF_8));
            File integration = new File(work, "wayland-graphics-integration-server");
            Files.createDirectory(integration.toPath());
            File clientPlugin = new File(work, "wayland-graphics-integration-client");
            Files.createDirectory(clientPlugin.toPath());
            for (File file : new File(getApplicationInfo().nativeLibraryDir).listFiles()) {
                String name = file.getName();
                if (!name.startsWith("libsf_") || !name.endsWith(".so")) continue;
                String base = name.substring(6, name.length() - 3);
                File folder = switch (base) {
                    case "libqtquick2plugin.so" -> module;
                    case "libsfosshm.so" -> integration;
                    case "libwayland-egl.so" -> clientPlugin;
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
            Process process = child = pb.start();
            new Thread(() -> {
                try (var reader = new BufferedReader(new InputStreamReader(process.getErrorStream()))) {
                    for (String line; (line = reader.readLine()) != null;) Log.i(TAG, line);
                } catch (IOException e) { if (!closing) Log.w(TAG, "Qt 日志中断", e); }
            }, "QuickLog").start();
            var frame = new QuickFrame();
            var request = ByteBuffer.allocate(12);
            boolean started = false;
            try (var in = new DataInputStream(new BufferedInputStream(process.getInputStream()));
                 var out = process.getOutputStream()) {
                while (!closing) {
                    ticks.acquire();
                    int[] event;
                    synchronized (events) { event = events.poll(); }
                    request.clear();
                    if (event == null) request.putLong(0).putInt(0);
                    else for (int word : event) request.putInt(word);
                    out.write(request.array());
                    out.flush();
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
                runOnUiThread(() -> status.setText("Qt Quick 启动或通信失败：" + e));
            }
        } finally {
            if (child != null) {
                try { if (!child.waitFor(2, TimeUnit.SECONDS)) child.destroyForcibly(); }
                catch (InterruptedException e) { child.destroyForcibly(); }
            }
            if (work != null) {
                try (var paths = Files.walk(work.toPath())) {
                    paths.sorted(java.util.Comparator.reverseOrder()).forEach(path -> path.toFile().delete());
                } catch (IOException e) { Log.w(TAG, "临时目录未清理", e); }
            }
        }
    }
}
