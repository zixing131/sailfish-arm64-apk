package org.sailfishos.nativequick;

import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothProfile;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

public final class BluetoothProfilesTest {
    private static final class Stub implements BluetoothProfile {
        public List<BluetoothDevice> getConnectedDevices() { throw new AssertionError(); }
        public List<BluetoothDevice> getDevicesMatchingConnectionStates(int[] states) { throw new AssertionError(); }
        public int getConnectionState(BluetoothDevice device) { throw new AssertionError(); }
    }

    private static void rapidRefocus() {
        var queue = new ArrayDeque<Runnable>();
        var released = new ArrayList<BluetoothProfile>();
        var events = new ArrayList<String>();
        var links = new BluetoothProfiles((id, proxy) -> released.add(proxy), queue::add, () -> events.add("stale"));
        var focus = new BluetoothProfiles.Foreground(queue::add, () -> events.add("snapshot"), () -> {
            links.close();
            events.add("empty");
        });
        focus.setVisible(true);
        queue.remove().run();
        byte[] snapshot = {42};
        assert Arrays.equals(focus.frame(snapshot), new byte[]{0, 0, 0, 1, 42});
        focus.setVisible(true); // A refresh is still queued when focus is lost.
        focus.setVisible(false);
        focus.setVisible(true);
        assert Arrays.equals(focus.frame(snapshot), new byte[4]);
        queue.remove().run();
        assert !focus.visible();
        var old = new Stub();
        links.onServiceConnected(BluetoothProfile.A2DP, old);
        queue.remove().run();
        assert !focus.visible() && released.equals(List.of(old));
        assert Arrays.equals(focus.frame(new byte[0]), new byte[4]);
        queue.remove().run();
        assert focus.visible();
        var late = new Stub();
        links.onServiceConnected(BluetoothProfile.HEADSET, late);
        while (!queue.isEmpty()) queue.remove().run();
        assert released.equals(List.of(old, late));
        assert events.equals(List.of("snapshot", "empty", "snapshot"));
    }

    public static void main(String[] args) {
        rapidRefocus();
        var released = new ArrayList<BluetoothProfile>();
        int[] updates = {0};
        var links = new BluetoothProfiles((id, proxy) -> released.add(proxy), Runnable::run, () -> updates[0]++);
        var music = new Stub();
        var headset = new Stub();
        links.onServiceConnected(BluetoothProfile.A2DP, music);
        links.onServiceConnected(BluetoothProfile.HEADSET, headset);
        links.onServiceDisconnected(BluetoothProfile.HEADSET);
        assert links.available().equals(List.of(music)) && released.isEmpty();
        links.onServiceConnected(BluetoothProfile.HEADSET, headset);
        assert links.available().size() == 2 && released.isEmpty();
        var replacement = new Stub();
        links.onServiceConnected(BluetoothProfile.A2DP, replacement);
        assert released.equals(List.of(music));
        links.onServiceDisconnected(BluetoothProfile.A2DP);
        links.close();
        links.close();
        assert released.size() == 3 && released.containsAll(List.of(replacement, headset));
        var late = new Stub();
        links.onServiceConnected(BluetoothProfile.A2DP, late);
        links.onServiceDisconnected(BluetoothProfile.HEADSET);
        assert released.size() == 4 && released.get(3) == late && updates[0] == 6 && links.available().isEmpty();
    }
}
