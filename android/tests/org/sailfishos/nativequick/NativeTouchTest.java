package org.sailfishos.nativequick;

import java.nio.ByteBuffer;
import org.sailfishos.vmprobe.NativeTouch;

public final class NativeTouchTest {
    private static void checkDesktop(int width, int height, int nearX, int nearY) {
        var b = ByteBuffer.allocate(NativeTouch.BYTES);
        var desktop = new NativeTouch(width, height);
        desktop.set(0, 180f / 360, 360f / 720, true);
        desktop.finish(0, -1);
        desktop.set(0, 359f / 360, 719f / 720, false);
        desktop.finish(-1, -1);
        desktop.set(0, 1, 1, false);
        desktop.finish(-1, 0);
        assert desktop.write(b, 1) && b.getInt(4) == (1 << 30 | (width / 2) << 16 | height / 2);
        assert desktop.write(b, 1) && b.getInt(4) == (2 << 30 | nearX << 16 | nearY);
        assert !desktop.write(b, 1) && b.getInt(4) == (3 << 30 | (width - 1) << 16 | (height - 1));
        assert b.position() == NativeTouch.BYTES;
    }

    public static void main(String[] args) throws InterruptedException {
        checkDesktop(1216, 2640, 1212, 2636);
        checkDesktop(1080, 2344, 1077, 2340);
        checkDesktop(1080, 1920, 1077, 1917);
        checkDesktop(360, 720, 359, 719);
        var b = ByteBuffer.allocate(NativeTouch.BYTES);
        var t = new NativeTouch(360, 720);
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

        t.set(1, .1f, .1f, true);
        t.finish(1, -1);
        t.signal(false);
        t.awaitTick();
        assert !t.write(b, 1) && b.getInt(0) == 257;
        t.set(1, .2f, .1f, false);
        t.finish(-1, -1);
        var waiter = new Thread(() -> {
            try { t.awaitTick(); }
            catch (InterruptedException e) { throw new AssertionError(e); }
        });
        waiter.setDaemon(true);
        waiter.start();
        for (int i = 0; i < 100 && waiter.getState() != Thread.State.WAITING; i++) Thread.sleep(2);
        assert waiter.getState() == Thread.State.WAITING : "queued motion bypassed pacing";
        t.set(1, .75f, .1f, false);
        t.finish(-1, -1);
        t.signal(false);
        waiter.join(1000);
        assert !waiter.isAlive() && !t.write(b, 1);
        assert b.getInt(0) == 258 && (b.getInt(4) >>> 16 & 0x3fff) == 270;
    }
}
