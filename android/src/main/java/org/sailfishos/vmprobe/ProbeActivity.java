package org.sailfishos.vmprobe;

import android.app.Activity;
import android.graphics.BitmapFactory;
import android.graphics.Matrix;
import android.graphics.Typeface;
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

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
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
        screen.setContentDescription("ARM64 guest display; drag to test virtual touchscreen input");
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
                "-device", "virtio-gpu-pci,xres=540,yres=960", "-device", "virtio-multitouch-pci",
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
                // 在探针内加入第二触点，验证先松开第一指后另一指仍能移动。
                drag(work, from, point);
            } catch (IOException | JSONException e) {
                print("Drag failed: " + e.getMessage());
            }
        }, TAG + "Input").start();
        return true;
    }

    private static synchronized void drag(File work, float[] from, float[] to) throws IOException, JSONException {
        try (var qmp = new QmpClient(new File(work, "qmp.sock"))) {
            var points = new TouchSlots();
            points.set(7, from[0], from[1], true);
            qmp.touch(new TouchSlots(points));
            points.set(23, .25f, .6f, true);
            qmp.touch(new TouchSlots(points));
            points.set(7, to[0], to[1], false);
            points.set(23, .75f, .6f, false);
            qmp.touch(new TouchSlots(points));
            points.release(7);
            qmp.touch(new TouchSlots(points));
            points.set(23, .5f, .6f, false);
            qmp.touch(points);
            qmp.touch(new TouchSlots());
        }
    }

    private static synchronized void qmp(File work, JSONObject command) throws IOException, JSONException {
        try (var qmp = new QmpClient(new File(work, "qmp.sock"))) {
            qmp.execute(command);
        }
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
