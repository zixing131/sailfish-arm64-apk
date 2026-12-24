package org.sailfishos.nativequick;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.database.ContentObserver;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.BatteryManager;
import android.os.Handler;
import android.os.PowerManager;
import android.provider.Settings;
import android.util.Log;
import android.view.WindowManager;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;

/** Battery state and bidirectional display brightness bridge with Android. */
final class HostPower extends BroadcastReceiver implements AutoCloseable {
    private final QuickActivity activity;
    private final Context context;
    private final Path state;
    private final ContentObserver display;
    private final LocalSocket bound = new LocalSocket();
    private LocalServerSocket server;
    private byte[] last;
    private int overrideBrightness = -1;
    private int overrideAuto = -1;
    private volatile boolean closed;

    HostPower(QuickActivity activity, File work, Handler handler) throws IOException {
        this.activity = activity;
        context = activity.getApplicationContext();
        state = Files.createDirectory(work.toPath().resolve("power")).resolve("state");
        display = new ContentObserver(handler) {
            @Override public void onChange(boolean selfChange) {
                synchronized (HostPower.this) {
                    overrideBrightness = -1;
                    overrideAuto = -1;
                    if (!closed && last != null) publish(last.clone());
                }
            }
        };
        var filter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
        filter.addAction(PowerManager.ACTION_POWER_SAVE_MODE_CHANGED);
        if (android.os.Build.VERSION.SDK_INT >= 33)
            context.registerReceiver(this, filter, null, handler, Context.RECEIVER_NOT_EXPORTED);
        else context.registerReceiver(this, filter, null, handler);
        try {
            String ctlPath = new File(work, "power-ctl").getPath();
            try {
                bound.bind(new LocalSocketAddress(ctlPath, LocalSocketAddress.Namespace.FILESYSTEM));
                server = new LocalServerSocket(bound.getFileDescriptor());
                new Thread(this::serveControl, "SailfishPowerCtl").start();
            } catch (IOException e) {
                Log.w(QuickActivity.TAG, "亮度控制通道不可用", e);
            }
            for (String key : new String[]{Settings.System.SCREEN_BRIGHTNESS, Settings.System.SCREEN_BRIGHTNESS_MODE}) {
                try { context.getContentResolver().registerContentObserver(Settings.System.getUriFor(key), false, display); }
                catch (RuntimeException e) { Log.w(QuickActivity.TAG, "无法监听显示设置"); }
            }
            refresh();
        } catch (RuntimeException e) { close(); throw e; }
    }

    private void serveControl() {
        while (!closed && server != null) {
            try (LocalSocket client = server.accept()) {
                if (client.getPeerCredentials().getUid() != android.os.Process.myUid()) continue;
                InputStream in = client.getInputStream();
                byte[] cmd = new byte[2];
                while (!closed) {
                    int n0 = in.read();
                    if (n0 < 0) break;
                    int n1 = in.read();
                    if (n1 < 0) break;
                    cmd[0] = (byte)n0;
                    cmd[1] = (byte)n1;
                    handleControl(cmd[0] & 0xFF, cmd[1] & 0xFF);
                }
            } catch (IOException ignored) {
                if (closed) break;
            }
        }
    }

    private void handleControl(int op, int value) {
        if (closed) return;
        if (op == 1) {
            int pct = Math.max(1, Math.min(100, value));
            float frac = Math.max(0.01f, pct / 100f);
            activity.setWindowBrightness(frac);
            try {
                if (Settings.System.canWrite(context)) {
                    Settings.System.putInt(context.getContentResolver(),
                            Settings.System.SCREEN_BRIGHTNESS_MODE, Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL);
                    Settings.System.putInt(context.getContentResolver(),
                            Settings.System.SCREEN_BRIGHTNESS, Math.max(1, Math.min(255, Math.round(pct * 255f / 100f))));
                }
            } catch (RuntimeException ignored) {}
            synchronized (this) {
                overrideBrightness = pct;
                overrideAuto = 0;
                if (!closed && last != null) publish(last.clone());
            }
        } else if (op == 2) {
            boolean auto = (value != 0);
            if (auto) {
                activity.setWindowBrightness(WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE);
            }
            try {
                if (Settings.System.canWrite(context)) {
                    Settings.System.putInt(context.getContentResolver(),
                            Settings.System.SCREEN_BRIGHTNESS_MODE,
                            auto ? Settings.System.SCREEN_BRIGHTNESS_MODE_AUTOMATIC
                                 : Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL);
                }
            } catch (RuntimeException ignored) {}
            synchronized (this) {
                if (auto) overrideBrightness = -1;
                overrideAuto = auto ? 1 : 0;
                if (!closed && last != null) publish(last.clone());
            }
        }
    }

    static int percent(int level, int scale) {
        return level < 0 || scale <= 0 || level > scale ? -1 : (int)((100L * level + scale / 2) / scale);
    }

    static int brightness(int value) {
        // A dim but lit panel can round to zero in the app-facing scale. MCE starts at 1%.
        return value >= 0 && value <= 255 ? Math.max(1, percent(value, 255)) : 255;
    }

    static int automatic(int mode) {
        return mode == Settings.System.SCREEN_BRIGHTNESS_MODE_MANUAL
                || mode == Settings.System.SCREEN_BRIGHTNESS_MODE_AUTOMATIC ? mode : 255;
    }

    private int setting(String key) {
        // The provider enforces read access; canWrite() checks an unrelated write permission.
        try { return Settings.System.getInt(context.getContentResolver(), key); }
        catch (Settings.SettingNotFoundException | RuntimeException e) { return -1; }
    }

    @Override public void onReceive(Context context, Intent intent) {
        try { refresh(); }
        catch (SecurityException e) { Log.w(QuickActivity.TAG, "无法读取电池状态", e); }
    }

    private synchronized void refresh() {
        if (closed) return;
        var battery = context.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        if (battery == null) return;
        int level = battery.getBooleanExtra(BatteryManager.EXTRA_PRESENT, false)
                ? percent(battery.getIntExtra(BatteryManager.EXTRA_LEVEL, -1), battery.getIntExtra(BatteryManager.EXTRA_SCALE, -1)) : -1;
        int status = battery.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN);
        int plugged = battery.getIntExtra(BatteryManager.EXTRA_PLUGGED, -1);
        int flags = battery.getBooleanExtra(BatteryManager.EXTRA_BATTERY_LOW, false) ? 1 : 0;
        if (context.getSystemService(PowerManager.class).isPowerSaveMode()) flags |= 2;
        publish(new byte[]{(byte)level, (byte)status, (byte)plugged, (byte)flags, -1, -1});
    }

    private void publish(byte[] next) {
        // Use the app-facing Settings scale, not the panel's raw backlight range reported to adb.
        next[4] = (byte)(overrideBrightness >= 1 ? overrideBrightness : brightness(setting(Settings.System.SCREEN_BRIGHTNESS)));
        next[5] = (byte)(overrideAuto >= 0 ? overrideAuto : automatic(setting(Settings.System.SCREEN_BRIGHTNESS_MODE)));
        if (Arrays.equals(next, last)) return;
        try {
            var pending = state.resolveSibling("pending");
            Files.write(pending, next);
            Files.move(pending, state, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            last = next;
        } catch (IOException e) { Log.w(QuickActivity.TAG, "电池状态未更新", e); }
    }

    @Override public synchronized void close() {
        if (closed) return;
        closed = true;
        try { context.getContentResolver().unregisterContentObserver(display); }
        catch (RuntimeException e) { Log.w(QuickActivity.TAG, "无法取消显示设置监听"); }
        context.unregisterReceiver(this);
        try { if (server != null) server.close(); } catch (IOException ignored) {}
        try { bound.close(); } catch (IOException ignored) {}
    }
}
