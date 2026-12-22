package org.sailfishos.nativequick;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

final class BootPixels {
    static final int WIDTH = 360, HEIGHT = 720;
    final int width, height;
    private final int[] centers = new int[WIDTH * HEIGHT];

    BootPixels(int width, int height) {
        QuickFrame.frameBytes(width, height);
        this.width = width;
        this.height = height;
        // Map check-pixel centers once; the source stride is in pixels for all three formats.
        for (int y = 0; y < HEIGHT; y++) {
            int row = (2 * y + 1) * height / (2 * HEIGHT);
            for (int x = 0; x < WIDTH; x++)
                centers[y * WIDTH + x] = row * width + (2 * x + 1) * width / (2 * WIDTH);
        }
    }

    static float themeRatio(int width, int height) {
        return Math.max(1, Math.round(Math.min(width / 480f, height / 960f) * 4)) / 4f;
    }

    void sample(ByteBuffer slot, int packing, int[] pixels) {
        if (pixels.length != centers.length) throw new IllegalArgumentException("invalid check grid");
        if (slot.remaining() / (packing == 2 ? 2 : 4) < width * height)
            throw new java.nio.BufferUnderflowException();
        decode(slot, packing, pixels, centers);
    }

    static void decode(ByteBuffer slot, int packing, int[] pixels, int[] centers) {
        var buffer = slot.duplicate().order(ByteOrder.LITTLE_ENDIAN);
        if (packing == 2) {
            var source = buffer.asShortBuffer();
            for (int i = 0; i < pixels.length; i++) {
                int c = source.get(centers[i]) & 65535;
                int r = (c >> 11) * 255 / 31, g = ((c >> 5) & 63) * 255 / 63, b = (c & 31) * 255 / 31;
                pixels[i] = 0xff000000 | (r << 16) | (g << 8) | b;
            }
        } else {
            var source = buffer.asIntBuffer();
            for (int i = 0; i < pixels.length; i++) {
                int c = source.get(centers[i]);
                pixels[i] = packing == 0 ? (c & 0xff00ff00) | ((c & 255) << 16) | ((c >>> 16) & 255) : c;
            }
        }
    }
}
