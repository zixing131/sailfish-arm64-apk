package org.sailfishos.vmprobe;

public final class TouchSlotsTest {
    public static void main(String[] args) {
        var points = new TouchSlots();
        points.set(17, -1, .5f, true);
        assert !points.active();
        points.set(17, .2f, .7f, true);
        points.set(6, .8f, .5f, true);
        var frame = new TouchSlots(points);
        points.release(17);
        points.set(6, 2, -1, false);
        assert points.index(6) == 1 && points.x[1] == 1 && points.y[1] == 0;
        assert frame.index(17) == 0 && frame.y[1] == .5f;
        points.set(31, .4f, .3f, true);
        assert points.index(31) == 0 && points.index(6) == 1;
        for (int i = 0; i < 6; i++) points.set(i, .5f, .5f, true);
        for (int i = 7; i <= 9; i++) points.set(i, .5f, .5f, true);
        assert points.index(8) == 9 && points.index(9) == -1;
        for (int i = 0; i < 32; i++) points.release(i);
        assert !points.active();
    }
}
