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

    private static void rapidRefocus() throws java.io.IOException {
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
        var devices = new BluetoothProfiles.Snapshot();
        assert Arrays.equals(focus.frame(devices), new byte[4]) && !focus.confirm(devices, 1);
        devices.connected.add("00:11:22:33:44:55");
        devices.addBonded("00:11:22:33:44:66", new byte[]{65}, 0);
        byte[] frame = focus.frame(devices);
        assert Arrays.equals(Arrays.copyOf(frame, 4), new byte[]{0, 0, 0, 27});
        assert frame[frame.length - 1] == 0 && !focus.confirm(devices, 1);
        devices.addBonded("00:11:22:33:44:55", new byte[]{66}, 0);
        frame = focus.frame(devices);
        assert frame[frame.length - 1] == 1;
        assert !focus.confirm(devices, -1) && !focus.confirm(devices, 0) && !focus.confirm(devices, '1');
        focus.setVisible(true); // A refresh is still queued when focus is lost.
        focus.setVisible(false);
        focus.setVisible(true);
        assert Arrays.equals(focus.frame(devices), new byte[4]);
        assert !focus.confirm(devices, 1);
        queue.remove().run();
        assert !focus.visible();
        var old = new Stub();
        links.onServiceConnected(BluetoothProfile.A2DP, old);
        queue.remove().run();
        assert !focus.visible() && released.equals(List.of(old));
        assert Arrays.equals(focus.frame(new BluetoothProfiles.Snapshot()), new byte[4]);
        queue.remove().run();
        assert focus.visible() && !focus.confirm(devices, 1);
        var fresh = new BluetoothProfiles.Snapshot();
        fresh.connected.add("00:11:22:33:44:55");
        fresh.addBonded("00:11:22:33:44:55", new byte[]{66}, 0);
        assert !focus.confirm(fresh, 1);
        focus.frame(fresh);
        assert focus.confirm(fresh, 1) && !focus.confirm(fresh, 1);
        var late = new Stub();
        links.onServiceConnected(BluetoothProfile.HEADSET, late);
        while (!queue.isEmpty()) queue.remove().run();
        assert released.equals(List.of(old, late));
        assert events.equals(List.of("snapshot", "empty", "snapshot"));
    }

    public static void main(String[] args) throws java.io.IOException {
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
