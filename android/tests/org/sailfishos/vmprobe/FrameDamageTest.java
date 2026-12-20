package org.sailfishos.vmprobe;

import java.io.IOException;

public final class FrameDamageTest {
    public static void main(String[] args) throws Exception {
        var region = new FrameDamage();
        region.include(500, 1100, 40, 72, 540, 1172);
        region.include(480, 1120, 10, 10, 540, 1172);
        assert region.left == 480 && region.top == 1100 && region.right == 540 && region.bottom == 1172;
        region.reset(540, 1172);
        region.include(12, 18, 10, 10, 540, 1172);
        assert region.left == 0 && region.top == 0 && region.right == 540 && region.bottom == 1172;
        region.reset(0, 0);
        region.include(8, 6, 4, 3, 540, 1172);
        assert region.left == 8 && region.top == 6 && region.right == 12 && region.bottom == 9;
        for (int[] r : new int[][]{{-1,0,1,1},{0,0,0,1},{539,1171,2,1},{0,Integer.MAX_VALUE,1,2}}) {
            try {
                region.include(r[0], r[1], r[2], r[3], 540, 1172);
                throw new AssertionError("accepted out-of-bounds damage");
            } catch (IOException expected) { }
        }
    }
}
