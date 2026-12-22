package org.sailfishos.nativequick;

import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.TrafficStats;
import android.os.BatteryManager;
import android.os.Bundle;
import android.os.PowerManager;
import android.provider.Settings;
import java.io.File;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** Observe the host's default network without requesting, binding or switching transports. */
final class NetworkChecks {
    private static String transport(NetworkCapabilities caps) {
        if (caps == null) throw new AssertionError("Android default network lost");
        return caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) ? "vpn"
                : caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) ? "wifi"
                : caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) ? "cellular"
                : caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) ? "ethernet"
                : caps.hasTransport(NetworkCapabilities.TRANSPORT_BLUETOOTH) ? "bluetooth" : "unknown";
    }

    private static void checkDisplayValues() {
        if (HostPower.brightness(-1) != 255 || HostPower.brightness(0) != 1 || HostPower.brightness(1) != 1
                || HostPower.brightness(93) != 36 || HostPower.brightness(94) != 37
                || HostPower.brightness(128) != 50 || HostPower.brightness(129) != 51
                || HostPower.brightness(255) != 100 || HostPower.brightness(256) != 255
                || HostPower.automatic(-1) != 255 || HostPower.automatic(0) != 0
                || HostPower.automatic(1) != 1 || HostPower.automatic(2) != 255)
            throw new AssertionError("display setting conversion");
    }

    private static int readSetting(Context context, String key) {
        try { return Settings.System.getInt(context.getContentResolver(), key); }
        catch (Settings.SettingNotFoundException | RuntimeException e) { return -1; }
    }

    static void run(Context context, ProcessBuilder session, Bundle report, String required) throws Exception {
        checkDisplayValues();
        var manager = context.getSystemService(ConnectivityManager.class);
        var route = manager.getActiveNetwork();
        var caps = manager.getNetworkCapabilities(route);
        String transport = transport(caps);
        if (required != null && (!required.equals(transport) || !java.util.Set.of("wifi", "cellular").contains(required)))
            throw new AssertionError("requested transport unavailable, default=" + transport + "; probe not started");
        if (manager.getBoundNetworkForProcess() != null) throw new AssertionError("unexpected process network binding");
        var ready = new CountDownLatch(1);
        var watch = new ConnectivityManager.NetworkCallback() {
            volatile boolean changed;
            @Override public void onAvailable(Network network) { if (!route.equals(network)) changed = true; }
            @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities current) {
                if (!route.equals(network) || !transport.equals(transport(current))) changed = true;
                ready.countDown();
            }
            @Override public void onLost(Network network) { changed = true; }
            @Override public void onBlockedStatusChanged(Network network, boolean blocked) { if (blocked) changed = true; }
        };
        manager.registerDefaultNetworkCallback(watch);
        String network;
        int beforeBrightness, beforeMode;
        try {
            if (!ready.await(3, TimeUnit.SECONDS) || watch.changed) throw new AssertionError("default network not stable");
            var cmd = new ArrayList<>(session.command());
            cmd.set(2, new File(session.directory(), "networkcheck").getPath());
            var builder = new ProcessBuilder(cmd).directory(session.directory()).redirectErrorStream(true);
            builder.environment().clear();
            builder.environment().putAll(session.environment());
            beforeBrightness = readSetting(context, Settings.System.SCREEN_BRIGHTNESS);
            beforeMode = readSetting(context, Settings.System.SCREEN_BRIGHTNESS_MODE);
            int uid = android.os.Process.myUid();
            long rx = TrafficStats.getUidRxBytes(uid), tx = TrafficStats.getUidTxBytes(uid);
            network = DesktopChecks.execute(builder, null, "networkcheck");
            if (!network.contains("SFOS_DNS_TLS=verified")) throw new AssertionError("HTTPS not verified");
            // UID totals can lag a completed request. Keep the same route watcher and never resend.
            long received = TrafficStats.getUidRxBytes(uid) - rx, sent = TrafficStats.getUidTxBytes(uid) - tx;
            for (int i = 0; i < 20 && !watch.changed && (received == 0 || sent == 0); i++) {
                Thread.sleep(100);
                received = TrafficStats.getUidRxBytes(uid) - rx;
                sent = TrafficStats.getUidTxBytes(uid) - tx;
            }
            if (rx < 0 || tx < 0 || received <= 0 || sent <= 0) throw new AssertionError("no UID traffic evidence");
            caps = manager.getNetworkCapabilities(route);
            if (!transport.equals(transport(caps)) || !route.equals(manager.getActiveNetwork()) || watch.changed)
                throw new AssertionError("default network changed during HTTPS");
            report.putString("transfer", transport + " stable default, UID rx/tx bytes=" + received + "/" + sent);
        } finally { manager.unregisterNetworkCallback(watch); }
        String state = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
                && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED) ? "online" : "ready";
        if (!network.contains("SFOS_NETWORK_STATE=" + state + " type=" + transport + "\n"))
            throw new AssertionError("ConnMan and Android disagree: " + network);
        if (!network.contains("SFOS_QML_SERVICES=alarms:1 profile:1\n")) throw new AssertionError("Sailfish service models");
        if (!network.contains("SFOS_OFONO_MODEMS=empty\n")) throw new AssertionError("unexpected modem enumeration");
        report.putString("ofono", "GetModems verified, Android modem not attached");
        if (!network.contains("SFOS_COMMUNICATIONS=empty-accounts-no-provider-history-ready\n"))
            throw new AssertionError("communications services not verified");
        report.putString("communications", "Telepathy: no accounts; voicecall: no providers; CommHistory interface verified");
        report.putString("serviceModels", "alarm and countdown models populated, sound profile loaded");
        report.putString("ConnMan", transport + " " + state + " verified by Sailfish QML");
        var status = Files.readAllBytes(session.directory().toPath().resolve("connectivity/network"));
        if (status.length != 4) throw new AssertionError("invalid Android network snapshot");
        boolean mobileDefault = transport.equals("cellular");
        boolean mobile = mobileDefault || (status[1] & 16) != 0;
        if (!network.contains("SFOS_CELLULAR=" + (mobile ? 1 : 0) + " default=" + (mobileDefault ? 1 : 0) + "\n"))
            throw new AssertionError("cellular transport does not match Android snapshot");
        report.putString("cellular", mobileDefault ? "default" : mobile ? "secondary, not used for HTTPS" : "not observed");
        int bluetooth = HostNetwork.bluetooth(context);
        String expected = "SFOS_BLUETOOTH_STATE=" + bluetooth + " adapters=" + (bluetooth >= 2 ? 1 : 0);
        if (!network.contains(expected + "\n") || !network.contains("SFOS_BLUETOOTH_PRIVATE=empty"))
            throw new AssertionError("BluezQt and Android disagree or test package exposed devices: " + network);
        report.putString("Bluetooth", switch (bluetooth) {
            case 0 -> "no adapter";
            case 1 -> "hardware present, permission not granted, no adapter exposed";
            case 2 -> "adapter off";
            case 3 -> "adapter on";
            default -> throw new AssertionError("invalid adapter state");
        });
        if (HostPower.percent(1, 3) != 33 || HostPower.percent(3, 8) != 38 || HostPower.percent(0, 100) != 0
                || HostPower.percent(1, 0) != -1 || HostPower.percent(101, 100) != -1 || HostPower.percent(-1, 100) != -1)
            throw new AssertionError("battery percentage conversion");
        var battery = context.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        int percent = context.getSystemService(BatteryManager.class).getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY);
        int power = battery.getIntExtra(BatteryManager.EXTRA_STATUS, -1) - 1;
        int source = switch (battery.getIntExtra(BatteryManager.EXTRA_PLUGGED, -1)) {
            case 0 -> 0;
            case BatteryManager.BATTERY_PLUGGED_USB -> 1;
            case BatteryManager.BATTERY_PLUGGED_WIRELESS -> 5;
            default -> 6;
        };
        boolean saving = context.getSystemService(PowerManager.class).isPowerSaveMode();
        String powerState = percent + ":" + power + ":" + source + ":" + saving;
        if (!network.contains("SFOS_POWER=" + powerState + "\n")) throw new AssertionError("battery mismatch: " + network);
        report.putString("power", "Sailfish and Android agree: percent:state:source:saver=" + powerState);
        int raw = readSetting(context, Settings.System.SCREEN_BRIGHTNESS);
        if (raw >= 0) report.putInt("brightnessWithDefault", Settings.System.getInt(context.getContentResolver(), Settings.System.SCREEN_BRIGHTNESS, -1));
        int brightness = raw >= 0 && raw <= 255 ? Math.max(1, Math.round(raw * 100f / 255)) : 255;
        int mode = readSetting(context, Settings.System.SCREEN_BRIGHTNESS_MODE);
        if (raw != beforeBrightness || mode != beforeMode) throw new AssertionError("display changed during probe: "
                + beforeBrightness + ":" + beforeMode + " -> " + raw + ":" + mode);
        String display = brightness + ":" + (mode == 0 || mode == 1 ? mode : 255);
        if (!("\n" + network).contains("\nSFOS_DISPLAY_CONFIG=" + display + "\n"))
            throw new AssertionError("display mismatch, Android=" + display + ": " + network);
        report.putString("displayConfig", "Android setting=" + raw + ", verified Sailfish percent:auto=" + display + " (255 unavailable)");
        report.putString("HTTPS", "Sailfish Qt: DNS, peer certificate, HTTP 200, repository digest verified");
    }
}
