package org.sailfishos.nativequick;

import java.nio.ByteBuffer;

/** Camera2 planes can be padded and U/V can be interleaved views of the same storage. */
final class Yuv420 {
    static void plane(ByteBuffer src, int rowStride, int pixelStride, int width, int height, byte[] dst, int offset) {
        int start = src.position();
        if (width <= 0 || height <= 0 || pixelStride < 1 || rowStride < (width - 1L) * pixelStride + 1
                || offset < 0 || (long)width * height > dst.length - offset
                || (height - 1L) * rowStride + (width - 1L) * pixelStride >= src.remaining())
            throw new IllegalArgumentException("Invalid Camera2 plane");
        for (int y = 0; y < height; y++) {
            int row = start + y * rowStride;
            if (pixelStride == 1) {
                src.position(row);
                src.get(dst, offset, width);
                offset += width;
            } else {
                for (int x = 0; x < width; x++) dst[offset++] = src.get(row + x * pixelStride);
            }
        }
    }
}
