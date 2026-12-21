package org.sailfishos.nativequick;

import android.bluetooth.BluetoothProfile;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.function.BiConsumer;

/** One foreground subscription. Android can deliver a proxy after the user has left the app. */
final class BluetoothProfiles implements BluetoothProfile.ServiceListener, AutoCloseable {
    private final HashMap<Integer, BluetoothProfile> proxies = new HashMap<>();
    private final HashSet<Integer> unavailable = new HashSet<>();
    private final BiConsumer<Integer, BluetoothProfile> release;
    private final Runnable refresh;
    private boolean closed;

    BluetoothProfiles(BiConsumer<Integer, BluetoothProfile> release, Runnable refresh) {
        this.release = release;
        this.refresh = refresh;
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
