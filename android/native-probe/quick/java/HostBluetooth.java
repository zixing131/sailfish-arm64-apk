package org.sailfishos.nativequick;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattServer;
import android.bluetooth.BluetoothGattServerCallback;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothServerSocket;
import android.bluetooth.BluetoothSocket;
import android.bluetooth.le.AdvertiseCallback;
import android.bluetooth.le.AdvertiseData;
import android.bluetooth.le.AdvertiseSettings;
import android.bluetooth.le.BluetoothLeAdvertiser;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.os.ParcelUuid;
import android.provider.Settings;
import android.system.Os;
import android.system.OsConstants;
import android.util.Base64;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.DataInputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Native Android Bluetooth/BLE/GATT/RFCOMM bridge backing Sailfish OS's org.bluez D-Bus service.
 * Communicates with bluez.h over a private AF_UNIX socket (<work>/bt-bridge) with SCM_RIGHTS fd
 * passing for full-duplex RFCOMM streams.
 */
final class HostBluetooth implements AutoCloseable {
    private static final String TAG = QuickActivity.TAG;
    private final QuickActivity activity;
    private final Context context;
    private final BluetoothManager btManager;
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private volatile LocalSocket activeClient;
    private final Object writeLock = new Object();
    private volatile boolean closing;

    private final Map<String, AdvertiseCallback> activeAdvs = new ConcurrentHashMap<>();
    private final Map<String, byte[]> gattCharValues = new ConcurrentHashMap<>();
    private final Map<String, List<BluetoothGattService>> gattAppServices = new ConcurrentHashMap<>();
    private final Object gattServerLock = new Object();
    private BluetoothGattServer gattServer;
    private volatile int pendingGattAddId = -1;
    private final java.util.ArrayDeque<BluetoothGattService> pendingGattQueue = new java.util.ArrayDeque<>();

    private final Object scanLock = new Object();
    private ScanCallback activeScanCallback;
    private Set<String> scanFilterUuids = new HashSet<>();
    private final Map<String, Long> scanThrottle = new ConcurrentHashMap<>();

    private static final class GattClientState {
        BluetoothGatt gatt;
        volatile int connectReqId = -1;
        volatile int readReqId = -1;
        volatile boolean connected = false;
    }
    private final Map<String, GattClientState> gattClients = new ConcurrentHashMap<>();

    private static final class RfcommListener {
        final String uuid;
        final BluetoothServerSocket serverSocket;
        volatile boolean stopped;
        RfcommListener(String uuid, BluetoothServerSocket ss) { this.uuid = uuid; this.serverSocket = ss; }
    }
    private final Map<String, RfcommListener> rfcommListeners = new ConcurrentHashMap<>();
    private final List<BluetoothSocket> activeRfcommSockets = new CopyOnWriteArrayList<>();

    private final BroadcastReceiver stateReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context ctx, Intent intent) {
            if (!closing) sendAdapterState();
        }
    };

    HostBluetooth(QuickActivity activity, File work) throws IOException {
        this.activity = activity;
        this.context = activity.getApplicationContext();
        this.btManager = context.getSystemService(BluetoothManager.class);
        String sockPath = new File(work, "bt-bridge").getPath();
        try {
            bound.bind(new LocalSocketAddress(sockPath, LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) {
            bound.close();
            throw e;
        }
        IntentFilter filter = new IntentFilter(BluetoothAdapter.ACTION_STATE_CHANGED);
        if (Build.VERSION.SDK_INT >= 33) {
            context.registerReceiver(stateReceiver, filter, Context.RECEIVER_EXPORTED);
        } else {
            context.registerReceiver(stateReceiver, filter);
        }
        new Thread(this::acceptLoop, "SailfishBTBridge").start();
        Log.i(TAG, "SFOS_BT_BRIDGE=listening");
    }

    private BluetoothAdapter adapter() {
        return btManager != null ? btManager.getAdapter() : null;
    }

    private boolean hasPerm(String perm) {
        return context.checkSelfPermission(perm) == PackageManager.PERMISSION_GRANTED;
    }

    private String checkPerms(boolean needConnect, boolean needScan, boolean needAdvertise) {
        if (Build.VERSION.SDK_INT >= 31) {
            List<String> missing = new ArrayList<>();
            if (needConnect && !hasPerm(android.Manifest.permission.BLUETOOTH_CONNECT))
                missing.add(android.Manifest.permission.BLUETOOTH_CONNECT);
            if (needScan && !hasPerm(android.Manifest.permission.BLUETOOTH_SCAN))
                missing.add(android.Manifest.permission.BLUETOOTH_SCAN);
            if (needAdvertise && !hasPerm(android.Manifest.permission.BLUETOOTH_ADVERTISE))
                missing.add(android.Manifest.permission.BLUETOOTH_ADVERTISE);
            if (!missing.isEmpty()) {
                activity.requestBluetoothPermissions();
                return Tr.s("缺少 Android 附近设备权限，请在弹窗中允许后重试", "Android has not allowed Nearby devices. Allow it and try again");
            }
        } else if (needScan && !hasPerm(android.Manifest.permission.ACCESS_FINE_LOCATION)) {
            activity.requestBluetoothPermissions();
            return Tr.s("缺少位置权限（Android 9–11 BLE 扫描所需），请允许后重试", "Location permission is missing (Android 9–11 needs it for Bluetooth scanning). Allow it and try again");
        }
        return null;
    }

    private String resolveAdapterAddress(BluetoothAdapter ad) {
        try {
            String sec = Settings.Secure.getString(context.getContentResolver(), "bluetooth_address");
            if (sec != null && BluetoothAdapter.checkBluetoothAddress(sec.toUpperCase(Locale.ROOT))) {
                return sec.toUpperCase(Locale.ROOT);
            }
        } catch (Throwable ignored) {}
        try {
            if (ad != null) {
                String a = ad.getAddress();
                if (a != null && BluetoothAdapter.checkBluetoothAddress(a.toUpperCase(Locale.ROOT))) {
                    return a.toUpperCase(Locale.ROOT);
                }
            }
        } catch (Throwable ignored) {}
        return "02:00:00:00:00:00";
    }

    private String resolveAdapterName(BluetoothAdapter ad) {
        try {
            if (ad != null && (Build.VERSION.SDK_INT < 31 || hasPerm(android.Manifest.permission.BLUETOOTH_CONNECT))) {
                String n = ad.getName();
                if (n != null && !n.isEmpty()) return n;
            }
        } catch (Throwable ignored) {}
        return Build.MODEL != null && !Build.MODEL.isEmpty() ? Build.MODEL : "Sailfish Android";
    }

    void sendAdapterState() {
        BluetoothAdapter ad = adapter();
        boolean powered = false;
        try { powered = ad != null && ad.isEnabled(); } catch (Throwable ignored) {}
        boolean hasLe = context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE);
        try {
            JSONObject obj = new JSONObject();
            obj.put("type", "adapter");
            obj.put("present", ad != null);
            obj.put("address", resolveAdapterAddress(ad));
            obj.put("name", resolveAdapterName(ad));
            obj.put("powered", powered);
            obj.put("le", hasLe);
            sendMessage(obj, null);
        } catch (Exception ignored) {}
    }

    private void sendMessage(JSONObject obj, FileDescriptor fd) {
        LocalSocket client = activeClient;
        if (client == null || closing) return;
        byte[] payload = obj.toString().getBytes(StandardCharsets.UTF_8);
        byte[] packet = new byte[4 + payload.length];
        packet[0] = (byte) ((payload.length >>> 24) & 0xff);
        packet[1] = (byte) ((payload.length >>> 16) & 0xff);
        packet[2] = (byte) ((payload.length >>> 8) & 0xff);
        packet[3] = (byte) (payload.length & 0xff);
        System.arraycopy(payload, 0, packet, 4, payload.length);
        synchronized (writeLock) {
            if (activeClient != client || closing) return;
            try {
                if (fd != null) client.setFileDescriptorsForSend(new FileDescriptor[]{fd});
                OutputStream out = client.getOutputStream();
                out.write(packet);
                out.flush();
                if (fd != null) client.setFileDescriptorsForSend(null);
            } catch (IOException e) {
                if (!closing) Log.w(TAG, "SFOS_BT_BRIDGE write error: " + e.getMessage());
            }
        }
    }

    private void sendReply(int id, boolean ok, String error, String b64Data) {
        if (id < 0) return;
        try {
            JSONObject obj = new JSONObject();
            obj.put("type", "reply");
            obj.put("id", id);
            obj.put("ok", ok);
            if (error != null && !error.isEmpty()) obj.put("error", error);
            if (b64Data != null) obj.put("data", b64Data);
            sendMessage(obj, null);
        } catch (Exception ignored) {}
    }

    private void acceptLoop() {
        while (!closing) {
            try {
                LocalSocket client = server.accept();
                if (client.getPeerCredentials().getUid() != android.os.Process.myUid()) {
                    client.close();
                    continue;
                }
                activeClient = client;
                Log.i(TAG, "SFOS_BT_BRIDGE=connected");
                sendAdapterState();
                readLoop(client);
            } catch (IOException e) {
                if (!closing) Log.w(TAG, "SFOS_BT_BRIDGE accept: " + e.getMessage());
            } finally {
                LocalSocket prev = activeClient;
                activeClient = null;
                if (prev != null) {
                    try { prev.close(); } catch (IOException ignored) {}
                }
            }
        }
    }

    private void readLoop(LocalSocket client) {
        try {
            DataInputStream in = new DataInputStream(client.getInputStream());
            while (!closing) {
                int len = in.readInt();
                if (len <= 0 || len > 512 * 1024) break;
                byte[] buf = new byte[len];
                in.readFully(buf);
                JSONObject req = new JSONObject(new String(buf, StandardCharsets.UTF_8));
                handleCommand(req);
            }
        } catch (Exception e) {
            if (!closing) Log.i(TAG, "SFOS_BT_BRIDGE disconnected: " + e.getMessage());
        }
    }

    private void handleCommand(JSONObject req) {
        String cmd = req.optString("cmd", "");
        int id = req.optInt("id", -1);
        try {
            switch (cmd) {
                case "adv_start" -> handleAdvStart(id, req);
                case "adv_stop" -> handleAdvStop(req.optString("key", ""));
                case "gatt_srv_set" -> handleGattServerSet(id, req);
                case "gatt_srv_clear" -> handleGattServerClear(req.optString("key", ""));
                case "scan_start" -> handleScanStart(id, req);
                case "scan_stop" -> handleScanStop();
                case "gatt_connect" -> handleGattConnect(id, req.optString("addr", ""));
                case "gatt_disconnect" -> handleGattDisconnect(req.optString("addr", ""));
                case "gatt_read" -> handleGattRead(id, req.optString("addr", ""),
                        req.optString("svc", ""), req.optString("chr", ""));
                case "rfcomm_listen" -> handleRfcommListen(id, req.optString("uuid", ""), req.optString("name", "Sailfish"));
                case "rfcomm_unlisten" -> handleRfcommUnlisten(req.optString("uuid", ""));
                case "rfcomm_connect" -> handleRfcommConnect(id, req.optString("addr", ""), req.optString("uuid", ""));
                default -> sendReply(id, false, "Unknown BT command: " + cmd, null);
            }
        } catch (Throwable t) {
            Log.w(TAG, "SFOS_BT_CMD_ERR cmd=" + cmd + " err=" + t);
            sendReply(id, false, t.getMessage() != null ? t.getMessage() : t.getClass().getSimpleName(), null);
        }
    }

    /* ================= BLE Advertising ================= */
    private void handleAdvStart(int id, JSONObject req) {
        String permErr = checkPerms(false, false, true);
        if (permErr != null) { sendReply(id, false, permErr, null); return; }
        BluetoothAdapter ad = adapter();
        if (ad == null || !ad.isEnabled()) { sendReply(id, false, "Bluetooth adapter is disabled", null); return; }
        BluetoothLeAdvertiser advertiser = ad.getBluetoothLeAdvertiser();
        if (advertiser == null) { sendReply(id, false, "BLE advertising not supported on this device", null); return; }

        String key = req.optString("key", "default");
        handleAdvStop(key);
        boolean connectable = req.optBoolean("connectable", true);
        AdvertiseSettings settings = new AdvertiseSettings.Builder()
                .setAdvertiseMode(AdvertiseSettings.ADVERTISE_MODE_LOW_LATENCY)
                .setTxPowerLevel(AdvertiseSettings.ADVERTISE_TX_POWER_HIGH)
                .setConnectable(connectable)
                .setTimeout(0)
                .build();
        AdvertiseData.Builder dataBuilder = new AdvertiseData.Builder()
                .setIncludeDeviceName(false)
                .setIncludeTxPowerLevel(false);
        JSONObject sd = req.optJSONObject("serviceData");
        if (sd != null) {
            for (Iterator<String> it = sd.keys(); it.hasNext(); ) {
                String uuidStr = it.next();
                byte[] bytes = Base64.decode(sd.optString(uuidStr, ""), Base64.DEFAULT);
                dataBuilder.addServiceData(ParcelUuid.fromString(uuidStr), bytes);
            }
        }
        JSONArray su = req.optJSONArray("serviceUuids");
        if (su != null) {
            for (int i = 0; i < su.length(); i++) {
                dataBuilder.addServiceUuid(ParcelUuid.fromString(su.optString(i)));
            }
        }
        AdvertiseCallback cb = new AdvertiseCallback() {
            @Override public void onStartSuccess(AdvertiseSettings s) {
                Log.i(TAG, "SFOS_BT_ADV=started key=" + key);
                sendReply(id, true, null, null);
            }
            @Override public void onStartFailure(int errCode) {
                activeAdvs.remove(key, this);
                Log.w(TAG, "SFOS_BT_ADV=failed key=" + key + " code=" + errCode);
                sendReply(id, false, "BLE advertise failed (error " + errCode + ")", null);
            }
        };
        activeAdvs.put(key, cb);
        try {
            advertiser.startAdvertising(settings, dataBuilder.build(), cb);
        } catch (SecurityException se) {
            activeAdvs.remove(key, cb);
            activity.requestBluetoothPermissions();
            sendReply(id, false, "Bluetooth advertise permission denied", null);
        }
    }

    private void handleAdvStop(String key) {
        AdvertiseCallback cb = activeAdvs.remove(key);
        if (cb == null) return;
        try {
            BluetoothAdapter ad = adapter();
            BluetoothLeAdvertiser adv = ad != null ? ad.getBluetoothLeAdvertiser() : null;
            if (adv != null) adv.stopAdvertising(cb);
            Log.i(TAG, "SFOS_BT_ADV=stopped key=" + key);
        } catch (Throwable ignored) {}
    }

    /* ================= BLE GATT Server ================= */
    private final BluetoothGattServerCallback gattServerCallback = new BluetoothGattServerCallback() {
        @Override public void onServiceAdded(int status, BluetoothGattService service) {
            int reqId = -1;
            boolean done = false;
            synchronized (gattServerLock) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    reqId = pendingGattAddId;
                    pendingGattAddId = -1;
                    pendingGattQueue.clear();
                    done = true;
                } else if (!pendingGattQueue.isEmpty() && gattServer != null) {
                    BluetoothGattService next = pendingGattQueue.poll();
                    if (!gattServer.addService(next)) {
                        reqId = pendingGattAddId;
                        pendingGattAddId = -1;
                        pendingGattQueue.clear();
                        done = true;
                        status = BluetoothGatt.GATT_FAILURE;
                    }
                } else {
                    reqId = pendingGattAddId;
                    pendingGattAddId = -1;
                    done = true;
                }
            }
            if (done && reqId >= 0) {
                sendReply(reqId, status == BluetoothGatt.GATT_SUCCESS,
                        status == BluetoothGatt.GATT_SUCCESS ? null : ("GATT addService failed: " + status), null);
            }
        }

        @Override public void onCharacteristicReadRequest(BluetoothDevice device, int requestId, int offset,
                                                          BluetoothGattCharacteristic characteristic) {
            BluetoothGattServer srv;
            synchronized (gattServerLock) { srv = gattServer; }
            if (srv == null) return;
            String svcUuid = characteristic.getService() != null
                    ? characteristic.getService().getUuid().toString().toLowerCase(Locale.ROOT) : "";
            String chrUuid = characteristic.getUuid().toString().toLowerCase(Locale.ROOT);
            byte[] val = gattCharValues.get(svcUuid + "|" + chrUuid);
            try {
                if (val == null) {
                    srv.sendResponse(device, requestId, BluetoothGatt.GATT_FAILURE, offset, null);
                } else if (offset < 0 || offset > val.length) {
                    srv.sendResponse(device, requestId, BluetoothGatt.GATT_INVALID_OFFSET, offset, null);
                } else {
                    byte[] slice = Arrays.copyOfRange(val, offset, val.length);
                    srv.sendResponse(device, requestId, BluetoothGatt.GATT_SUCCESS, offset, slice);
                }
            } catch (SecurityException ignored) {}
        }
    };

    private void handleGattServerSet(int id, JSONObject req) {
        String permErr = checkPerms(true, false, false);
        if (permErr != null) { sendReply(id, false, permErr, null); return; }
        if (btManager == null) { sendReply(id, false, "BluetoothManager unavailable", null); return; }
        String key = req.optString("key", "default");
        handleGattServerClear(key);

        JSONArray svcs = req.optJSONArray("services");
        if (svcs == null || svcs.length() == 0) {
            sendReply(id, true, null, null);
            return;
        }
        List<BluetoothGattService> added = new ArrayList<>();
        synchronized (gattServerLock) {
            if (gattServer == null) {
                try {
                    gattServer = btManager.openGattServer(context, gattServerCallback);
                } catch (SecurityException se) {
                    activity.requestBluetoothPermissions();
                    sendReply(id, false, "Bluetooth GATT permission denied", null);
                    return;
                }
            }
            if (gattServer == null) {
                sendReply(id, false, "Failed to open Android GATT server", null);
                return;
            }
            pendingGattAddId = id;
            pendingGattQueue.clear();
            for (int i = 0; i < svcs.length(); i++) {
                JSONObject sObj = svcs.optJSONObject(i);
                if (sObj == null) continue;
                String svcUuid = sObj.optString("uuid", "").toLowerCase(Locale.ROOT);
                boolean primary = sObj.optBoolean("primary", true);
                BluetoothGattService svc = new BluetoothGattService(UUID.fromString(svcUuid),
                        primary ? BluetoothGattService.SERVICE_TYPE_PRIMARY : BluetoothGattService.SERVICE_TYPE_SECONDARY);
                JSONArray chars = sObj.optJSONArray("chars");
                if (chars != null) {
                    for (int j = 0; j < chars.length(); j++) {
                        JSONObject cObj = chars.optJSONObject(j);
                        if (cObj == null) continue;
                        String chrUuid = cObj.optString("uuid", "").toLowerCase(Locale.ROOT);
                        byte[] val = Base64.decode(cObj.optString("value", ""), Base64.DEFAULT);
                        gattCharValues.put(svcUuid + "|" + chrUuid, val);
                        BluetoothGattCharacteristic ch = new BluetoothGattCharacteristic(
                                UUID.fromString(chrUuid),
                                BluetoothGattCharacteristic.PROPERTY_READ,
                                BluetoothGattCharacteristic.PERMISSION_READ);
                        ch.setValue(val);
                        svc.addCharacteristic(ch);
                    }
                }
                added.add(svc);
                pendingGattQueue.add(svc);
            }
            gattAppServices.put(key, added);
            BluetoothGattService first = pendingGattQueue.poll();
            if (first == null || !gattServer.addService(first)) {
                pendingGattAddId = -1;
                pendingGattQueue.clear();
                sendReply(id, false, "Failed to register GATT service", null);
            }
        }
        Log.i(TAG, "SFOS_BT_GATT_SRV=registered key=" + key + " svcs=" + added.size());
    }

    private void handleGattServerClear(String key) {
        List<BluetoothGattService> prev = gattAppServices.remove(key);
        if (prev == null) return;
        synchronized (gattServerLock) {
            if (gattServer != null) {
                for (BluetoothGattService s : prev) {
                    String sUuid = s.getUuid().toString().toLowerCase(Locale.ROOT);
                    for (BluetoothGattCharacteristic c : s.getCharacteristics()) {
                        gattCharValues.remove(sUuid + "|" + c.getUuid().toString().toLowerCase(Locale.ROOT));
                    }
                    try { gattServer.removeService(s); } catch (Throwable ignored) {}
                }
                if (gattAppServices.isEmpty()) {
                    try { gattServer.close(); } catch (Throwable ignored) {}
                    gattServer = null;
                }
            }
        }
    }

    /* ================= BLE Scanning ================= */
    private void handleScanStart(int id, JSONObject req) {
        String permErr = checkPerms(false, true, false);
        if (permErr != null) { sendReply(id, false, permErr, null); return; }
        BluetoothAdapter ad = adapter();
        if (ad == null || !ad.isEnabled()) { sendReply(id, false, "Bluetooth adapter is disabled", null); return; }
        BluetoothLeScanner scanner = ad.getBluetoothLeScanner();
        if (scanner == null) { sendReply(id, false, "BLE scanner unavailable", null); return; }

        handleScanStop();
        Set<String> uuids = new HashSet<>();
        JSONArray arr = req.optJSONArray("uuids");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                String u = arr.optString(i, "").toLowerCase(Locale.ROOT);
                if (!u.isEmpty()) uuids.add(u);
            }
        }
        ScanCallback cb = new ScanCallback() {
            @Override public void onScanResult(int callbackType, ScanResult result) {
                emitScanResult(result);
            }
            @Override public void onBatchScanResults(List<ScanResult> results) {
                for (ScanResult r : results) emitScanResult(r);
            }
            @Override public void onScanFailed(int errorCode) {
                Log.w(TAG, "SFOS_BT_SCAN=failed code=" + errorCode);
            }
        };
        synchronized (scanLock) {
            scanFilterUuids = uuids;
            activeScanCallback = cb;
            scanThrottle.clear();
        }
        ScanSettings settings = new ScanSettings.Builder()
                .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
                .setReportDelay(0)
                .build();
        try {
            scanner.startScan(null, settings, cb);
            Log.i(TAG, "SFOS_BT_SCAN=started filters=" + uuids.size());
            sendReply(id, true, null, null);
        } catch (SecurityException se) {
            synchronized (scanLock) { activeScanCallback = null; }
            activity.requestBluetoothPermissions();
            sendReply(id, false, "Bluetooth scan permission denied", null);
        }
    }

    private void emitScanResult(ScanResult result) {
        if (result == null || result.getDevice() == null || result.getScanRecord() == null) return;
        Map<ParcelUuid, byte[]> sdMap = result.getScanRecord().getServiceData();
        if (sdMap == null || sdMap.isEmpty()) return;
        Set<String> filter;
        synchronized (scanLock) { filter = scanFilterUuids; }
        JSONObject sdJson = new JSONObject();
        int matched = 0;
        int hash = 17;
        for (Map.Entry<ParcelUuid, byte[]> e : sdMap.entrySet()) {
            if (e.getKey() == null || e.getValue() == null) continue;
            String u = e.getKey().getUuid().toString().toLowerCase(Locale.ROOT);
            if (!filter.isEmpty() && !filter.contains(u)) continue;
            try {
                sdJson.put(u, Base64.encodeToString(e.getValue(), Base64.NO_WRAP));
                hash = 31 * hash + u.hashCode() + Arrays.hashCode(e.getValue());
                matched++;
            } catch (Exception ignored) {}
        }
        if (matched == 0) return;
        String addr = result.getDevice().getAddress();
        if (addr == null || addr.isEmpty()) return;
        String throttleKey = addr + "|" + hash;
        long now = System.currentTimeMillis();
        Long prev = scanThrottle.get(throttleKey);
        if (prev != null && now - prev < 3000L) return;
        scanThrottle.put(throttleKey, now);
        if (scanThrottle.size() > 256) scanThrottle.clear();
        String name = result.getScanRecord().getDeviceName();
        if (name == null) {
            try {
                if (Build.VERSION.SDK_INT < 31 || hasPerm(android.Manifest.permission.BLUETOOTH_CONNECT))
                    name = result.getDevice().getName();
            } catch (Throwable ignored) {}
        }
        try {
            JSONObject msg = new JSONObject();
            msg.put("type", "scan");
            msg.put("addr", addr.toUpperCase(Locale.ROOT));
            msg.put("name", name != null ? name : "");
            msg.put("serviceData", sdJson);
            sendMessage(msg, null);
        } catch (Exception ignored) {}
    }

    private void handleScanStop() {
        ScanCallback cb;
        synchronized (scanLock) {
            cb = activeScanCallback;
            activeScanCallback = null;
        }
        if (cb == null) return;
        try {
            BluetoothAdapter ad = adapter();
            BluetoothLeScanner scanner = ad != null ? ad.getBluetoothLeScanner() : null;
            if (scanner != null) scanner.stopScan(cb);
            Log.i(TAG, "SFOS_BT_SCAN=stopped");
        } catch (Throwable ignored) {}
    }

    /* ================= Remote BLE GATT Client ================= */
    private void handleGattConnect(int id, String rawAddr) {
        String permErr = checkPerms(true, false, false);
        if (permErr != null) { sendReply(id, false, permErr, null); return; }
        BluetoothAdapter ad = adapter();
        String addr = rawAddr.toUpperCase(Locale.ROOT);
        if (ad == null || !BluetoothAdapter.checkBluetoothAddress(addr)) {
            sendReply(id, false, "Invalid BLE address: " + rawAddr, null);
            return;
        }
        handleGattDisconnect(addr);
        GattClientState st = new GattClientState();
        st.connectReqId = id;
        gattClients.put(addr, st);
        BluetoothGattCallback cb = new BluetoothGattCallback() {
            @Override public void onConnectionStateChange(BluetoothGatt gatt, int status, int newState) {
                if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                    st.connected = true;
                    try {
                        if (!gatt.requestMtu(512)) gatt.discoverServices();
                    } catch (SecurityException se) {
                        failConnect("GATT permission denied");
                    }
                } else {
                    st.connected = false;
                    gattClients.remove(addr, st);
                    try { gatt.close(); } catch (Throwable ignored) {}
                    if (st.connectReqId >= 0) {
                        int rid = st.connectReqId;
                        st.connectReqId = -1;
                        sendReply(rid, false, "GATT connect failed (status " + status + ")", null);
                    }
                    if (st.readReqId >= 0) {
                        int rid = st.readReqId;
                        st.readReqId = -1;
                        sendReply(rid, false, "GATT disconnected during read", null);
                    }
                    sendGattConnEvent(addr, false, null);
                }
            }

            @Override public void onMtuChanged(BluetoothGatt gatt, int mtu, int status) {
                try { gatt.discoverServices(); }
                catch (SecurityException se) { failConnect("GATT permission denied"); }
            }

            @Override public void onServicesDiscovered(BluetoothGatt gatt, int status) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    failConnect("GATT service discovery failed: " + status);
                    return;
                }
                JSONArray svcs = new JSONArray();
                for (BluetoothGattService svc : gatt.getServices()) {
                    try {
                        JSONObject sObj = new JSONObject();
                        sObj.put("uuid", svc.getUuid().toString().toLowerCase(Locale.ROOT));
                        JSONArray chrs = new JSONArray();
                        for (BluetoothGattCharacteristic ch : svc.getCharacteristics()) {
                            chrs.put(ch.getUuid().toString().toLowerCase(Locale.ROOT));
                        }
                        sObj.put("chars", chrs);
                        svcs.put(sObj);
                    } catch (Exception ignored) {}
                }
                sendGattConnEvent(addr, true, svcs);
                int rid = st.connectReqId;
                st.connectReqId = -1;
                sendReply(rid, true, null, null);
            }

            @SuppressWarnings("deprecation")
            @Override public void onCharacteristicRead(BluetoothGatt gatt, BluetoothGattCharacteristic ch, int status) {
                if (Build.VERSION.SDK_INT >= 33) return;
                deliverRead(status, ch.getValue());
            }

            @Override public void onCharacteristicRead(BluetoothGatt gatt, BluetoothGattCharacteristic ch, byte[] value, int status) {
                deliverRead(status, value);
            }

            private void deliverRead(int status, byte[] val) {
                int rid = st.readReqId;
                st.readReqId = -1;
                if (status == BluetoothGatt.GATT_SUCCESS && val != null) {
                    sendReply(rid, true, null, Base64.encodeToString(val, Base64.NO_WRAP));
                } else {
                    sendReply(rid, false, "GATT read failed (status " + status + ")", null);
                }
            }

            private void failConnect(String err) {
                int rid = st.connectReqId;
                st.connectReqId = -1;
                sendReply(rid, false, err, null);
            }
        };
        try {
            BluetoothDevice dev = ad.getRemoteDevice(addr);
            st.gatt = dev.connectGatt(context, false, cb, BluetoothDevice.TRANSPORT_LE);
            if (st.gatt == null) {
                gattClients.remove(addr, st);
                sendReply(id, false, "connectGatt returned null", null);
            }
        } catch (SecurityException se) {
            gattClients.remove(addr, st);
            activity.requestBluetoothPermissions();
            sendReply(id, false, "GATT connect permission denied", null);
        }
    }

    private void sendGattConnEvent(String addr, boolean connected, JSONArray svcs) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("type", "gatt_conn");
            obj.put("addr", addr);
            obj.put("connected", connected);
            if (svcs != null) obj.put("services", svcs);
            sendMessage(obj, null);
        } catch (Exception ignored) {}
    }

    private void handleGattRead(int id, String rawAddr, String svcUuid, String chrUuid) {
        String addr = rawAddr.toUpperCase(Locale.ROOT);
        GattClientState st = gattClients.get(addr);
        if (st == null || st.gatt == null || !st.connected) {
            sendReply(id, false, "GATT device not connected", null);
            return;
        }
        BluetoothGattService svc = st.gatt.getService(UUID.fromString(svcUuid));
        BluetoothGattCharacteristic ch = svc != null ? svc.getCharacteristic(UUID.fromString(chrUuid)) : null;
        if (ch == null) {
            sendReply(id, false, "GATT characteristic not found", null);
            return;
        }
        st.readReqId = id;
        try {
            if (!st.gatt.readCharacteristic(ch)) {
                st.readReqId = -1;
                sendReply(id, false, "readCharacteristic rejected", null);
            }
        } catch (SecurityException se) {
            st.readReqId = -1;
            sendReply(id, false, "GATT read permission denied", null);
        }
    }

    private void handleGattDisconnect(String rawAddr) {
        String addr = rawAddr.toUpperCase(Locale.ROOT);
        GattClientState st = gattClients.remove(addr);
        if (st == null || st.gatt == null) return;
        try { st.gatt.disconnect(); } catch (Throwable ignored) {}
        try { st.gatt.close(); } catch (Throwable ignored) {}
    }

    /* ================= Classic Bluetooth RFCOMM Server & Client ================= */
    private void handleRfcommListen(int id, String uuidStr, String name) {
        String permErr = checkPerms(true, false, false);
        if (permErr != null) { sendReply(id, false, permErr, null); return; }
        BluetoothAdapter ad = adapter();
        if (ad == null || !ad.isEnabled()) { sendReply(id, false, "Bluetooth adapter is disabled", null); return; }
        String key = uuidStr.toLowerCase(Locale.ROOT);
        handleRfcommUnlisten(key);
        try {
            BluetoothServerSocket ss = ad.listenUsingInsecureRfcommWithServiceRecord(
                    name.isEmpty() ? "Sailfish" : name, UUID.fromString(key));
            RfcommListener listener = new RfcommListener(key, ss);
            rfcommListeners.put(key, listener);
            new Thread(() -> {
                while (!closing && !listener.stopped) {
                    try {
                        BluetoothSocket sock = ss.accept();
                        String remote = sock.getRemoteDevice() != null ? sock.getRemoteDevice().getAddress() : "00:00:00:00:00:00";
                        Log.i(TAG, "SFOS_BT_RFCOMM=accepted uuid=" + key + " peer=" + remote);
                        bridgeRfcommSocket(sock, key, remote.toUpperCase(Locale.ROOT), -1);
                    } catch (IOException e) {
                        if (!closing && !listener.stopped) Log.w(TAG, "SFOS_BT_RFCOMM accept: " + e.getMessage());
                        break;
                    }
                }
            }, "SailfishRFCOMM-" + key.substring(0, Math.min(8, key.length()))).start();
            Log.i(TAG, "SFOS_BT_RFCOMM=listening uuid=" + key);
            sendReply(id, true, null, null);
        } catch (SecurityException se) {
            activity.requestBluetoothPermissions();
            sendReply(id, false, "Bluetooth RFCOMM permission denied", null);
        } catch (Exception e) {
            sendReply(id, false, "RFCOMM listen failed: " + e.getMessage(), null);
        }
    }

    private void handleRfcommUnlisten(String uuidStr) {
        String key = uuidStr.toLowerCase(Locale.ROOT);
        RfcommListener l = rfcommListeners.remove(key);
        if (l == null) return;
        l.stopped = true;
        try { l.serverSocket.close(); } catch (IOException ignored) {}
        Log.i(TAG, "SFOS_BT_RFCOMM=stopped uuid=" + key);
    }

    private void handleRfcommConnect(int id, String rawAddr, String uuidStr) {
        String permErr = checkPerms(true, false, false);
        if (permErr != null) { sendReply(id, false, permErr, null); return; }
        BluetoothAdapter ad = adapter();
        String addr = rawAddr.toUpperCase(Locale.ROOT);
        String uuid = uuidStr.toLowerCase(Locale.ROOT);
        if (ad == null || !BluetoothAdapter.checkBluetoothAddress(addr)) {
            sendReply(id, false, "Invalid Bluetooth MAC: " + rawAddr, null);
            return;
        }
        new Thread(() -> {
            BluetoothSocket sock = null;
            try {
                BluetoothDevice dev = ad.getRemoteDevice(addr);
                sock = dev.createInsecureRfcommSocketToServiceRecord(UUID.fromString(uuid));
                sock.connect();
                Log.i(TAG, "SFOS_BT_RFCOMM=connected peer=" + addr + " uuid=" + uuid);
                bridgeRfcommSocket(sock, uuid, addr, id);
            } catch (SecurityException se) {
                if (sock != null) try { sock.close(); } catch (IOException ignored) {}
                activity.requestBluetoothPermissions();
                sendReply(id, false, "Bluetooth connect permission denied", null);
            } catch (Exception e) {
                if (sock != null) try { sock.close(); } catch (IOException ignored) {}
                sendReply(id, false, "RFCOMM connect failed: " + e.getMessage(), null);
            }
        }, "SailfishRFCOMMConn").start();
    }

    private void bridgeRfcommSocket(BluetoothSocket btSock, String uuid, String remoteAddr, int reqId) {
        FileDescriptor hostFd = new FileDescriptor();
        FileDescriptor peerFd = new FileDescriptor();
        try {
            Os.socketpair(OsConstants.AF_UNIX, OsConstants.SOCK_STREAM, 0, hostFd, peerFd);
        } catch (Exception e) {
            try { btSock.close(); } catch (IOException ignored) {}
            if (reqId >= 0) sendReply(reqId, false, "socketpair failed: " + e.getMessage(), null);
            return;
        }
        activeRfcommSockets.add(btSock);
        try {
            JSONObject obj = new JSONObject();
            if (reqId >= 0) {
                obj.put("type", "rfcomm_out");
                obj.put("id", reqId);
                obj.put("ok", true);
            } else {
                obj.put("type", "rfcomm_in");
            }
            obj.put("uuid", uuid);
            obj.put("addr", remoteAddr);
            sendMessage(obj, peerFd);
        } catch (Exception e) {
            try { Os.close(peerFd); } catch (Exception ignored) {}
            try { Os.close(hostFd); } catch (Exception ignored) {}
            try { btSock.close(); } catch (IOException ignored) {}
            activeRfcommSockets.remove(btSock);
            return;
        }
        // Close our copy of peerFd now that it was sent over SCM_RIGHTS to bluez.h.
        try { Os.close(peerFd); } catch (Exception ignored) {}

        Runnable cleanup = () -> {
            activeRfcommSockets.remove(btSock);
            try { btSock.close(); } catch (IOException ignored) {}
            try { Os.close(hostFd); } catch (Exception ignored) {}
        };
        new Thread(() -> {
            byte[] buf = new byte[16384];
            try (InputStream in = btSock.getInputStream();
                 FileOutputStream out = new FileOutputStream(hostFd)) {
                for (int n; (n = in.read(buf)) > 0; ) {
                    out.write(buf, 0, n);
                }
            } catch (IOException ignored) {
            } finally {
                cleanup.run();
            }
        }, "BT-Rx").start();
        new Thread(() -> {
            byte[] buf = new byte[16384];
            try (FileInputStream in = new FileInputStream(hostFd);
                 OutputStream out = btSock.getOutputStream()) {
                for (int n; (n = in.read(buf)) > 0; ) {
                    out.write(buf, 0, n);
                    out.flush();
                }
            } catch (IOException ignored) {
            } finally {
                cleanup.run();
            }
        }, "BT-Tx").start();
    }

    @Override public void close() {
        closing = true;
        try { context.unregisterReceiver(stateReceiver); } catch (Throwable ignored) {}
        for (String k : new ArrayList<>(activeAdvs.keySet())) handleAdvStop(k);
        handleScanStop();
        for (String k : new ArrayList<>(gattAppServices.keySet())) handleGattServerClear(k);
        for (String a : new ArrayList<>(gattClients.keySet())) handleGattDisconnect(a);
        for (String u : new ArrayList<>(rfcommListeners.keySet())) handleRfcommUnlisten(u);
        for (BluetoothSocket s : activeRfcommSockets) {
            try { s.close(); } catch (IOException ignored) {}
        }
        activeRfcommSockets.clear();
        LocalSocket c = activeClient;
        if (c != null) try { c.close(); } catch (IOException ignored) {}
        try { Os.shutdown(bound.getFileDescriptor(), OsConstants.SHUT_RDWR); } catch (Throwable ignored) {}
        try { server.close(); } catch (IOException ignored) {}
        try { bound.close(); } catch (IOException ignored) {}
    }
}
