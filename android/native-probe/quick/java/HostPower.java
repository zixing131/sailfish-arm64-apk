package org.sailfishos.nativequick;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.database.ContentObserver;
import android.os.BatteryManager;
import android.os.Handler;
import android.os.PowerManager;
import android.provider.Settings;
import android.util.Log;
import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;

/** Read-only battery and display settings; Android owns both policies. */
final class HostPower extends BroadcastReceiver implements AutoCloseable {
    private final Context context;
    private final Path state;
    private final ContentObserver display;
    private byte[] last;
    private boolean closed;

    HostPower(Context activity, File work, Handler handler) throws IOException {
        context = activity.getApplicationContext();
        state = Files.createDirectory(work.toPath().resolve("power")).resolve("state");
        display = new ContentObserver(handler) {
            @Override public void onChange(boolean selfChange) {
                synchronized (HostPower.this) {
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
            for (String key : new String[]{Settings.System.SCREEN_BRIGHTNESS, Settings.System.SCREEN_BRIGHTNESS_MODE}) {
                try { context.getContentResolver().registerContentObserver(Settings.System.getUriFor(key), false, display); }
                catch (RuntimeException e) { Log.w(QuickActivity.TAG, "无法监听显示设置"); }
            }
            refresh();
        } catch (RuntimeException e) { close(); throw e; }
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
        next[4] = (byte)brightness(setting(Settings.System.SCREEN_BRIGHTNESS));
        next[5] = (byte)automatic(setting(Settings.System.SCREEN_BRIGHTNESS_MODE));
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
    }
}
