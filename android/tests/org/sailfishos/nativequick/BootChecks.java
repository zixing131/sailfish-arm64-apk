package org.sailfishos.nativequick;

import android.app.Activity;
import android.graphics.Insets;
import android.graphics.Point;
import android.graphics.Rect;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.view.Display;
import android.view.WindowInsets;
import android.view.WindowMetrics;
import java.io.BufferedReader;
import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;
import org.sailfishos.vmprobe.NativeTouch;

/** Tests only this package's private Wayland frames. Never inject Android input or open an Activity. */
public final class BootChecks extends DesktopChecks {
    private NativeTouch touch;
    private BootPixels sampler;
    private final ByteBuffer request = ByteBuffer.allocate(NativeTouch.BYTES);
    private ByteBuffer[] slots;
    private DataInputStream in;
    private OutputStream out;
    private volatile String captureSize, themeRatio, lipstickPid, gpuPid;
    private volatile boolean wizard, wizardExited, components, tutorial, store, services, ofono, registry;
    private volatile boolean meecalcStarted, wetterStarted, addonExited;
    private int frames, expectedApps = 11;
    private String transport, localRpm, removeRpm;

    @Override public void onCreate(android.os.Bundle args) {
        transport = args == null ? null : args.getString("transport");
        localRpm = args == null ? null : args.getString("local_rpm");
        removeRpm = args == null ? null : args.getString("remove_rpm");
        super.onCreate(args);
    }

    private static void checkViewport(WindowMetrics metrics, DisplayPolicy policy, Rect expected, int expectedBars) {
        var viewport = policy.viewport(metrics);
        int bars = policy.visibleBars();
        if (!expected.equals(viewport) || bars != expectedBars)
            throw new AssertionError("expected " + expected + " bars=" + expectedBars
                    + ", got " + viewport + " bars=" + bars);
    }

    private void checkDisplayPolicy() {
        int status = WindowInsets.Type.statusBars(), navigation = WindowInsets.Type.navigationBars();
        var insets = new WindowInsets.Builder()
                .setInsetsIgnoringVisibility(status, Insets.of(0, 48, 0, 0))
                .setInsetsIgnoringVisibility(navigation, Insets.of(0, 0, 24, 48))
                .setVisible(WindowInsets.Type.systemBars(), false)
                .setInsetsIgnoringVisibility(WindowInsets.Type.displayCutout(), Insets.of(12, 96, 0, 0))
                .setInsetsIgnoringVisibility(WindowInsets.Type.mandatorySystemGestures(), Insets.of(0, 0, 0, 80))
                .build();
        var metrics = new WindowMetrics(new Rect(0, 0, 1080, 2400), insets);
        checkViewport(metrics, new DisplayPolicy(true, false, false), new Rect(0, 0, 1080, 2400), 0);
        checkViewport(metrics, new DisplayPolicy(true, true, false), new Rect(0, 96, 1080, 2400), status);
        checkViewport(metrics, new DisplayPolicy(true, false, true), new Rect(0, 0, 1080, 2320), navigation);
        checkViewport(metrics, new DisplayPolicy(true, true, true), new Rect(0, 96, 1080, 2320), status | navigation);
        checkViewport(metrics, new DisplayPolicy(false, false, false), new Rect(12, 96, 1056, 2320), status | navigation);
        report.putString("displayPolicy", "five viewports and visible bar masks verified");
    }

    private int state() {
        var context = getTargetContext();
        int keyguard = QuickRuntime.keyguard(context);
        if (keyguard != 1 || !context.getSystemService(PowerManager.class).isInteractive())
            throw new IllegalStateException("requires a securely unlocked host");
        return keyguard;
    }

    private void tick() {
        try {
            touch.write(request, state());
            out.write(request.array());
            out.flush();
            int message = in.readInt();
            if (message == -1) return;
            int slot = QuickFrame.desktopSlot(message, sampler.height);
            sampler.sample(slots[slot], QuickFrame.format(message), pixels);
            frames++;
        } catch (IOException e) { throw new IllegalStateException("private session stopped", e); }
    }

    @Override void await(String stage, BooleanSupplier matches, int pollMs) {
        long deadline = SystemClock.elapsedRealtime() + 12000;
        while (SystemClock.elapsedRealtime() < deadline) {
            tick();
            if (frames > 0 && matches.getAsBoolean()) {
                if (!report.containsKey(stage)) report.putLong(stage, SystemClock.elapsedRealtime() - start);
                return;
            }
            SystemClock.sleep(Math.min(pollMs, 16));
        }
        throw new AssertionError("private desktop did not reach " + stage);
    }

    @Override void settle() {
        long end = SystemClock.uptimeMillis() + 350;
        while (SystemClock.uptimeMillis() < end) { tick(); SystemClock.sleep(15); }
    }

    @Override void gesture(int x, int y, int endX, int endY, int duration) {
        int steps = Math.max(1, duration / 16);
        long down = SystemClock.uptimeMillis();
        for (int i = 0; i <= steps; i++) {
            float f = (float)i / steps;
            SystemClock.sleep(Math.max(0, down + Math.round(duration * f) - SystemClock.uptimeMillis()));
            touch.set(0, (x + (endX - x) * f) / BootPixels.WIDTH, (y + (endY - y) * f) / BootPixels.HEIGHT, i == 0);
            touch.finish(i == 0 ? 0 : -1, i == steps ? 0 : -1);
            tick();
        }
    }

    private boolean setupDone() {
        var home = getTargetContext().getFilesDir();
        return new File(home, ".config/jolla-startupwizard-usersession-done").isFile()
                || new File(home, ".jolla-startupwizard-usersession-done").isFile();
    }

    private void checkGpu(ProcessBuilder session) throws Exception {
        var dir = session.directory();
        var driver = new File(dir, "libvulkan_freedreno.so");
        var executable = new File(dir, "gpucheck");
        if (!session.environment().containsKey("SFOS_GPU")) return;
        if (!driver.isFile() || !executable.isFile()) throw new AssertionError("incomplete GPU test kit");
        session.environment().put("SFOS_DEVICE_TESTS", "1");
        var probe = new ProcessBuilder(new File(dir, "ld-linux-aarch64.so.1").getPath(), "--inhibit-cache",
                executable.getPath()).directory(dir).redirectErrorStream(true);
        probe.environment().clear();
        probe.environment().putAll(session.environment());
        String output = execute(probe, null, "gpucheck");
        if (!output.contains("SFOS_GPU_CHECK=clear-readback") || !output.contains("SFOS_GPU_DEVICE="))
            throw new AssertionError("GPU readback not confirmed");
        report.putString("vulkan", output.trim());
    }

    private void check(ProcessBuilder session, android.content.Context context) throws Exception {
        boolean firstStart = !setupDone();
        var child = session.start();
        var handler = new Handler(Looper.getMainLooper());
        Runnable timeout = child::destroyForcibly;
        handler.postDelayed(timeout, 95000);
        try {
            new Thread(() -> {
                try (var lines = new BufferedReader(new InputStreamReader(child.getErrorStream()))) {
                    for (String line; (line = lines.readLine()) != null;) {
                        if (line.startsWith("SFOS_GPU_SWAP pid=") && line.contains(" renderer=ANGLE ")
                                && line.contains("Vulkan") && line.contains("Adreno") && gpuPid == null)
                            gpuPid = line.substring(line.indexOf("pid=") + 4, line.indexOf(" renderer="));
                        if (line.startsWith("SFOS_GPU_SWAP ") || line.startsWith("SFOS_APP_EXIT=")
                                || line.contains("error while loading shared libraries") || line.contains("Wayland client exited")
                                || line.startsWith("SFOS_SESSION_ERROR=") || line.startsWith("SFOS_SERVICES=")
                                || line.startsWith("SFOS_CONTACTS_INIT_ERROR=") || line.startsWith("SFOS_SERVICE_FAILED=")
                                || line.equals("SFOS_COMMUNICATIONS=ready")
                                || line.startsWith("SFOS_KEYGUARD=") || line.startsWith("SFOS_DCONF="))
                            android.util.Log.i(QuickActivity.TAG, line);
                        if (line.equals("SFOS_SERVICES=timed:1 profiled:1")) services = true;
                        if (line.equals("SFOS_OFONO=ready version=8")) ofono = true;
                        if (line.equals("SFOS_APP_START=store-client")) store = true;
                        if (store && line.equals("SFOS_INSTALLED_APPS=" + expectedApps)) registry = true;
                        if (line.equals("SFOS_APP_START=harbour-meecalc")) meecalcStarted = true;
                        if (line.startsWith("SFOS_QML_APP=harbour-geosphere-wetter")) wetterStarted = true;
                        if (line.startsWith("SFOS_APP_EXIT=harbour-")) addonExited = true;
                        if (line.contains("harbour-") || line.contains("QML") || line.contains("file://")
                                || line.contains("Error") || line.contains("ReferenceError"))
                            android.util.Log.i(QuickActivity.TAG, line);
                        if (line.startsWith("SFOS_THEME /desktop/sailfish/silica/theme_pixel_ratio="))
                            themeRatio = line.substring(line.indexOf('=') + 1);
                        if (line.startsWith("SFOS_LIPSTICK_SURFACE pid=") && line.contains(" size=")) {
                            lipstickPid = line.substring(line.indexOf("pid=") + 4, line.indexOf(" size="));
                            captureSize = line.substring(line.indexOf(" size=") + 6);
                        }
                        if (line.equals("SFOS_APP_START=jolla-startupwizard")) wizard = true;
                        if (line.equals("SFOS_WIZARD_EXIT=0")) wizardExited = true;
                        if (line.equals("SFOS_APP_START=silicacomponentgallery-qt5")) components = true;
                        if (line.equals("SFOS_APP_START=sailfish-tutorial")) tutorial = true;
                    }
                } catch (IOException e) { if (child.isAlive()) android.util.Log.w(QuickActivity.TAG, "native test log stopped"); }
            }, "BootLog").start();
            in = new DataInputStream(child.getInputStream());
            out = child.getOutputStream();
            await("firstFrameMs", () -> captureSize != null && services && ofono);
            if (session.environment().containsKey("SFOS_GPU")) {
                await("gpuSwapMs", () -> lipstickPid.equals(gpuPid));
                report.putString("renderer", "Lipstick pid=" + lipstickPid + " ANGLE Vulkan Adreno swap verified");
            }
            report.putString("captureSize", captureSize);
            report.putString("themeRatio", themeRatio);
            if (!captureSize.equals(sampler.width + "x" + sampler.height)
                    || themeRatio == null || Double.parseDouble(themeRatio) != BootPixels.themeRatio(sampler.width, sampler.height))
                throw new AssertionError("unexpected desktop " + captureSize + " theme ratio " + themeRatio);
            report.putString("services", "timed USER, profiled ringtone level and ofonod v8 enumeration verified via D-Bus");
            if (firstStart) {
                // Never send input to setup dialogs, accept terms or manufacture a completion marker.
                await("wizardExitMs", () -> wizard && wizardExited && setupDone());
                settle();
            }
            if (firstStart && homeVisible()) showApps();
            else openDrawer();
            checkOptionalApps(context);
            checkBundledApps(session);
            if (!store || !components || !tutorial || !setupDone()) throw new AssertionError("missing launch or setup state");
            if (!registry) throw new AssertionError("missing Store installed package query");
            report.putString("registry", expectedApps + " installed RPM identities served to Store");
            report.putInt("frames", frames);
            state();
            var dir = session.directory();
            var accounts = dir.toPath().resolve("store-data/accounts.db");
            if (!Files.isRegularFile(accounts, java.nio.file.LinkOption.NOFOLLOW_LINKS) || Files.size(accounts) == 0)
                throw new AssertionError("Store did not initialize its empty session database");
            var check = new ProcessBuilder(new File(dir, "ld-linux-aarch64.so.1").getPath(), "--inhibit-cache",
                    new File(dir, "alarmcheck").getPath()).directory(dir).redirectErrorStream(true);
            var env = check.environment();
            env.clear();
            env.putAll(session.environment());
            env.put("SFOS_DEVICE_TESTS", "1");
            env.put("HOME", dir.getCanonicalPath());
            env.put("XDG_CONFIG_HOME", dir.getCanonicalPath() + "/.config");
            env.put("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=" + dir.getCanonicalPath() + "/device-bus");
            env.put("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + dir.getCanonicalPath() + "/user-bus");
            if (!execute(check, null, "alarmcheck").contains("SFOS_ALARM_CHECK=disabled-save-reload-delete"))
                throw new AssertionError("private alarm not verified");
            report.putString("alarm", "disabled save, model reload and deletion verified");
            var fileops = new ProcessBuilder(new File(dir, "ld-linux-aarch64.so.1").getPath(), "--inhibit-cache",
                    new File(dir, "networkcheck").getPath(), "--fileops-test").directory(dir).redirectErrorStream(true);
            fileops.environment().clear();
            fileops.environment().putAll(env);
            String fileopsOut = execute(fileops, null, "fileops-test");
            if (!fileopsOut.contains("SFOS_FILEOPS_CHECK=on-demand-verified"))
                throw new AssertionError("on-demand fileoperationsd not verified: " + fileopsOut);
            report.putString("fileOperations", "on-demand D-Bus activation, owner PID, introspection and isolated Copy/Rename/Delete verified");
            var acct = new ProcessBuilder(new File(dir, "ld-linux-aarch64.so.1").getPath(), "--inhibit-cache",
                    new File(dir, "networkcheck").getPath(), "--accounts-test").directory(dir).redirectErrorStream(true);
            acct.environment().clear();
            acct.environment().putAll(session.environment());
            acct.environment().put("SFOS_DEVICE_TESTS", "1");
            acct.environment().put("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=" + dir.getCanonicalPath() + "/device-bus");
            acct.environment().put("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + dir.getCanonicalPath() + "/user-bus");
            String acctOut = execute(acct, null, "accounts-test");
            if (!acctOut.contains("SFOS_ACCOUNTS_CHECK=signond-oauth2-password-jolla-ready"))
                throw new AssertionError("Accounts/SignOn not verified: " + acctOut);
            report.putString("accounts", acctOut.trim());
            // Verify targetSdk 28 allows executing an ARM64 ELF unpacked into writable files/ and rpmdec works.
            if (context.getApplicationInfo().targetSdkVersion != 28)
                throw new AssertionError("expected targetSdkVersion=28, got " + context.getApplicationInfo().targetSdkVersion);
            File copiedElf = new File(context.getFilesDir(), ".exec-probe-rpmdec");
            try {
                Files.copy(new File(dir, "rpmdec").toPath(), copiedElf.toPath(), java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                copiedElf.setExecutable(true, false);
                var probePb = new ProcessBuilder(new File(dir, "ld-linux-aarch64.so.1").getPath(), "--inhibit-cache",
                        copiedElf.getPath(), "zstd").directory(dir).redirectErrorStream(true);
                probePb.environment().clear();
                probePb.environment().put("LD_LIBRARY_PATH", dir.getPath());
                // Empty zstd frame (magic 28 b5 2f fd, FHD=0x20 single-segment 1-byte FCS=0, raw empty block 01 00 00).
                byte[] emptyZstd = new byte[]{0x28, (byte) 0xb5, 0x2f, (byte) 0xfd, 0x20, 0x00, 0x01, 0x00, 0x00};
                Process p = probePb.start();
                try (var os = p.getOutputStream()) { os.write(emptyZstd); }
                byte[] outBytes = p.getInputStream().readAllBytes();
                if (!p.waitFor(5, TimeUnit.SECONDS) || p.exitValue() != 0 || outBytes.length != 0)
                    throw new AssertionError("files/ ELF execution failed under targetSdk 28: exit=" + p.exitValue()
                            + " out=" + new String(outBytes, java.nio.charset.StandardCharsets.UTF_8));
                report.putString("targetSdk28ElfExec", "verified ARM64 ELF + zstd execution directly from writable files/");
            } finally {
                Files.deleteIfExists(copiedElf.toPath());
            }
            if (transport != null) {
                state();
                NetworkChecks.run(getTargetContext(), session, report, transport);
            }
            out.close();
            if (!child.waitFor(5, TimeUnit.SECONDS) || child.exitValue() != 0) throw new AssertionError("unclean exit");
        } finally {
            report.putBoolean("firstStart", firstStart);
            report.putBoolean("wizard", wizard);
            report.putBoolean("wizardExited", wizardExited);
            handler.removeCallbacks(timeout);
            if (child.isAlive()) { child.destroyForcibly(); child.waitFor(2, TimeUnit.SECONDS); }
        }
    }

    private void saveSample(android.content.Context context, String name) {
        var dir = context.getExternalFilesDir(null);
        if (dir == null) return;
        var bmp = android.graphics.Bitmap.createBitmap(BootPixels.WIDTH, BootPixels.HEIGHT, android.graphics.Bitmap.Config.ARGB_8888);
        for (int y = 0; y < BootPixels.HEIGHT; y++) {
            for (int x = 0; x < BootPixels.WIDTH; x++) {
                int c = pixels[y * BootPixels.WIDTH + x];
                bmp.setPixel(x, y, 0xff000000 | c);
            }
        }
        try (var outFile = new java.io.FileOutputStream(new File(dir, name))) {
            bmp.compress(android.graphics.Bitmap.CompressFormat.PNG, 100, outFile);
        } catch (IOException ignored) { } finally { bmp.recycle(); }
    }

    private void checkOptionalApps(android.content.Context context) throws Exception {
        if (meecalcSlot < 0) throw new AssertionError("bundled MeeCalc launcher icon not found");
        tapLauncher(meecalcSlot);
        Pixel equalsOrange = (r, g, b) -> r > 180 && g > 90 && g < 180 && b < 50;
        Pixel bright = (r, g, b) -> r > 140 || g > 140 || b > 140;
        // Wait until the full-screen MeeCalc window covers home/drawer wallpaper and renders keypad + '='.
        await("meecalc ready", () -> meecalcStarted
                && count(0, 75, 360, 718, PINK) < 200
                && count(230, 590, 355, 715, equalsOrange) > 300
                && count(20, 180, 340, 690, WHITE) > 400);
        settle();
        // Reset any persisted display value with 'C' so repeated runs always start from 0.
        gesture(67, 200, 67, 200, 55);
        settle();
        int initialDisplay = count(15, 20, 290, 170, bright);
        // 12 + 34 = 46 on MeeCalc's 6x3 keypad.
        int[][] seq = {{67, 560}, {180, 560}, {293, 290}, {293, 560}, {67, 470}, {293, 650}};
        for (int[] key : seq) {
            gesture(key[0], key[1], key[0], key[1], 55);
            settle();
        }
        int resultDisplay = count(15, 20, 290, 170, bright);
        saveSample(context, "meecalc-result.png");
        if (addonExited || resultDisplay <= initialDisplay)
            throw new AssertionError("meecalc calculation display did not update: " + initialDisplay + " -> " + resultDisplay);
        report.putString("meecalc", "real ARM64 ELF launched and computed 12+34 (display bright " + initialDisplay + "->" + resultDisplay + ")");
        returnToDrawer("meecalc cover");
        boolean expectWetter = expectedApps == 13;
        if (expectWetter && wetterSlot < 0) {
            saveSample(context, "drawer-missing-wetter.png");
            throw new AssertionError("installed JollaWetter launcher icon not found");
        }
        if (!expectWetter && wetterSlot >= 0)
            throw new AssertionError("unexpected JollaWetter launcher icon after removal");
        if (wetterSlot >= 0) {
            tapLauncher(wetterSlot);
            await("wetter ready", () -> wetterStarted
                    && count(0, 75, 360, 718, PINK) < 200
                    && count(15, 30, 345, 520, WHITE) > 300);
            settle();
            saveSample(context, "wetter-ui.png");
            if (addonExited) throw new AssertionError("harbour-geosphere-wetter exited unexpectedly");
            report.putString("wetter", "noarch QML app launched via restricted runner and rendered UI");
            returnToDrawer("wetter cover");
        }
    }

    @SuppressWarnings("deprecation")
    @Override public void onStart() {
        int result = Activity.RESULT_CANCELED;
        File work = null;
        try {
            var context = getTargetContext();
            if (!"org.sailfishos.nativeboot".equals(context.getPackageName())) throw new AssertionError("wrong package");
            var home = context.getFilesDir().toPath();
            if ("1".equals(removeRpm)) {
                boolean removed = LocalRpm.remove(home);
                report.putBoolean("localRpmRemoved", removed);
            }
            if (localRpm != null) {
                var ext = context.getExternalFilesDir(null);
                var src = new File(ext, localRpm);
                try (var stream = Files.newInputStream(src.toPath())) {
                    LocalRpm.install(home, stream);
                }
                report.putBoolean("localRpmInstalled", LocalRpm.installed(home));
            }
            expectedApps = 12 + (LocalRpm.installed(home) ? 1 : 0);
            state();
            checkDisplayPolicy();
            start = SystemClock.elapsedRealtime();
            // Leave room for the nested alarm-test and device lock socket in sockaddr_un.
            var name = "b-" + java.util.UUID.randomUUID().toString().substring(0, 8);
            work = Files.createDirectory(context.getCacheDir().toPath().resolve(name)).toFile();
            var isolated = Files.createDirectory(work.toPath().resolve("alarm-test"));
            android.system.Os.chmod(isolated.toString(), 0700);
            var session = QuickRuntime.prepare(context, isolated.toFile(), true);
            checkGpu(session);
            var env = session.environment();
            var dir = session.directory();
            var display = context.getSystemService(DisplayManager.class).getDisplay(Display.DEFAULT_DISPLAY);
            if (display == null) throw new IllegalStateException("default display unavailable");
            var size = new Point();
            display.getRealSize(size);
            slots = QuickRuntime.mapFrames(dir, env, size.x, size.y);
            touch = new NativeTouch(size.x, size.y);
            sampler = new BootPixels(size.x, size.y);
            setDisplaySize(size.x, size.y);
            try (var network = new HostNetwork(context, dir, env);
                 var power = new HostPower(context, dir, network.handler);
                 var muted = new NativeAudio(context, dir, env)) {
                muted.setResumed(false);
                check(session, context);
            }
            checkAudioRecovery();
            result = Activity.RESULT_OK;
        } catch (Throwable failure) { report.putString("failure", failure.toString()); }
        finally {
            if (work != null) QuickRuntime.clean(work);
            finish(result, report);
        }
    }
}
