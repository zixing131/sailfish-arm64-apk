package org.sailfishos.nativequick;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;

public final class QuickFrameTest {
    private static QuickFrame read(int... data) throws IOException {
        var b = ByteBuffer.allocate(data.length * 4);
        for (int n : data) b.putInt(n);
        var frame = new QuickFrame();
        frame.read(new DataInputStream(new ByteArrayInputStream(b.array())));
        return frame;
    }

    public static void main(String[] args) throws IOException {
        for (int message = 0; message <= 5; message++) assert QuickFrame.desktopSlot(message) == message % 2;
        for (int message : new int[]{-2, -1, 6, Integer.MAX_VALUE}) {
            try {
                QuickFrame.desktopSlot(message);
                throw new AssertionError("accepted bad frame metadata");
            } catch (IOException expected) { }
        }
        var f = read(1, -10, 72, 48, 56, 0xff40e5d1, 24, -1);
        assert f.size == 6 && f.words[0] == -10 && f.words[4] == 0xff40e5d1;
        assert f.layerBytes == -1;
        int[] packet = new int[8 + f.layer.length / 4];
        packet[0] = 1;
        packet[7] = f.layer.length;
        packet[8] = 0x12345678;
        assert read(packet).layer[0] == 0x12;
        for (int[] bad : new int[][]{{0}, {65}, {Integer.MAX_VALUE}, {1, 1},
                {1, 0, 0, 1, 1, -1, 0, Integer.MAX_VALUE}, {1, 0, 0, 1, 1, -1, 0, f.layer.length},
                {1, 0, 0, 10, 10, -1, 6}, {1, Integer.MIN_VALUE, 0, 5, 5, -1, 0}}) {
            try {
                read(bad);
                throw new AssertionError("accepted invalid geometry");
            } catch (IOException expected) { }
        }
    }
}
