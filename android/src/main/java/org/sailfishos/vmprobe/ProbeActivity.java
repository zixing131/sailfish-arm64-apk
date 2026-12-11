package org.sailfishos.vmprobe;

import android.app.Activity;
import android.graphics.BitmapFactory;
import android.graphics.Matrix;
import android.graphics.Typeface;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.view.MotionEvent;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

public final class ProbeActivity extends Activity {
    private static final String TAG = "SailfishVmProbe";
    private static final String MARKER = "SAILFISH_PROBE_ARCH=aarch64";
    private static final String DISPLAY = "SAILFISH_PROBE_DISPLAY=ready";
    private static final String DRAG = "SAILFISH_PROBE_DRAG=received";
    private static final String[] ASSETS = {"Image", "probe.cpio.gz"};
    private volatile Process process;
    private volatile boolean closed;
    private volatile File vmDirectory;
    private Button start;
    private ImageView screen;
    private float[] dragStart;
    private ScrollView scroll;
    private TextView output;

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setOnApplyWindowInsetsListener((view, insets) -> {
            var bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom);
            return insets;
        });
        start = new Button(this);
        start.setText("Start ARM64 boot test");
        layout.addView(start);
        screen = new ImageView(this);
        screen.setContentDescription("ARM64 guest display; drag to test virtual tablet input");
        screen.setScaleType(ImageView.ScaleType.FIT_CENTER);
        screen.setVisibility(ImageView.GONE);
        screen.setOnTouchListener((view, event) -> touch(event));
        layout.addView(screen, new LinearLayout.LayoutParams(-1, 0, 3));
        scroll = new ScrollView(this);
        output = new TextView(this);
        output.setTypeface(Typeface.MONOSPACE);
        output.setTextIsSelectable(true);
        scroll.addView(output);
        layout.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));
        setContentView(layout);
        start.setOnClickListener(view -> {
            start.setEnabled(false);
            output.setText("");
            screen.setVisibility(ImageView.GONE);
            screen.setImageDrawable(null);
            dragStart = null;
            new Thread(this::boot, TAG).start();
        });
    }

    private void boot() {
        Process vm = null;
        File work = null;
        try {
            print("App UID: " + Os.getuid() + "; Android page size: " + Os.sysconf(OsConstants._SC_PAGESIZE));
            work = Files.createTempDirectory(getCacheDir().toPath(), "qemu-").toFile();
            for (String asset : ASSETS) {
                try (var stream = getAssets().open(asset)) {
                    Files.copy(stream, new File(work, asset).toPath());
                }
            }
            var app = getApplicationInfo();
            var command = new ProcessBuilder(new File(app.nativeLibraryDir, "libqemu_probe.so").getPath(),
                "-machine", "virt,gic-version=2", "-cpu", "max", "-accel", "tcg,thread=single,tb-size=64",
                "-smp", "1", "-m", "512", "-nodefaults", "-display", "none", "-monitor", "none",
                "-device", "virtio-gpu-pci", "-device", "virtio-tablet-pci",
                "-qmp", "unix:qmp.sock,server=on,wait=off",
                "-serial", "stdio", "-nic", "none", "-no-reboot", "-kernel", "Image",
                "-initrd", "probe.cpio.gz", "-append", "console=ttyAMA0 rdinit=/init quiet");
            command.directory(work);
            command.redirectErrorStream(true);
            command.environment().put("LD_LIBRARY_PATH", app.sourceDir + "!/qemu-libs");
            command.environment().put("HOME", work.getPath());
            command.environment().put("TMPDIR", work.getPath());
            vm = command.start();
            process = vm;
            vmDirectory = work;
            if (closed) return;
            final Process running = vm;
            Runnable timeout = () -> {
                if (running.isAlive()) {
                    print("Timed out waiting for guest shutdown");
                    running.destroyForcibly();
                }
            };
            start.postDelayed(timeout, 120_000);
            boolean booted = false;
            boolean displayed = false;
            boolean dragged = false;
            int code;
            try (var serial = new BufferedReader(new InputStreamReader(vm.getInputStream()))) {
                for (String line; (line = serial.readLine()) != null;) {
                    String marker = line.trim();
                    booted |= MARKER.equals(marker);
                    print(line);
                    if (DISPLAY.equals(marker)) displayed = frame(work);
                    if (DRAG.equals(marker)) dragged = frame(work);
                }
                code = vm.waitFor();
            } finally {
                start.removeCallbacks(timeout);
            }
            print(booted && displayed && dragged && code == 0
                ? "PASS: ARM64 boot, display, drag and shutdown" : "FAIL: QEMU exit " + code);
        } catch (IOException | JSONException | InterruptedException e) {
            print("FAIL: " + e);
        } finally {
            if (vm != null && vm.isAlive()) vm.destroyForcibly();
            process = null;
            vmDirectory = null;
            if (work != null) {
                for (String asset : ASSETS) new File(work, asset).delete();
                new File(work, "qmp.sock").delete();
                new File(work, "frame.png").delete();
                work.delete();
            }
            runOnUiThread(() -> { if (!closed) start.setEnabled(true); });
        }
    }

    private boolean frame(File work) throws IOException, JSONException {
        qmp(work, new JSONObject().put("execute", "screendump")
            .put("arguments", new JSONObject().put("filename", "frame.png").put("format", "png")));
        var bitmap = BitmapFactory.decodeFile(new File(work, "frame.png").getPath());
        if (bitmap == null) throw new IOException("QEMU screenshot could not be decoded");
        runOnUiThread(() -> {
            if (!closed) {
                screen.setImageBitmap(bitmap);
                screen.setVisibility(ImageView.VISIBLE);
            }
        });
        print("Guest frame: " + bitmap.getWidth() + "x" + bitmap.getHeight());
        return true;
    }

    private boolean touch(MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_CANCEL) dragStart = null;
        if (event.getActionMasked() != MotionEvent.ACTION_DOWN && event.getActionMasked() != MotionEvent.ACTION_UP) return true;
        File work = vmDirectory;
        var image = screen.getDrawable();
        if (work == null || image == null) return false;
        Matrix inverse = new Matrix();
        if (!screen.getImageMatrix().invert(inverse)) return false;
        float[] point = {event.getX(), event.getY()};
        inverse.mapPoints(point);
        point[0] = point[0] / image.getIntrinsicWidth();
        point[1] = point[1] / image.getIntrinsicHeight();
        if (event.getActionMasked() == MotionEvent.ACTION_DOWN) {
            dragStart = point[0] >= 0 && point[0] <= 1 && point[1] >= 0 && point[1] <= 1 ? point : null;
            return dragStart != null;
        }
        float[] from = dragStart;
        dragStart = null;
        if (from == null || Math.hypot(point[0] - from[0], point[1] - from[1]) < 0.02) return true;
        screen.performClick();
        new Thread(() -> {
            try {
                // shortcut: 松手后才重放一次拖动；接入实时桌面时改为连续转发触摸事件。
                qmp(work, pointer(from), button(true), pointer(point), button(false));
            } catch (IOException | JSONException e) {
                print("Drag failed: " + e.getMessage());
            }
        }, TAG + "Input").start();
        return true;
    }

    private static JSONObject pointer(float[] point) throws JSONException {
        var events = new JSONArray();
        for (int i = 0; i < 2; i++) {
            int pos = Math.round(Math.max(0, Math.min(1, point[i])) * 32767);
            events.put(new JSONObject().put("type", "abs").put("data",
                new JSONObject().put("axis", i == 0 ? "x" : "y").put("value", pos)));
        }
        return input(events);
    }

    private static JSONObject button(boolean down) throws JSONException {
        return input(new JSONArray().put(new JSONObject().put("type", "btn").put("data",
            new JSONObject().put("button", "left").put("down", down))));
    }

    private static JSONObject input(JSONArray events) throws JSONException {
        return new JSONObject().put("execute", "input-send-event")
            .put("arguments", new JSONObject().put("events", events));
    }

    private static synchronized void qmp(File work, JSONObject... commands) throws IOException, JSONException {
        try (var socket = new LocalSocket()) {
            socket.connect(new LocalSocketAddress(new File(work, "qmp.sock").getPath(),
                LocalSocketAddress.Namespace.FILESYSTEM));
            socket.setSoTimeout(4000);
            var reader = new BufferedReader(new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            var writer = new BufferedWriter(new OutputStreamWriter(socket.getOutputStream(), StandardCharsets.UTF_8));
            if (!new JSONObject(reader.readLine()).has("QMP")) throw new IOException("Missing QEMU monitor greeting");
            request(reader, writer, new JSONObject().put("execute", "qmp_capabilities"));
            for (JSONObject command : commands) request(reader, writer, command);
        }
    }

    private static void request(BufferedReader reader, BufferedWriter writer, JSONObject command)
            throws IOException, JSONException {
        writer.write(command.toString());
        writer.newLine();
        writer.flush();
        for (String line; (line = reader.readLine()) != null;) {
            var response = new JSONObject(line);
            if (response.has("error")) throw new IOException(response.getJSONObject("error").getString("desc"));
            if (response.has("return")) return;
        }
        throw new IOException("QEMU monitor disconnected");
    }

    private void print(String line) {
        Log.i(TAG, line);
        runOnUiThread(() -> {
            if (closed) return;
            output.append(line + "\n");
            scroll.post(() -> scroll.fullScroll(ScrollView.FOCUS_DOWN));
        });
    }

    @Override
    protected void onDestroy() {
        closed = true;
        Process vm = process;
        if (vm != null) vm.destroyForcibly();
        super.onDestroy();
    }
}
