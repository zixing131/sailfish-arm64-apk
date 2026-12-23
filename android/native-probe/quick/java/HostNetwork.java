package org.sailfishos.nativequick;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.wifi.WifiManager;
import android.os.Handler;
import android.os.HandlerThread;
import android.provider.Settings;
import android.util.Base64;
import android.util.Log;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.net.UnknownHostException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.HashSet;
import java.security.KeyStore;
import java.util.Map;
import javax.net.ssl.TrustManagerFactory;
import javax.net.ssl.X509TrustManager;

/** Resolve in the current Android network on each query, including VPN and Private DNS. */
final class HostNetwork implements AutoCloseable {
    private final Context context;
    private final ConnectivityManager manager;
    private final WifiManager wifi;
    private final HandlerThread monitor = new HandlerThread("SailfishNetwork");
    final Handler handler;
    private final Path state;
    private Network active;
    private NetworkCapabilities capabilities;
    private byte[] published;
    private String publishedIp;
    private final BluetoothProfiles.Foreground paired;
    private BluetoothProfiles profiles;
    private volatile LocalSocket pairedSocket;
    private final ConnectivityManager.NetworkCallback changes = new ConnectivityManager.NetworkCallback() {
        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            active = network;
            capabilities = caps;
            publish();
        }
        @Override public void onLinkPropertiesChanged(Network network, LinkProperties lp) {
            active = network;
            publishWlanIp();
        }
        @Override public void onLost(Network network) {
            if (!network.equals(active)) return;
            active = null;
            capabilities = null;
            publish();
        }
    };
    // A passive callback does not bring up mobile data, change the default route or send probe traffic.
    private final HashSet<Network> mobile = new HashSet<>(), unblocked = new HashSet<>();
    private final ConnectivityManager.NetworkCallback cellular = new ConnectivityManager.NetworkCallback() {
        @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
            if (validated(caps)) mobile.add(network);
            else mobile.remove(network);
            publish();
        }
        @Override public void onBlockedStatusChanged(Network network, boolean unavailable) {
            if (unavailable) unblocked.remove(network);
            else unblocked.add(network);
            publish();
        }
        @Override public void onLost(Network network) {
            mobile.remove(network);
            unblocked.remove(network);
            publish();
        }
    };
    private final BroadcastReceiver radios = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            publish();
            sendPaired();
        }
    };
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private volatile boolean closing;

    HostNetwork(Context context, File work, Map<String, String> env) throws Exception {
        this.context = context.getApplicationContext();
        manager = context.getSystemService(ConnectivityManager.class);
        wifi = context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_WIFI)
                ? this.context.getSystemService(WifiManager.class) : null;
        state = Files.createDirectory(work.toPath().resolve("connectivity")).resolve("network");
        var trust = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        trust.init((KeyStore)null);
        var ca = new File(work, "ca.pem");
        try (var out = Files.newBufferedWriter(ca.toPath(), StandardCharsets.US_ASCII)) {
            for (var tm : trust.getTrustManagers()) if (tm instanceof X509TrustManager x509) {
                for (var certificate : x509.getAcceptedIssuers()) {
                    out.write("-----BEGIN CERTIFICATE-----\n");
                    out.write(Base64.encodeToString(certificate.getEncoded(), Base64.DEFAULT));
                    out.write("-----END CERTIFICATE-----\n");
                }
            }
        }
        if (ca.length() == 0) throw new IOException("Android 没有可用的根证书");
        var anchors = Files.createDirectories(work.toPath().resolve("etc/pki/ca-trust/source/anchors"));
        var trustLink = anchors.resolve("android.pem");
        if (!Files.exists(trustLink, java.nio.file.LinkOption.NOFOLLOW_LINKS))
            Files.createSymbolicLink(trustLink, ca.toPath());
        var pkiCerts = Files.createDirectories(work.toPath().resolve("etc/pki/tls/certs"));
        var pkiBundle = pkiCerts.resolve("ca-bundle.crt");
        if (!Files.exists(pkiBundle, java.nio.file.LinkOption.NOFOLLOW_LINKS))
            Files.createSymbolicLink(pkiBundle, ca.toPath());
        var sslCerts = Files.createDirectories(work.toPath().resolve("etc/ssl/certs"));
        var sslBundle = sslCerts.resolve("ca-certificates.crt");
        if (!Files.exists(sslBundle, java.nio.file.LinkOption.NOFOLLOW_LINKS))
            Files.createSymbolicLink(sslBundle, ca.toPath());
        env.put("SSL_CERT_FILE", ca.getPath());
        env.put("CURL_CA_BUNDLE", ca.getPath());
        String path = new File(work, "resolver").getPath();
        try {
            bound.bind(new LocalSocketAddress(path, LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            bound.close();
            throw e;
        }
        env.put("SFOS_RESOLVER", path);
        monitor.start();
        try {
            handler = new Handler(monitor.getLooper());
            paired = new BluetoothProfiles.Foreground(handler::post, this::sendPaired, () -> {
                closeProfiles();
                writePaired(new BluetoothProfiles.Snapshot());
            });
            snapshot();
            manager.registerDefaultNetworkCallback(changes, handler);
            var request = new NetworkRequest.Builder().addTransportType(NetworkCapabilities.TRANSPORT_CELLULAR)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET).build();
            try { manager.registerNetworkCallback(request, cellular, handler); }
            catch (SecurityException | IllegalArgumentException e) { Log.w(QuickActivity.TAG, "无法监测辅助蜂窝网络"); }
            handler.post(this::snapshot); // Cover a loss between the initial read and callback registration.
            var filter = new IntentFilter(WifiManager.WIFI_STATE_CHANGED_ACTION);
            filter.addAction(Intent.ACTION_AIRPLANE_MODE_CHANGED);
            filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
            filter.addAction(BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED);
            filter.addAction(android.bluetooth.BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED);
            filter.addAction(android.bluetooth.BluetoothHeadset.ACTION_CONNECTION_STATE_CHANGED);
            filter.addAction(android.bluetooth.BluetoothHearingAid.ACTION_CONNECTION_STATE_CHANGED);
            if (android.os.Build.VERSION.SDK_INT >= 33)
                filter.addAction(android.bluetooth.BluetoothLeAudio.ACTION_LE_AUDIO_CONNECTION_STATE_CHANGED);
            filter.addAction(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
            filter.addAction(BluetoothDevice.ACTION_ALIAS_CHANGED);
            filter.addAction(BluetoothDevice.ACTION_NAME_CHANGED);
            filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
            filter.addAction(BluetoothDevice.ACTION_ACL_DISCONNECTED);
            if (android.os.Build.VERSION.SDK_INT >= 33)
                // Bluetooth broadcasts originate in a separate privileged app. Ignore all broadcast extras.
                this.context.registerReceiver(radios, filter, null, handler, Context.RECEIVER_EXPORTED);
            else this.context.registerReceiver(radios, filter, null, handler);
            new Thread(this::serve, "SailfishDNS").start();
        } catch (RuntimeException e) { close(); throw e; }
    }

    void refreshRadios() {
        if (!closing) handler.post(this::publish);
    }

    // 0: no hardware, 1: present but not authorized, 2: off, 3: on.
    static int bluetooth(Context context) {
        if (!context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH)) return 0;
        if (android.os.Build.VERSION.SDK_INT >= 31 && context.getApplicationInfo().targetSdkVersion >= 31
                && context.checkSelfPermission(android.Manifest.permission.BLUETOOTH_CONNECT)
                != PackageManager.PERMISSION_GRANTED) return 1;
        try {
            var manager = context.getSystemService(BluetoothManager.class);
            var adapter = manager == null ? null : manager.getAdapter();
            return adapter == null ? 0 : adapter.isEnabled() ? 3 : 2;
        } catch (SecurityException e) { return 1; }
    }

    synchronized void pairedDevices(boolean visible) {
        if (closing || !"org.sailfishos.nativedesktop".equals(context.getPackageName())) return;
        paired.setVisible(visible);
        if (!visible) cancelPairedRead();
    }

    private void cancelPairedRead() {
        var socket = pairedSocket;
        if (socket != null) try { socket.shutdownInput(); } catch (IOException ignored) { }
    }

    private void closeProfiles() {
        if (profiles != null) profiles.close();
        profiles = null;
    }

    private void watchProfiles(BluetoothAdapter adapter) {
        profiles = new BluetoothProfiles((id, proxy) -> {
            try { adapter.closeProfileProxy(id, proxy); }
            catch (RuntimeException ignored) { }
        }, handler::post, this::sendPaired);
        for (int id : new int[]{BluetoothProfile.A2DP, BluetoothProfile.HEADSET, BluetoothProfile.HEARING_AID, BluetoothProfile.LE_AUDIO}) {
            if (id == BluetoothProfile.LE_AUDIO && android.os.Build.VERSION.SDK_INT < 33) continue;
            if (!paired.visible()) break;
            try { adapter.getProfileProxy(context, profiles, id); }
            catch (SecurityException | IllegalArgumentException | UnsupportedOperationException ignored) { }
        }
    }

    private BluetoothProfiles.Snapshot pairedSnapshot() throws IOException {
        var snapshot = new BluetoothProfiles.Snapshot();
        if (bluetooth(context) != 3) {
            closeProfiles();
            return snapshot;
        }
        var manager = context.getSystemService(BluetoothManager.class);
        var adapter = manager == null ? null : manager.getAdapter();
        if (adapter == null) {
            closeProfiles();
            return snapshot;
        }
        if (profiles == null) watchProfiles(adapter);
        // An available audio output is not evidence of a Bluetooth connection.
        for (var profile : profiles.available()) {
            try {
                for (var item : profile.getConnectedDevices()) snapshot.connected.add(item.getAddress());
            } catch (SecurityException | IllegalStateException | UnsupportedOperationException ignored) { }
        }
        if (context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE)) {
            for (int profile : new int[]{BluetoothProfile.GATT, BluetoothProfile.GATT_SERVER}) {
                try {
                    for (var item : manager.getConnectedDevices(profile)) snapshot.connected.add(item.getAddress());
                } catch (IllegalArgumentException | UnsupportedOperationException ignored) { }
            }
        }
        for (var device : adapter.getBondedDevices()) {
            String address = device.getAddress();
            if (!BluetoothAdapter.checkBluetoothAddress(address)) continue;
            String name = device.getAlias();
            if (name == null || name.isEmpty()) name = device.getName();
            if (name == null || name.isEmpty()) name = "Bluetooth device";
            byte[] label = name.replaceAll("[\\p{Cc}\\p{Cf}]", " ").getBytes(StandardCharsets.UTF_8);
            var type = device.getBluetoothClass();
            snapshot.addBonded(address, label, type == null ? 0 : type.getDeviceClass());
        }
        return snapshot;
    }

    private void sendPaired() {
        if (!paired.visible()) return;
        BluetoothProfiles.Snapshot snapshot;
        try { snapshot = pairedSnapshot(); }
        catch (IOException | RuntimeException e) {
            if (e instanceof SecurityException) closeProfiles();
            Log.w(QuickActivity.TAG, "已配对设备不可用");
            snapshot = new BluetoothProfiles.Snapshot();
        }
        if (paired.visible()) writePaired(snapshot);
    }

    private void writePaired(BluetoothProfiles.Snapshot snapshot) {
        // Unlike the four radio flags, identifiers must never be written to the session directory or logs.
        try (var socket = new LocalSocket()) {
            socket.connect(new LocalSocketAddress(state.getParent().resolveSibling("paired").toString(), LocalSocketAddress.Namespace.FILESYSTEM));
            if (socket.getPeerCredentials().getUid() != android.os.Process.myUid()) return;
            socket.setSoTimeout(1500);
            socket.getOutputStream().write(paired.frame(snapshot));
            pairedSocket = socket;
            if (!paired.visible()) return;
            int ack = socket.getInputStream().read();
            synchronized (this) {
                if (!closing && paired.confirm(snapshot, ack))
                    Log.i(QuickActivity.TAG, "SFOS_BT_BONDED_CONNECTED_BLUEZ_ACK");
            }
        } catch (IOException e) {
            if (!closing && paired.visible()) Log.w(QuickActivity.TAG, "无法刷新蓝牙设备列表");
        } finally { pairedSocket = null; }
    }

    private void snapshot() {
        active = manager.getActiveNetwork();
        capabilities = active == null ? null : manager.getNetworkCapabilities(active);
        publish();
    }

    private static boolean validated(NetworkCapabilities caps) {
        return caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
                && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED);
    }

    // Only publish the default route, radio flags and optional signal strength. Never persist SSIDs or addresses.
    private void publish() {
        if (closing) return;
        var caps = capabilities;
        int type = 0, flags = 0, strength = 255;
        if (caps != null) {
            if (caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) type = 4;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) type = 1;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) type = 2;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) type = 3;
            else if (caps.hasTransport(NetworkCapabilities.TRANSPORT_BLUETOOTH)) type = 5;
            else type = 6;
            if (validated(caps)) flags |= 1;
            int dbm = caps.getSignalStrength();
            if (type == 1 && dbm >= -127 && dbm < 0) strength = Math.min(100, Math.max(0, 2 * (dbm + 100)));
        }
        if (wifi != null) flags |= wifi.isWifiEnabled() ? 6 : 2;
        if (Settings.Global.getInt(context.getContentResolver(), Settings.Global.AIRPLANE_MODE_ON, 0) != 0) flags |= 8;
        if (!java.util.Collections.disjoint(mobile, unblocked)) flags |= 16;
        byte[] next = {(byte)type, (byte)flags, (byte)strength, (byte)bluetooth(context)};
        publishWlanIp();
        if (Arrays.equals(next, published)) return;
        try {
            var pending = state.resolveSibling("pending");
            Files.write(pending, next);
            Files.move(pending, state, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            published = next;
        } catch (IOException e) { if (!closing) Log.w(QuickActivity.TAG, "无法同步网络状态", e); }
    }

    private String pickIpv4(Network net) {
        if (net == null) return "";
        LinkProperties lp;
        try { lp = manager.getLinkProperties(net); } catch (RuntimeException e) { return ""; }
        if (lp == null) return "";
        for (LinkAddress la : lp.getLinkAddresses()) {
            var addr = la.getAddress();
            if (addr instanceof java.net.Inet4Address && !addr.isLoopbackAddress() && !addr.isLinkLocalAddress()) {
                String host = addr.getHostAddress();
                if (host != null && !host.isEmpty()) return host;
            }
        }
        return "";
    }

    private void publishWlanIp() {
        if (closing) return;
        String wifiIp = "", ethIp = "", activeIp = "";
        try {
            if (active != null) {
                var caps = capabilities != null ? capabilities : manager.getNetworkCapabilities(active);
                String ip = pickIpv4(active);
                if (!ip.isEmpty()) {
                    if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) wifiIp = ip;
                    else if (caps != null && caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) ethIp = ip;
                    else activeIp = ip;
                }
            }
            if (wifiIp.isEmpty()) {
                for (Network net : manager.getAllNetworks()) {
                    var caps = manager.getNetworkCapabilities(net);
                    if (caps == null) continue;
                    if (caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
                        String ip = pickIpv4(net);
                        if (!ip.isEmpty()) { wifiIp = ip; break; }
                    } else if (ethIp.isEmpty() && caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) {
                        ethIp = pickIpv4(net);
                    }
                }
            }
        } catch (RuntimeException ignored) { }
        String chosen = !wifiIp.isEmpty() ? wifiIp : !ethIp.isEmpty() ? ethIp : activeIp;
        if (chosen.equals(publishedIp)) return;
        try {
            var tmp = state.resolveSibling("wlan-ip.tmp");
            Files.write(tmp, (chosen + "\n").getBytes(StandardCharsets.US_ASCII));
            Files.move(tmp, state.resolveSibling("wlan-ip"), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            publishedIp = chosen;
        } catch (IOException ignored) { }
    }

    private void serve() {
        while (!closing) {
            try (var client = server.accept()) {
                if (client.getPeerCredentials().getUid() != android.os.Process.myUid()) continue;
                client.setSoTimeout(2500);
                var in = new DataInputStream(client.getInputStream());
                int length = in.readUnsignedByte();
                if (length < 1 || length > 254) continue;
                byte[] data = new byte[length];
                in.readFully(data);
                String host = new String(data, StandardCharsets.US_ASCII);
                if (!host.matches("[a-zA-Z0-9._-]+")) continue;
                var out = client.getOutputStream();
                var net = manager.getActiveNetwork();
                if (net == null) { out.write(255); continue; }
                try {
                    var result = net.getAllByName(host);
                    int n = Math.min(result.length, 16);
                    out.write(n);
                    for (int i = 0; i < n; i++) {
                        byte[] address = result[i].getAddress();
                        out.write(address.length);
                        out.write(address);
                    }
                } catch (UnknownHostException e) { out.write(0); }
            } catch (IOException e) {
                if (!closing) Log.w(QuickActivity.TAG, "DNS 请求未完成", e);
            }
        }
    }

    @Override public synchronized void close() {
        if (closing) return;
        closing = true;
        if (paired != null) paired.setVisible(false);
        cancelPairedRead();
        try { manager.unregisterNetworkCallback(changes); } catch (IllegalArgumentException ignored) { }
        try { manager.unregisterNetworkCallback(cellular); } catch (IllegalArgumentException ignored) { }
        try { context.unregisterReceiver(radios); } catch (IllegalArgumentException ignored) { }
        monitor.quitSafely();
        try { android.system.Os.shutdown(bound.getFileDescriptor(), android.system.OsConstants.SHUT_RDWR); }
        catch (android.system.ErrnoException ignored) { }
        try { server.close(); } catch (IOException ignored) { }
        try { bound.close(); } catch (IOException ignored) { }
    }
}
