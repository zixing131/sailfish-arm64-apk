package org.sailfishos.nativequick;

import java.nio.ByteBuffer;
import java.util.Arrays;

public final class Yuv420Test {
    public static void main(String[] args) {
        byte[] pixels = new byte[12];
        var y = ByteBuffer.wrap(new byte[]{99, 1, 2, 3, 4, 99, 99, 5, 6, 7, 8}, 1, 10);
        var vu = ByteBuffer.wrap(new byte[]{11, 9, 12, 10});
        Yuv420.plane(y, 6, 1, 4, 2, pixels, 0);
        Yuv420.plane(vu.duplicate().position(1), 4, 2, 2, 1, pixels, 8);
        Yuv420.plane(vu, 4, 2, 2, 1, pixels, 10);
        assert Arrays.equals(pixels, new byte[]{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
        try {
            Yuv420.plane(vu.limit(2), 4, 2, 2, 1, pixels, 10);
            throw new AssertionError("truncated chroma accepted");
        } catch (IllegalArgumentException expected) { }
    }
}
