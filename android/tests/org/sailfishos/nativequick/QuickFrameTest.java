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
        var f = read(1, -10, 72, 48, 56, 0xff40e5d1, 24);
        assert f.size == 6 && f.words[0] == -10 && f.words[4] == 0xff40e5d1;
        for (int[] bad : new int[][]{{0}, {65}, {Integer.MAX_VALUE}, {1, 1},
                {1, 0, 0, 10, 10, -1, 6}, {1, Integer.MIN_VALUE, 0, 5, 5, -1, 0}}) {
            try {
                read(bad);
                throw new AssertionError("accepted invalid geometry");
            } catch (IOException expected) { }
        }
    }
}
