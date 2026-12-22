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

    private static void checkRegions(int format, int width, int height, int top, int right) {
        var raw = ByteBuffer.allocateDirect(QuickFrame.frameBytes(width, height));
        var input = raw.asReadOnlyBuffer();
        var trace = new QuickFrame.Trace();
        int bytes = format == 2 ? 2 : 4;
        trace.sample(input, format, width, height, 0);
        long all = trace.full, body = trace.body, center = trace.center;
        raw.put((top - 1) * width * bytes, (byte)1);
        trace.sample(input, format, width, height, 100_000_000);
        assert trace.damage.equals(" base=" + all + " area=1x1");
        assert trace.full != all && trace.body == body && trace.center == center;
        all = trace.full;
        int edge = width - right;
        raw.put((top * width + edge) * bytes, (byte)2);
        trace.sample(input, format, width, height, 110_000_000);
        assert trace.damage.isEmpty();
        assert trace.full != all && trace.body != body && trace.center == center;
        raw.put((top * width + edge - 1) * bytes, (byte)3);
        raw.put(((top + 25) * width + edge) * bytes + bytes - 1, (byte)3);
        trace.sample(input, format, width, height, 910_000_000);
        assert trace.damage.endsWith(" area=2x26");
        assert trace.center != center && input.position() == 0 && input.limit() == raw.capacity();
        all = trace.full;
        center = trace.center;
        raw.put(width * height * bytes - 1, (byte)4);
        trace.sample(input, format, width, height, 1_010_000_000);
        assert trace.full != all && trace.center == center && trace.damage.endsWith(" area=1x1");
        raw.put((width * 2 - 1) * bytes, (byte)9);
        raw.put(width * 2 * bytes + bytes - 1, (byte)8);
        raw.put(width * 3 * bytes, (byte)7);
        trace.sample(input, format, width, height, 1_100_000_000);
        assert trace.damage.endsWith(" area=" + width + "x3");
        if (bytes == 2) {
            all = trace.full;
            raw.put(width * height * bytes, (byte)4);
            trace.sample(input, format, width, height, 1_200_000_000);
            assert trace.full == all && trace.damage.isEmpty();
        }
    }

    private static void checkDesktop(BootPixels sampler, int format) {
        int width = sampler.width, height = sampler.height;
        int bytes = format == 2 ? 2 : 4;
        int size = width * height * bytes;
        // A nonzero start catches reads relative to the backing buffer rather than the slot.
        int start = 3;
        var raw = ByteBuffer.allocateDirect(start + QuickFrame.frameBytes(width, height)).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        int[] expected = new int[360 * 720];
        if (format == 2) java.util.Arrays.fill(expected, 0xff000000);
        for (int[] point : new int[][]{{0, 0}, {1, 1}, {179, 359}, {180, 360}, {359, 719}}) {
            int x = (int)((point[0] + 0.5) * width / 360);
            int y = (int)((point[1] + 0.5) * height / 720);
            int offset = start + (y * width + x) * bytes;
            if (format == 2) raw.putShort(offset, (short)0xf800);
            else raw.putInt(offset, format == 0 ? 0xff0000ff : 0xffff0000);
            expected[point[1] * 360 + point[0]] = 0xffff0000;
        }
        if (format == 2) raw.putShort(start + size, (short)0xffff);
        var input = raw.asReadOnlyBuffer().position(start);
        var pixels = new int[expected.length];
        sampler.sample(input, format, pixels);
        assert java.util.Arrays.equals(expected, pixels);
        assert input.position() == start && input.limit() == raw.capacity() && input.order() == java.nio.ByteOrder.BIG_ENDIAN;
        input.limit(start + size - 1);
        try {
            sampler.sample(input, format, pixels);
            throw new AssertionError("accepted truncated desktop slot");
        } catch (java.nio.BufferUnderflowException expectedFailure) { }
    }

    private static void checkSize(int width, int height, int top, int right, double ratio) {
        assert QuickFrame.frameBytes(width, height) == width * height * 4;
        var sampler = new BootPixels(width, height);
        assert BootPixels.themeRatio(width, height) == ratio;
        for (int format = 0; format < 3; format++) {
            checkRegions(format, width, height, top, right);
            checkDesktop(sampler, format);
        }
    }

    public static void main(String[] args) throws IOException {
        checkSize(1216, 2640, 176, 22, 2.5);
        checkSize(1080, 2344, 156, 19, 2.25);
        checkSize(1080, 1920, 128, 16, 2.0);
        checkSize(360, 720, 48, 6, 0.75);
        assert QuickFrame.frameBytes(240, 240) == 240 * 240 * 4;
        assert QuickFrame.frameBytes(8192, 2048) == 67_108_864;
        assert QuickFrame.frameBytes(2048, 8192) == 67_108_864;
        for (int[] bad : new int[][]{{239, 720}, {360, 239}, {8193, 240}, {240, 8193},
                {4096, 4097}, {0, 0}, {-1, 720}, {Integer.MAX_VALUE, Integer.MAX_VALUE}}) {
            try {
                QuickFrame.frameBytes(bad[0], bad[1]);
                throw new AssertionError("accepted invalid desktop size");
            } catch (IllegalArgumentException expected) { }
        }
        for (int format = 0; format < 3; format++) {
            var data = ByteBuffer.allocateDirect(12).order(java.nio.ByteOrder.LITTLE_ENDIAN);
            if (format == 2) data.putShort((short)0xf800).putShort((short)0x7e0).putShort((short)0x1f);
            else data.putInt(format == 1 ? 0xffff0000 : 0xff0000ff).putInt(0xff00ff00).putInt(format == 1 ? 0xff0000ff : 0xffff0000);
            var input = data.flip().asReadOnlyBuffer();
            int[] colors = new int[3];
            BootPixels.decode(input, format, colors, new int[]{0, 1, 2});
            assert input.position() == 0 && java.util.Arrays.equals(colors, new int[]{0xffff0000, 0xff00ff00, 0xff0000ff});
        }
        for (int low = 0; low <= 5; low++) {
            for (int top : new int[]{0, 135, 8191}) {
                int message = low | top << 3 | (8191 - top) << 16;
                assert QuickFrame.desktopSlot(message, 8192) == low % 2;
                assert QuickFrame.format(message) == low / 2 && QuickFrame.skipTop(message) == top;
                assert QuickFrame.skipBottom(message) == 8191 - top;
            }
        }
        for (int message : new int[]{-2, -1, 6, Integer.MAX_VALUE, 1 << 29, 719 << 3 | 1 << 16, 721 << 16}) {
            try {
                QuickFrame.desktopSlot(message, 720);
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
