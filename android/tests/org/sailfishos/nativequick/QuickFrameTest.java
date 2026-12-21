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

    private static void checkRegions(int format) {
        var raw = ByteBuffer.allocateDirect(360 * 720 * 4);
        var input = raw.asReadOnlyBuffer();
        var trace = new QuickFrame.Trace();
        int bytes = format == 2 ? 2 : 4;
        trace.sample(input, format, 360, 720, 0);
        long all = trace.full, body = trace.body, center = trace.center;
        raw.put(47 * 360 * bytes, (byte)1);
        trace.sample(input, format, 360, 720, 100_000_000);
        assert trace.damage.equals(" base=" + all + " area=1x1");
        assert trace.full != all && trace.body == body && trace.center == center;
        all = trace.full;
        raw.put((48 * 360 + 354) * bytes, (byte)2);
        trace.sample(input, format, 360, 720, 110_000_000);
        assert trace.damage.isEmpty();
        assert trace.full != all && trace.body != body && trace.center == center;
        raw.put((719 * 360 + 353) * bytes, (byte)3);
        raw.put((694 * 360 + 352) * bytes + bytes - 1, (byte)3);
        trace.sample(input, format, 360, 720, 910_000_000);
        assert trace.damage.endsWith(" area=2x26");
        assert trace.center != center && input.position() == 0 && input.limit() == raw.capacity();
        if (bytes == 2) {
            all = trace.full;
            raw.put(360 * 720 * bytes, (byte)4);
            trace.sample(input, format, 360, 720, 1_010_000_000);
            assert trace.full == all && trace.damage.isEmpty();
        }
    }

    public static void main(String[] args) throws IOException {
        for (int format = 0; format < 3; format++) {
            checkRegions(format);
            var data = ByteBuffer.allocateDirect(12).order(java.nio.ByteOrder.LITTLE_ENDIAN);
            if (format == 2) data.putShort((short)0xf800).putShort((short)0x7e0).putShort((short)0x1f);
            else data.putInt(format == 1 ? 0xffff0000 : 0xff0000ff).putInt(0xff00ff00).putInt(format == 1 ? 0xff0000ff : 0xffff0000);
            var input = data.flip().asReadOnlyBuffer();
            int[] colors = new int[3];
            BootPixels.decode(input, format, colors);
            assert input.position() == 0 && java.util.Arrays.equals(colors, new int[]{0xffff0000, 0xff00ff00, 0xff0000ff});
        }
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
