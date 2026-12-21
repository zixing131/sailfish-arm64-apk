package org.sailfishos.nativequick;

import java.util.Arrays;

public final class FocusRegionTest {
    public static void main(String[] args) {
        assert Arrays.equals(FocusRegion.map(10, 12, 4000, 3000, 640, 480, 32768, 32768), new int[]{1760, 1262, 500});
        assert Arrays.equals(FocusRegion.map(10, 12, 4000, 3000, 1280, 720, 0, 0), new int[]{10, 387, 375});
        assert Arrays.equals(FocusRegion.map(10, 12, 4000, 3000, 1280, 720, 65535, 65535), new int[]{3635, 2262, 375});
        assert Arrays.equals(FocusRegion.map(0, 0, 4000, 2250, 640, 480, 0, 65535), new int[]{500, 1875, 375});
        for (int x : new int[]{-1, 65536}) {
            try {
                FocusRegion.map(0, 0, 4000, 3000, 640, 480, x, 0);
                throw new AssertionError("unbounded focus point");
            } catch (IllegalArgumentException expected) { }
        }
    }
}
