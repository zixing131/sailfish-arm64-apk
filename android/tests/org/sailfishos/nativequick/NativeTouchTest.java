package org.sailfishos.nativequick;

import java.nio.ByteBuffer;
import org.sailfishos.vmprobe.NativeTouch;

public final class NativeTouchTest {
    public static void main(String[] args) throws InterruptedException {
        var t = new NativeTouch(360, 720);
        var b = ByteBuffer.allocate(NativeTouch.BYTES);
        t.set(17, .1f, .3f, true);
        t.finish(17, -1);
        t.set(5, .9f, .7f, true);
        t.finish(5, -1);
        t.set(17, .5f, .5f, false);
        t.finish(-1, -1);
        t.set(5, .1f, .3f, false);
        t.set(17, .9f, .7f, false);
        t.finish(-1, -1);
        t.finish(-1, 17);
        t.set(5, 1.5f, -.5f, false);
        t.finish(-1, 5);
        assert t.write(b, 1);
        assert b.getInt(0) == 257 && b.getInt(4) >>> 30 == 1 && b.getInt(8) == 0;
        assert t.write(b, 1);
        assert b.getInt(4) >>> 30 == 2 && b.getInt(8) >>> 30 == 1;
        assert t.write(b, 1);
        assert (b.getInt(4) >>> 16 & 0x3fff) == 324 && (b.getInt(8) >>> 16 & 0x3fff) == 36;
        assert t.write(b, 1);
        assert b.getInt(4) >>> 30 == 3 && b.getInt(8) >>> 30 == 2;
        assert !t.write(b, 1);
        assert b.getInt(4) == 0 && b.getInt(8) == (3 << 30 | 359 << 16);
        t.set(6, .4f, .5f, true);
        t.finish(6, -1);
        t.cancel();
        assert !t.write(b, 3);
        assert b.getInt(0) == 772 && b.getInt(4) == 0;
        assert !t.write(b, 1);
        assert b.getInt(0) == 256 && b.getInt(4) == 0;
        t.signal(true);
        t.signal(true);
        t.awaitTick();
        assert !t.write(b, 1) && b.getInt(0) == 261;
        assert !t.write(b, 1) && b.getInt(0) == 256;
        t.signal(false);
        t.signal(true);
        assert !t.write(b, 1) && b.getInt(0) == 256;
        t.signal(true);
        assert !t.write(b, 3) && b.getInt(0) == 768;
        t.signal(true);
        t.set(9, .5f, .5f, true);
        t.finish(9, -1);
        t.finish(-1, 9);
        assert t.write(b, 1) && b.getInt(0) == 257;
        assert !t.write(b, 1) && b.getInt(0) == 259;
    }
}
