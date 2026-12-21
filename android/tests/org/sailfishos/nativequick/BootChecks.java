package org.sailfishos.nativequick;

import android.app.Activity;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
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
    private final NativeTouch touch = new NativeTouch(360, 720);
    private final ByteBuffer request = ByteBuffer.allocate(NativeTouch.BYTES);
    private ByteBuffer[] slots;
    private DataInputStream in;
    private OutputStream out;
    private volatile boolean lipstick, wizard, wizardExited, components, tutorial, services;
    private int frames;
    private String transport;

    @Override public void onCreate(android.os.Bundle args) {
        transport = args == null ? null : args.getString("transport");
        super.onCreate(args);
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
            int slot = QuickFrame.desktopSlot(message);
            BootPixels.decode(slots[slot], message >> 1, pixels);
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
            touch.set(0, (x + (endX - x) * f) / 360, (y + (endY - y) * f) / 720, i == 0);
            touch.finish(i == 0 ? 0 : -1, i == steps ? 0 : -1);
            tick();
        }
    }

    private boolean setupDone() {
        var home = getTargetContext().getFilesDir();
        return new File(home, ".config/jolla-startupwizard-usersession-done").isFile()
                || new File(home, ".jolla-startupwizard-usersession-done").isFile();
    }

    private void check(ProcessBuilder session) throws Exception {
        boolean firstStart = !setupDone();
        var child = session.start();
        var handler = new Handler(Looper.getMainLooper());
        Runnable timeout = child::destroyForcibly;
        handler.postDelayed(timeout, 65000);
        try {
            new Thread(() -> {
                try (var lines = new BufferedReader(new InputStreamReader(child.getErrorStream()))) {
                    for (String line; (line = lines.readLine()) != null;) {
                        if (line.equals("SFOS_SERVICES=timed:1 profiled:1")) services = true;
                        if (line.startsWith("SFOS_LIPSTICK_SURFACE ")) lipstick = true;
                        if (line.equals("SFOS_APP_START=jolla-startupwizard")) wizard = true;
                        if (line.equals("SFOS_WIZARD_EXIT=0")) wizardExited = true;
                        if (line.equals("SFOS_APP_START=silicacomponentgallery-qt5")) components = true;
                        if (line.equals("SFOS_APP_START=sailfish-tutorial")) tutorial = true;
                    }
                } catch (IOException e) { if (child.isAlive()) android.util.Log.w(QuickActivity.TAG, "native test log stopped"); }
            }, "BootLog").start();
            in = new DataInputStream(child.getInputStream());
            out = child.getOutputStream();
            await("firstFrameMs", () -> lipstick && services);
            report.putString("services", "timed USER and profiled ringtone level verified via D-Bus");
            if (firstStart) {
                // Never send input to setup dialogs, accept terms or manufacture a completion marker.
                await("wizardExitMs", () -> wizard && wizardExited && setupDone());
                settle();
            }
            if (firstStart && homeVisible()) showApps();
            else openDrawer();
            checkBundledApps();
            if (!components || !tutorial || !setupDone()) throw new AssertionError("missing launch or setup state");
            report.putInt("frames", frames);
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

    @Override public void onStart() {
        int result = Activity.RESULT_CANCELED;
        File work = null;
        try {
            var context = getTargetContext();
            if (!"org.sailfishos.nativeboot".equals(context.getPackageName())) throw new AssertionError("wrong package");
            state();
            start = SystemClock.elapsedRealtime();
            work = Files.createTempDirectory(context.getCacheDir().toPath(), "boot-").toFile();
            var session = QuickRuntime.prepare(context, work, true);
            var env = session.environment();
            slots = QuickRuntime.mapFrames(work);
            try (var network = new HostNetwork(context, work, env);
                 var power = new HostPower(context, work, network.handler);
                 var muted = new NativeAudio(context, work, env)) {
                muted.setResumed(false);
                check(session);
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
