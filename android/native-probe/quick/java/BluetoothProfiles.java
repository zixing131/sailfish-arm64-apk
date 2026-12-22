package org.sailfishos.nativequick;

import android.bluetooth.BluetoothProfile;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.concurrent.Executor;
import java.util.function.BiConsumer;

/** One foreground subscription. Android can deliver a proxy after the user has left the app. */
final class BluetoothProfiles implements BluetoothProfile.ServiceListener, AutoCloseable {
    static final class Snapshot {
        final HashSet<String> connected = new HashSet<>();
        private final ByteArrayOutputStream data = new ByteArrayOutputStream();
        private final DataOutputStream out = new DataOutputStream(data);
        private boolean hasConnectedBond;
        private Object sentSession;

        void addBonded(String address, byte[] label, int type) throws IOException {
            if (label.length > 1024 || data.size() + label.length + 26 > 65536) throw new IOException("Bluetooth list size");
            boolean linked = connected.contains(address);
            out.writeBytes(address);
            out.writeInt(label.length);
            out.write(label);
            out.writeInt(type);
            out.writeBoolean(linked);
            hasConnectedBond |= linked;
        }
    }

    // Focus changes invalidate snapshots immediately; the serial worker must still process every hide.
    static final class Foreground {
        private final Executor worker;
        private final Runnable refresh, clear;
        private volatile Object requested;
        private Object active;
        private boolean reported;

        Foreground(Executor worker, Runnable refresh, Runnable clear) {
            this.worker = worker;
            this.refresh = refresh;
            this.clear = clear;
        }

        void setVisible(boolean visible) {
            if (!visible) {
                if (requested == null) return;
                requested = null;
                worker.execute(() -> {
                    active = null;
                    reported = false;
                    clear.run();
                });
                return;
            }
            if (requested == null) requested = new Object();
            Object session = requested;
            worker.execute(() -> {
                if (session != requested) return;
                active = session;
                refresh.run();
            });
        }

        boolean visible() { return active != null && active == requested; }

        boolean confirm(Snapshot snapshot, int ack) {
            if (ack != 1 || !snapshot.hasConnectedBond || reported || !visible() || snapshot.sentSession != active) return false;
            reported = true;
            return true;
        }

        // Commit the length and body together, checking focus after assembling the frame.
        byte[] frame(Snapshot snapshot) {
            byte[] payload = snapshot.data.toByteArray();
            byte[] frame = ByteBuffer.allocate(4 + payload.length).putInt(payload.length).put(payload).array();
            if (!visible()) return new byte[4];
            snapshot.sentSession = active;
            return frame;
        }
    }

    private final HashMap<Integer, BluetoothProfile> proxies = new HashMap<>();
    private final HashSet<Integer> unavailable = new HashSet<>();
    private final BiConsumer<Integer, BluetoothProfile> release;
    private final Runnable refresh;
    private volatile boolean closed;

    BluetoothProfiles(BiConsumer<Integer, BluetoothProfile> release, Executor worker, Runnable refresh) {
        this.release = release;
        this.refresh = () -> worker.execute(() -> {
            if (!closed) refresh.run();
        });
    }

    @Override public void onServiceConnected(int id, BluetoothProfile proxy) {
        BluetoothProfile previous;
        synchronized (this) {
            previous = closed ? proxy : proxies.put(id, proxy);
            if (!closed) {
                unavailable.remove(id);
                if (previous == proxy) previous = null;
                refresh.run();
            }
        }
        if (previous != null) release.accept(id, previous);
    }

    @Override public synchronized void onServiceDisconnected(int id) {
        // A temporary service loss does not unbind the proxy. It may reconnect with the same instance.
        if (!closed && proxies.containsKey(id) && unavailable.add(id)) refresh.run();
    }

    synchronized List<BluetoothProfile> available() {
        var result = new ArrayList<BluetoothProfile>();
        proxies.forEach((id, proxy) -> { if (!unavailable.contains(id)) result.add(proxy); });
        return result;
    }

    @Override public void close() {
        HashMap<Integer, BluetoothProfile> pending;
        synchronized (this) {
            if (closed) return;
            closed = true;
            pending = new HashMap<>(proxies);
            proxies.clear();
        }
        pending.forEach(release);
    }
}
