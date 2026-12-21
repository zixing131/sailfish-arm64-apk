package org.sailfishos.nativequick;

import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothProfile;
import java.util.ArrayList;
import java.util.List;

public final class BluetoothProfilesTest {
    private static final class Stub implements BluetoothProfile {
        public List<BluetoothDevice> getConnectedDevices() { throw new AssertionError(); }
        public List<BluetoothDevice> getDevicesMatchingConnectionStates(int[] states) { throw new AssertionError(); }
        public int getConnectionState(BluetoothDevice device) { throw new AssertionError(); }
    }

    public static void main(String[] args) {
        var released = new ArrayList<BluetoothProfile>();
        int[] updates = {0};
        var links = new BluetoothProfiles((id, proxy) -> released.add(proxy), () -> updates[0]++);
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
