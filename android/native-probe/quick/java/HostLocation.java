package org.sailfishos.nativequick;

import android.Manifest;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;

import org.json.JSONObject;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.List;

/**
 * Native Android LocationManager (GPS + Network + Fused) bridge backing Sailfish OS's
 * org.freedesktop.Geoclue.Master D-Bus service. Tracks location strictly on-demand while
 * at least one Sailfish client holds an active GeoClue reference.
 */
final class HostLocation implements AutoCloseable {
    private static final String TAG = QuickActivity.TAG;
    private final QuickActivity activity;
    private final Context context;
    private final LocationManager locManager;
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final HandlerThread looperThread;
    private final Handler locHandler;
    private final Object writeLock = new Object();
    private final Object stateLock = new Object();

    private volatile LocalSocket activeClient;
    private volatile boolean closing;
    private boolean wantTracking;
    private boolean registered;
    private long minTimeMs = 1000L;
    private long lastGpsTimeMs;
    private float lastGpsAcc = Float.MAX_VALUE;
    private boolean loggedFirstFix;
    private long lastDisabledHintMs;

    private final LocationListener listener = new LocationListener() {
        @Override public void onLocationChanged(Location loc) {
            if (!closing && loc != null) handleLocation(loc);
        }
        @Override public void onProviderEnabled(String provider) {
            if (!closing) sendState();
        }
        @Override public void onProviderDisabled(String provider) {
            if (!closing) sendState();
        }
        @SuppressWarnings("deprecation")
        @Override public void onStatusChanged(String provider, int status, Bundle extras) {}
    };

    private final BroadcastReceiver providerReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context ctx, Intent intent) {
            if (closing) return;
            sendState();
            synchronized (stateLock) {
                if (wantTracking && hasLocationPerm()) {
                    locHandler.post(HostLocation.this::resubscribeOnHandler);
                }
            }
        }
    };

    HostLocation(QuickActivity activity, File work) throws IOException {
        this.activity = activity;
        this.context = activity.getApplicationContext();
        this.locManager = context.getSystemService(LocationManager.class);
        this.looperThread = new HandlerThread("SailfishLocationLooper");
        this.looperThread.start();
        this.locHandler = new Handler(looperThread.getLooper());

        String sockPath = new File(work, "loc-bridge").getPath();
        try {
            bound.bind(new LocalSocketAddress(sockPath, LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            looperThread.quitSafely();
            bound.close();
            throw e;
        }

        IntentFilter filter = new IntentFilter(LocationManager.PROVIDERS_CHANGED_ACTION);
        filter.addAction(LocationManager.MODE_CHANGED_ACTION);
        if (Build.VERSION.SDK_INT >= 33) {
            context.registerReceiver(providerReceiver, filter, Context.RECEIVER_EXPORTED);
        } else {
            context.registerReceiver(providerReceiver, filter);
        }
        new Thread(this::acceptLoop, "SailfishLocBridge").start();
        Log.i(TAG, "SFOS_LOC_BRIDGE=listening");
    }

    private boolean hasLocationPerm() {
        return context.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
                || context.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION) == PackageManager.PERMISSION_GRANTED;
    }

    private boolean isLocationEnabled() {
        if (locManager == null) return false;
        try {
            return locManager.isLocationEnabled();
        } catch (Throwable t) {
            return true;
        }
    }

    void refreshState() {
        if (closing) return;
        sendState();
        synchronized (stateLock) {
            if (wantTracking && !registered && hasLocationPerm()) {
                locHandler.post(this::resubscribeOnHandler);
            }
        }
    }

    void onPermissionResult(boolean granted) {
        if (closing) return;
        sendState();
        if (granted) {
            synchronized (stateLock) {
                if (wantTracking) {
                    locHandler.post(this::resubscribeOnHandler);
                }
            }
        }
    }

    private void sendState() {
        try {
            JSONObject obj = new JSONObject();
            obj.put("evt", "state");
            obj.put("enabled", isLocationEnabled());
            obj.put("hasPerm", hasLocationPerm());
            sendJson(obj);
        } catch (Exception ignored) {}
    }

    private void sendJson(JSONObject obj) {
        LocalSocket client = activeClient;
        if (client == null || closing) return;
        byte[] payload = obj.toString().getBytes(StandardCharsets.UTF_8);
        synchronized (writeLock) {
            try {
                DataOutputStream out = new DataOutputStream(client.getOutputStream());
                out.writeInt(payload.length);
                out.write(payload);
                out.flush();
            } catch (IOException ignored) {}
        }
    }

    private void acceptLoop() {
        while (!closing) {
            LocalSocket client;
            try {
                client = server.accept();
            } catch (IOException e) {
                break;
            }
            activeClient = client;
            Log.i(TAG, "SFOS_LOC_BRIDGE=client-connected");
            sendState();
            try (LocalSocket s = client;
                 DataInputStream in = new DataInputStream(s.getInputStream())) {
                while (!closing) {
                    int len = in.readInt();
                    if (len <= 0 || len > 65536) break;
                    byte[] buf = new byte[len];
                    in.readFully(buf);
                    handleCommand(new String(buf, StandardCharsets.UTF_8));
                }
            } catch (IOException ignored) {
            } finally {
                if (activeClient == client) activeClient = null;
                stopTracking();
            }
        }
    }

    private void handleCommand(String raw) {
        try {
            JSONObject msg = new JSONObject(raw);
            String cmd = msg.optString("cmd", "");
            if ("start".equals(cmd)) {
                long iv = msg.optLong("interval_ms", minTimeMs);
                startTracking(iv);
            } else if ("stop".equals(cmd)) {
                stopTracking();
            } else if ("interval".equals(cmd)) {
                long iv = clampInterval(msg.optLong("ms", 1000L));
                synchronized (stateLock) {
                    if (iv != minTimeMs) {
                        minTimeMs = iv;
                        if (wantTracking && registered && hasLocationPerm()) {
                            locHandler.post(this::resubscribeOnHandler);
                        }
                    }
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "位置指令解析失败", e);
        }
    }

    private static long clampInterval(long ms) {
        if (ms < 500L) return 500L;
        if (ms > 60000L) return 60000L;
        return ms;
    }

    private void startTracking(long intervalMs) {
        synchronized (stateLock) {
            wantTracking = true;
            minTimeMs = clampInterval(intervalMs);
        }
        if (!hasLocationPerm()) {
            Log.i(TAG, "SFOS_LOC_PERM=requesting");
            activity.requestLocationPermissions();
            sendState();
            return;
        }
        if (!isLocationEnabled()) {
            long now = SystemClock.uptimeMillis();
            if (now - lastDisabledHintMs > 15_000L) {
                lastDisabledHintMs = now;
                activity.runOnUiThread(() -> android.widget.Toast.makeText(
                        activity, Tr.s("请先在 Android 系统中开启位置信息开关", "Turn on Location in Android first"), android.widget.Toast.LENGTH_SHORT).show());
            }
        }
        locHandler.post(this::resubscribeOnHandler);
    }

    private void stopTracking() {
        synchronized (stateLock) {
            wantTracking = false;
            registered = false;
        }
        locHandler.post(() -> {
            if (locManager != null) {
                try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}
            }
        });
    }

    private void resubscribeOnHandler() {
        if (closing || locManager == null) return;
        boolean want;
        long interval;
        synchronized (stateLock) {
            want = wantTracking;
            interval = minTimeMs;
        }
        if (!want || !hasLocationPerm()) return;
        try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}

        // Push the freshest cached fix immediately so map apps snap onto position without waiting for GNSS cold lock.
        Location bestLast = pickBestLastKnown();
        if (bestLast != null) handleLocation(bestLast);

        List<String> allProviders;
        try { allProviders = locManager.getAllProviders(); }
        catch (Throwable t) { return; }

        int subCount = 0;
        String[] preferred = Build.VERSION.SDK_INT >= 31
                ? new String[]{LocationManager.GPS_PROVIDER, LocationManager.FUSED_PROVIDER, LocationManager.NETWORK_PROVIDER}
                : new String[]{LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
        for (String provider : preferred) {
            if (allProviders == null || !allProviders.contains(provider)) continue;
            try {
                locManager.requestLocationUpdates(provider, interval, 0f, listener, looperThread.getLooper());
                subCount++;
            } catch (RuntimeException e) {
                Log.w(TAG, "位置提供器不可用 " + provider + ": " + e.getMessage());
            }
        }
        synchronized (stateLock) {
            registered = subCount > 0;
        }
        Log.i(TAG, "SFOS_LOC_PROVIDERS=subscribed count=" + subCount + " interval=" + interval + "ms");
        sendState();
    }

    private Location pickBestLastKnown() {
        if (locManager == null || !hasLocationPerm()) return null;
        String[] providers = Build.VERSION.SDK_INT >= 31
                ? new String[]{LocationManager.FUSED_PROVIDER, LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER}
                : new String[]{LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER};
        Location best = null;
        long nowMs = System.currentTimeMillis();
        for (String p : providers) {
            Location loc;
            try { loc = locManager.getLastKnownLocation(p); }
            catch (RuntimeException e) { continue; }
            if (loc == null) continue;
            long ageMs = Math.abs(nowMs - loc.getTime());
            if (ageMs > 24L * 3600L * 1000L && loc.getTime() > 0) continue;
            if (best == null) {
                best = loc;
            } else {
                long bestAge = Math.abs(nowMs - best.getTime());
                // Prefer significantly fresher fix (> 2 min newer) or much better accuracy within similar freshness.
                if (ageMs + 120_000L < bestAge) {
                    best = loc;
                } else if (Math.abs(ageMs - bestAge) <= 120_000L && loc.hasAccuracy() && best.hasAccuracy()
                        && loc.getAccuracy() < best.getAccuracy()) {
                    best = loc;
                }
            }
        }
        return best;
    }

    private void handleLocation(Location loc) {
        if (loc == null) return;
        double lat = loc.getLatitude();
        double lon = loc.getLongitude();
        if (Double.isNaN(lat) || Double.isNaN(lon)) return;
        String prov = loc.getProvider() != null ? loc.getProvider() : "";
        boolean isGps = LocationManager.GPS_PROVIDER.equals(prov);
        long monoNow = SystemClock.uptimeMillis();
        if (isGps) {
            lastGpsTimeMs = monoNow;
            lastGpsAcc = loc.hasAccuracy() ? loc.getAccuracy() : 15f;
        } else if (LocationManager.NETWORK_PROVIDER.equals(prov)) {
            // Do not let a coarse cell/Wi-Fi fix pull the marker away while live GPS is locked.
            if (lastGpsTimeMs > 0 && (monoNow - lastGpsTimeMs) < 10_000L && lastGpsAcc <= 35f
                    && (!loc.hasAccuracy() || loc.getAccuracy() > 60f)) {
                return;
            }
        }

        long timeSec = loc.getTime() / 1000L;
        if (timeSec <= 0) timeSec = System.currentTimeMillis() / 1000L;
        boolean hasAlt = loc.hasAltitude();
        boolean hasAcc = loc.hasAccuracy();
        boolean hasVAcc = Build.VERSION.SDK_INT >= 26 && loc.hasVerticalAccuracy();
        boolean hasSpeed = loc.hasSpeed();
        boolean hasBearing = loc.hasBearing();
        boolean satellite = isGps || (hasAcc && loc.getAccuracy() <= 25f);

        try {
            JSONObject obj = new JSONObject();
            obj.put("evt", "fix");
            obj.put("lat", lat);
            obj.put("lon", lon);
            obj.put("hasAlt", hasAlt);
            if (hasAlt) obj.put("alt", loc.getAltitude());
            obj.put("hasAcc", hasAcc);
            if (hasAcc) obj.put("hAcc", (double) loc.getAccuracy());
            obj.put("hasVAcc", hasVAcc);
            if (hasVAcc) obj.put("vAcc", (double) loc.getVerticalAccuracyMeters());
            obj.put("hasSpeed", hasSpeed);
            if (hasSpeed) obj.put("speedMps", (double) loc.getSpeed());
            obj.put("hasBearing", hasBearing);
            if (hasBearing) obj.put("bearing", (double) loc.getBearing());
            obj.put("timeSec", timeSec);
            obj.put("satellite", satellite);
            sendJson(obj);
            if (!loggedFirstFix) {
                loggedFirstFix = true;
                Log.i(TAG, "SFOS_LOC_FIX=1 provider=" + prov + " acc=" + (hasAcc ? Math.round(loc.getAccuracy()) : -1) + "m");
            }
        } catch (Exception ignored) {}
    }

    @Override public void close() {
        closing = true;
        try { context.unregisterReceiver(providerReceiver); } catch (Throwable ignored) {}
        if (locManager != null) {
            try { locManager.removeUpdates(listener); } catch (Throwable ignored) {}
        }
        try { server.close(); } catch (IOException ignored) {}
        try { bound.close(); } catch (IOException ignored) {}
        LocalSocket c = activeClient;
        if (c != null) {
            try { c.close(); } catch (IOException ignored) {}
        }
        looperThread.quitSafely();
    }
}
