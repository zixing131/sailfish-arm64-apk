package org.sailfishos.nativequick;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

final class BootPixels {
    static void decode(ByteBuffer slot, int packing, int[] pixels) {
        var buffer = slot.duplicate().order(ByteOrder.LITTLE_ENDIAN);
        if (packing == 2) {
            var source = buffer.asShortBuffer();
            for (int i = 0; i < pixels.length; i++) {
                int c = source.get() & 65535;
                int r = (c >> 11) * 255 / 31, g = ((c >> 5) & 63) * 255 / 63, b = (c & 31) * 255 / 31;
                pixels[i] = 0xff000000 | (r << 16) | (g << 8) | b;
            }
        } else {
            buffer.asIntBuffer().get(pixels);
            if (packing == 0) for (int i = 0; i < pixels.length; i++) {
                int c = pixels[i];
                pixels[i] = (c & 0xff00ff00) | ((c & 255) << 16) | ((c >>> 16) & 255);
            }
        }
    }
}
