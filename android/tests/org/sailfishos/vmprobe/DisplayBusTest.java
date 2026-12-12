package org.sailfishos.vmprobe;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

public final class DisplayBusTest {
    public static void main(String[] args) {
        // a{sv} 的字典项按 8 字节对齐；数组长度不包含开头的填充。
        assert java.util.Arrays.equals(DisplayBus.properties(false), new byte[4]);
        ByteBuffer b = ByteBuffer.wrap(DisplayBus.properties(true)).order(ByteOrder.LITTLE_ENDIAN);
        assert b.getInt() == b.capacity() - 8;
        assert b.getInt() == 0;
        assert readString(b).equals("Interfaces");
        assert b.get() == 2 && b.get() == 'a' && b.get() == 's' && b.get() == 0;
        assert b.get() == 0;
        assert b.getInt() == b.remaining();
        assert readString(b).equals("org.qemu.Display1.Listener.Unix.Map");
        assert !b.hasRemaining();
    }

    private static String readString(ByteBuffer b) {
        byte[] data = new byte[b.getInt()];
        b.get(data);
        assert b.get() == 0;
        return new String(data, StandardCharsets.US_ASCII);
    }
}
