package org.sailfishos.nativequick;

import android.app.Activity;
import android.app.Instrumentation;
import android.content.ComponentName;
import android.content.Intent;
import android.graphics.Bitmap;
import android.graphics.Rect;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.PixelCopy;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;

/** Both instruments dispatch touch and read pixels only on this app's SurfaceView. */
abstract class DesktopChecks extends Instrumentation {
    QuickActivity activity;
    final int[] pixels = new int[360 * 720];
    final Bitmap frame = Bitmap.createBitmap(360, 720, Bitmap.Config.ARGB_8888);
    final Bundle report = new Bundle();
    long start;

    @Override public void onCreate(Bundle args) {
        super.onCreate(args);
        QuickActivity.deviceChecks = true;
        start();
    }

    static String execute(ProcessBuilder builder, byte[] input, String program) throws Exception {
        var process = builder.start();
        try {
            try (var stdin = process.getOutputStream()) { if (input != null) stdin.write(input); }
            if (!process.waitFor(28, TimeUnit.SECONDS)) throw new IOException(program + " timeout");
            var bytes = new byte[2048];
            int n = process.getInputStream().read(bytes);
            var result = new String(bytes, 0, Math.max(0, n), StandardCharsets.UTF_8);
            if (process.exitValue() != 0) throw new IOException(program + " exit=" + process.exitValue() + " " + result);
            return result;
        } finally { if (process.isAlive()) process.destroyForcibly(); }
    }

    void checkAudioRecovery() {
        if (!QuickActivity.deviceChecks) throw new AssertionError("expected muted instrumentation");
        byte[] silence = new byte[24000 * 4];
        var track = org.sailfishos.vmprobe.PcmOutput.create();
        track.release();
        track = NativeAudio.write(track, 0, silence, 3840);
        if (track != null) {
            track.release();
            throw new AssertionError("accepted released audio output");
        }
        track = NativeAudio.write(track, 0, silence, silence.length);
        if (track == null) throw new AssertionError("audio output not rebuilt");
        try {
            for (int i = 0; i < 50 && track.getPlaybackHeadPosition() < 12000; i++) SystemClock.sleep(20);
            int head = track.getPlaybackHeadPosition();
            if (head < 12000) throw new AssertionError("rebuilt output did not advance: " + head);
            report.putInt("mutedFramesAfterOutputLoss", head);
        } finally { track.release(); }
    }

    interface Pixel { boolean matches(int r, int g, int b); }
    static final Pixel WHITE = (r, g, b) -> Math.min(r, Math.min(g, b)) > 215;
    static final Pixel CYAN = (r, g, b) -> r < 171 && g > 174 && b > 194;
    static final Pixel PINK = (r, g, b) -> r > 190 && b > 85 && g < 95;

    int count(int left, int top, int right, int bottom, Pixel color) {
        int total = 0;
        for (int y = top; y < bottom; y++) for (int x = left; x < right; x++) {
            int pixel = pixels[y * 360 + x];
            if (color.matches((pixel >> 16) & 255, (pixel >> 8) & 255, pixel & 255)) total++;
        }
        return total;
    }

    void await(String stage, BooleanSupplier matches) throws Exception {
        await(stage, matches, 20);
    }

    void await(String stage, BooleanSupplier matches, int pollMs) throws Exception {
        var screen = activity.screen;
        setDisplaySize(screen.canvasWidth, screen.canvasHeight);
        var handler = new Handler(Looper.getMainLooper());
        long deadline = SystemClock.elapsedRealtime() + 12000;
        while (SystemClock.elapsedRealtime() < deadline) {
            if (activity.checkRuntime != null && !screen.bounds.isEmpty()) {
                var rect = new Rect();
                screen.bounds.round(rect);
                var result = new CompletableFuture<Integer>();
                PixelCopy.request(screen, rect, frame, result::complete, handler);
                int status = result.get(2, TimeUnit.SECONDS);
                if (status == PixelCopy.SUCCESS) {
                    frame.getPixels(pixels, 0, 360, 0, 0, 360, 720);
                    if (matches.getAsBoolean()) {
                        if (start != 0) report.putLong(stage, SystemClock.elapsedRealtime() - start);
                        return;
                    }
                } else if (status != PixelCopy.ERROR_SOURCE_NO_DATA) throw new AssertionError("PixelCopy: " + status);
            }
            SystemClock.sleep(pollMs);
        }
        throw new AssertionError("screen did not reach " + stage);
    }

    void gesture(int x, int y, int endX, int endY, int duration) {
        gesture(x, y, endX, endY, duration, false);
    }

    long gesture(int x, int y, int endX, int endY, int duration, boolean stopBeforeRelease) {
        long down = SystemClock.uptimeMillis(), end = 0;
        int steps = Math.max(1, duration / 16);
        int release = steps + (stopBeforeRelease ? 1 : 0);
        for (int i = 0; i <= release; i++) {
            int action = i == 0 ? MotionEvent.ACTION_DOWN : i == release ? MotionEvent.ACTION_UP : MotionEvent.ACTION_MOVE;
            float fraction = Math.min(1, (float)i / steps);
            SystemClock.sleep(Math.max(0, down + Math.round(duration * fraction) - SystemClock.uptimeMillis()));
            // Measure all 800 ms of motion, then let the finger rest to separate a drag from kinetic scrolling.
            if (i > steps) SystemClock.sleep(180);
            runOnMainSync(() -> {
                var screen = activity.screen;
                if (!screen.hasWindowFocus() || !screen.isShown()) throw new AssertionError("lost native window");
                var bounds = screen.bounds;
                float px = bounds.left + (x + (endX - x) * fraction) * bounds.width() / 360;
                float py = bounds.top + (y + (endY - y) * fraction) * bounds.height() / 720;
                var touch = MotionEvent.obtain(down, SystemClock.uptimeMillis(), action, px, py, 0);
                touch.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                try { if (!screen.dispatchTouchEvent(touch)) throw new AssertionError("input not handled"); }
                finally { touch.recycle(); }
            });
            if (i == steps) end = System.nanoTime();
        }
        return end;
    }

    int settingsSlot, gallerySlot, componentsSlot, tutorialSlot, storeSlot, phoneSlot, messagesSlot, browserSlot, meecalcSlot, wetterSlot;

    private int launcherRows;

    private int iconY(int slot) {
        return launcherRows == 7 ? 47 + 101 * (slot / 4) : 53 + 118 * (slot / 4);
    }

    private int icon(int slot, Pixel color) {
        int x = 49 + 87 * (slot % 4), y = iconY(slot);
        // Normalize the compressed 720-line sample to the original six-row cell area.
        return count(x - 29, y - 29, x + 29, y + 29, color) * launcherRows / 6;
    }

    private boolean drawerReady() {
        return matchDrawer(6) || matchDrawer(7);
    }

    private boolean matchDrawer(int rows) {
        launcherRows = rows;
        settingsSlot = gallerySlot = componentsSlot = tutorialSlot = storeSlot = phoneSlot = messagesSlot = browserSlot = meecalcSlot = wetterSlot = -1;
        Pixel blue = (r, g, b) -> r < 60 && g > 130 && b > 200;
        boolean camera = false, clock = false, contacts = false;
        int found = 0;
        for (int slot = 0; slot < 16; slot++) {
            // Clock, Gallery and Settings all have orange areas; Settings also has a pale gear.
            int orange = icon(slot, (r, g, b) -> r > 220 && g > 116 && g < 218 && b < 88);
            if (orange > 1050 && icon(slot, (r, g, b) -> r > 236 && g > 225 && b > 164 && b < 211) > 350) settingsSlot = slot;
            else if (icon(slot, (r, g, b) -> r > 190 && g > 35 && g < 108 && b < 106) > 830) gallerySlot = slot;
            else if (icon(slot, (r, g, b) -> r >= 60 && r < 95 && g > 165 && g < 235 && b > 235) > 1400) storeSlot = slot;
            // RGB565 can push the browser over Tutorial's blue threshold; the globe has more white.
            else if (icon(slot, WHITE) > 560 && icon(slot, blue) > 850) browserSlot = slot;
            else if (icon(slot, blue) > 1260) tutorialSlot = slot;
            else if (icon(slot, (r, g, b) -> r > 80 && r < 165 && g > r - 25 && g < r - 4 && b > g && Math.abs(b - r) < 13) > 840) componentsSlot = slot;
            else if (icon(slot, (r, g, b) -> r < 80 && g > 130 && b < 125) > 1500) phoneSlot = slot;
            else if (icon(slot, (r, g, b) -> r > 110 && r < 165 && g > 220 && b > 210) > 800) messagesSlot = slot;
            else if (icon(slot, (r, g, b) -> r < 54 && g < 105 && b > 117) > 205) camera = true;
            else if (icon(slot, (r, g, b) -> Math.min(r, g) > 221 && b > 140 && b < 215) > 960) clock = true;
            else if (icon(slot, (r, g, b) -> r > 180 && g < 65 && b > 40 && b < 110) > 1650) contacts = true;
            else if (orange > 900) { meecalcSlot = slot; continue; }
            else if (icon(slot, (r, g, b) -> r > 170 && g > 85 && b < 100) > 50
                    && icon(slot, (r, g, b) -> r < 95 && g < 110 && b < 110) > 600) {
                wetterSlot = slot;
                continue;
            } else continue;
            found++;
        }
        return found == 11 && camera && clock && contacts && settingsSlot >= 0 && gallerySlot >= 0 && browserSlot >= 0
                && componentsSlot >= 0 && tutorialSlot >= 0 && storeSlot >= 0 && phoneSlot >= 0 && messagesSlot >= 0;
    }

    void settle() { SystemClock.sleep(350); }

    // Top-aligned Silica rows scale with the theme, not the aspect ratio of the check grid.
    private float themeScaleY;

    void setDisplaySize(int width, int height) {
        themeScaleY = 960f * BootPixels.themeRatio(width, height) / height;
    }

    int themeY(int y) { return Math.round(y * themeScaleY); }

    void returnToDrawer(String stage) throws Exception {
        settle();
        gesture(356, 350, 55, 350, 395);
        await(stage, () -> count(0, 75, 360, 718, PINK) > 14000);
        settle();
        showApps();
        settle();
    }

    void checkBundledApps(ProcessBuilder session) throws Exception {
        tapLauncher(browserSlot);
        await("browser controls", () -> count(12, 80, 314, 170, (r, g, b) -> r < 140 && g > 115 && b > 150) > 530
                && count(10, 215, 340, 365, WHITE) > 2200);
        settle();
        var cmd = new java.util.ArrayList<>(session.command());
        cmd.set(2, new java.io.File(session.directory(), "networkcheck").getPath());
        cmd.add("--browser-test");
        var probe = new ProcessBuilder(cmd).directory(session.directory()).redirectErrorStream(true);
        probe.environment().clear();
        probe.environment().putAll(session.environment());
        probe.environment().put("SFOS_DEVICE_TESTS", "1");
        // The windowless compositor must keep sending frame callbacks while Gecko handles openUrl.
        var request = new java.util.concurrent.FutureTask<>(() -> execute(probe, null, "browsercheck"));
        new Thread(request, "BrowserCheck").start();
        try {
            await("browser request", request::isDone);
            if (!request.get().contains("SFOS_BROWSER_REQUEST=sent"))
                throw new AssertionError("browser did not accept the page");
        } finally { request.cancel(true); }
        Pixel green = (r, g, b) -> r < 50 && g > 160 && b < 100;
        Pixel violet = (r, g, b) -> r > 120 && g < 80 && b > 200;
        await("browser content", () -> count(36, 185, 152, 398, green) > 17000 && count(208, 185, 324, 398, violet) > 17000);
        await("browser repaint", () -> count(36, 185, 152, 398, violet) > 17000 && count(208, 185, 324, 398, green) > 17000);
        report.putString("browser", "original Browser rendered local HTML and JavaScript style change");
        returnToDrawer("browser cover");
        Pixel prompt = (r, g, b) -> r > 65 && r < 130 && g > 130 && g < 195 && b > 160 && b < 220;
        for (int pass = 0; pass < 2; pass++) {
            tapLauncher(phoneSlot);
            await(pass == 0 ? "phone history" : "phone reactivated", () -> count(5, 90, 354, 166, CYAN) > 1200
                    && count(120, 277, 240, 453, (r, g, b) -> r < 24 && g < 50 && b < 68) > 21000);
            returnToDrawer(pass == 0 ? "phone cover" : "phone return cover");
            if (pass == 0) {
                tapLauncher(messagesSlot);
                await("messages empty state", () -> count(14, 128, 340, 370, prompt) > 6400
                        && count(120, 277, 240, 453, prompt) > 750);
                returnToDrawer("messages cover");
            }
        }
        report.putString("communicationUi", "Phone history, Messages no-account page and Phone reactivation; no call or SMS");
        tapLauncher(storeSlot);
        await("store account prompt", () -> count(195, 20, 350, 62, CYAN) > 500
                && count(65, 194, 295, 240, prompt) > 950 && count(110, 240, 250, 285, prompt) > 600
                && count(135, 659, 223, 697, WHITE) > 150);
        returnToDrawer("store cover");
        report.putString("store", "Jolla Store account needed and Retry visible, no interaction");
        tapLauncher(componentsSlot);
        await("components list", () -> count(14, 148, 325, 514, WHITE) > 2500 && count(144, 18, 348, 68, CYAN) > 720);
        settle();
        int row = themeY(412), slider = themeY(171), top = themeY(157), bottom = themeY(186);
        gesture(180, row, 180, row, 55);
        await("slider page", () -> count(60, themeY(90), 310, themeY(130), CYAN) > 620 && count(166, top, 194, bottom, WHITE) > 85);
        settle();
        gesture(180, slider, 276, slider, 500);
        await("moved slider", () -> count(166, top, 194, bottom, WHITE) < 75 && count(226, top, 283, bottom, WHITE) > 92);
        report.putString("components", "list, slider and drag verified");
        returnToDrawer("components cover");
        tapLauncher(tutorialSlot);
        await("tutorial start", () -> count(30, 196, 333, 325, WHITE) > 2800 && count(114, 533, 248, 581, WHITE) > 160);
        settle();
        gesture(180, 557, 180, 557, 55);
        await("first tutorial lesson", () -> count(114, 533, 248, 581, WHITE) < 80
                && count(0, 510, 360, 713, (r, g, b) -> r < 150 && g > 135 && b > 100) > 6000);
        report.putString("tutorial", "original welcome and first lesson verified");
    }

    boolean homeVisible() {
        return count(0, 75, 360, 718, PINK) > 25000 && count(20, 88, 340, 230, WHITE) < 2400;
    }

    void openDrawer() throws Exception {
        await("lockMs", () -> count(20, 88, 340, 230, WHITE) > 2900 && count(0, 75, 360, 718, PINK) > 3500);
        gesture(311, 330, 29, 330, 360);
        await("homeMs", this::homeVisible);
        showApps();
    }

    void showApps() throws Exception {
        int startY = 707;
        if (activity != null) {
            var metrics = activity.getWindowManager().getCurrentWindowMetrics();
            int mandatory = metrics.getWindowInsets().getInsetsIgnoringVisibility(
                    android.view.WindowInsets.Type.mandatorySystemGestures()).bottom;
            var screen = activity.screen;
            var position = new int[2];
            screen.getLocationInWindow(position);
            int safeBottom = metrics.getBounds().height() - mandatory - position[1];
            startY = Math.min(startY, safeBottom * 720 / screen.getHeight() - 9);
        }
        gesture(180, startY, 180, 90, 350);
        await("drawerMs", this::drawerReady);
    }

    void tapLauncher(int slot) {
        if (slot < 0 || slot >= 16) throw new AssertionError("launcher icon not found");
        int x = 49 + 87 * (slot % 4), y = iconY(slot);
        gesture(x, y, x, y, 55);
    }
}

/** Measurements begin in an already running instrumentation process. */
public final class StartupChecks extends DesktopChecks {
    private boolean scroll, drag;

    @Override public void onCreate(Bundle args) {
        drag = args != null && "drag".equals(args.getString("scroll"));
        scroll = drag || args != null && "true".equals(args.getString("scroll"));
        // Exercise launcher choices without changing the tester's saved preferences.
        QuickActivity.checkDisplay = switch (args == null ? "saved" : args.getString("display", "saved")) {
            case "saved" -> null;
            case "full" -> new DisplayPolicy(true, false, false);
            case "top" -> new DisplayPolicy(true, true, false);
            case "bottom" -> new DisplayPolicy(true, false, true);
            case "both" -> new DisplayPolicy(true, true, true);
            case "window" -> new DisplayPolicy(false, false, false);
            default -> throw new IllegalArgumentException("unknown display policy");
        };
        super.onCreate(args);
    }

    @Override public void onStart() {
        int result = Activity.RESULT_CANCELED;
        try {
            var launch = new Intent().setComponent(new ComponentName(getTargetContext().getPackageName(),
                    QuickActivity.class.getName())).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            start = SystemClock.elapsedRealtime();
            activity = (QuickActivity)startActivitySync(launch);
            var expected = QuickActivity.checkDisplay;
            if (expected == null) expected = DisplayPolicy.load(activity);
            var area = expected.viewport(activity.getWindowManager().getCurrentWindowMetrics());
            openDrawer();
            var screen = activity.screen;
            if (screen.canvasWidth != area.width() || screen.canvasHeight != area.height()
                    || screen.getWidth() != area.width() || screen.getHeight() != area.height())
                throw new AssertionError("desktop does not match " + area);
            report.putString("viewport", area.toShortString());
            tapLauncher(settingsSlot);
            await("settingsMs", () -> count(0, 70, 360, 715, (r, g, b) -> r < 46 && g > 20 && g < 82 && b > g && b < 106) > 180000
                    && count(0, 70, 360, 715, WHITE) > 1800 && count(211, 100, 344, 149, CYAN) > 260);
            if (scroll) {
                settle();
                screen.measureUploads = true;
                for (int i = 0; i < 8; i++) {
                    boolean up = i % 2 == 0;
                    long down = System.nanoTime();
                    long end = gesture(180, up ? 534 : 328, 180, up ? 335 : 559, 800, drag);
                    report.putString("drag" + i, down + ":" + end);
                    settle();
                    await("scroll" + i, () -> count(0, 70, 360, 715, WHITE) > 1800
                            && (count(211, 100, 344, 149, CYAN) > 260) != up);
                }
                screen.measureUploads = false;
            }
            int wlan = themeY(653);
            gesture(118, wlan, 118, wlan, 55);
            await("wlanMs", () -> count(241, 12, 352, 68, CYAN) > 300 && count(0, 70, 360, 715, WHITE) < 1100);
            result = Activity.RESULT_OK;
        } catch (Throwable e) {
            report.putString("failure", e.toString());
        } finally {
            if (activity != null) runOnMainSync(activity::finish);
            SystemClock.sleep(2500);
            finish(result, report);
        }
    }
}
