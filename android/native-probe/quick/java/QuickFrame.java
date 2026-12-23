package org.sailfishos.nativequick;

import java.io.DataInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.zip.CRC32;

final class QuickFrame {
    static int frameBytes(int width, int height) {
        if (width < 240 || height < 240 || width > 8192 || height > 8192 || (long) width * height > 16_777_216)
            throw new IllegalArgumentException("不支持的桌面尺寸：" + width + "×" + height);
        return width * height * 4;
    }

    static final int MAX_WORDS = 64 * 6;
    static final int LAYER_WIDTH = 360, LAYER_HEIGHT = 56;
    final byte[] layer = new byte[LAYER_WIDTH * LAYER_HEIGHT * 4];
    int layerBytes;
    final int[] words = new int[MAX_WORDS];
    int size;

    static int format(int message) { return (message >>> 1) & 3; }
    static int skipTop(int message) { return (message >>> 3) & 8191; }
    static int skipBottom(int message) { return (message >>> 16) & 8191; }
    static boolean isAhb(int message) { return ((message >>> 29) & 1) != 0; }

    static int desktopSlot(int message, int height) throws IOException {
        if (message >>> 30 != 0 || format(message) == 3 || skipTop(message) + skipBottom(message) >= height)
            throw new IOException("非法桌面缓冲槽、像素格式或更新区域");
        return message & 1;
    }

    // Additional regions diagnose clock and scrollbar updates. The full texture always drives frame timing.
    static final class Trace {
        private final CRC32 crc = new CRC32();
        long full, body, center;
        private byte[][] previous;
        private byte[] scratch;
        private int lastFormat = -1;
        private long lastTime;
        String damage = "";

        void sample(ByteBuffer pixels, int format, int width, int height, long time) {
            int bpp = format == 2 ? 2 : 4;
            int stride = width * bpp;
            var source = pixels.duplicate().limit(stride * height);
            // Keep the previous upload in test memory only. Report dimensions, never positions or pixels.
            if (previous == null || previous.length != height || scratch.length != stride) {
                previous = new byte[height][stride];
                scratch = new byte[stride];
                lastFormat = -1;
            }
            boolean compare = format == lastFormat && time - lastTime >= 80_000_000L;
            int left = stride, right = -1, top = height, bottom = -1;
            source.rewind();
            for (int y = 0; y < height; y++) {
                byte[] row = previous[y];
                source.get(scratch);
                // Skip identical rows in bulk; only the outermost changed bytes can expand the bounds.
                if (compare && !java.util.Arrays.equals(row, scratch)) {
                    top = Math.min(y, top);
                    bottom = y;
                    for (int x = 0; x < left; x++) {
                        if (row[x] != scratch[x]) { left = x; break; }
                    }
                    for (int x = stride - 1; x > right; x--) {
                        if (row[x] != scratch[x]) { right = x; break; }
                    }
                }
                previous[y] = scratch;
                scratch = row;
            }
            damage = bottom < 0 ? "" : " base=" + full + " area=" + (right / bpp - left / bpp + 1) + "x" + (bottom - top + 1);
            lastFormat = format;
            lastTime = time;
            crc.reset();
            crc.update(format);
            crc.update(source.rewind());
            full = crc.getValue();
            crc.reset();
            crc.update(format);
            int statusHeight = height / 15, scrollWidth = height / 120;
            crc.update(source.position(statusHeight * stride));
            body = crc.getValue();
            crc.reset();
            crc.update(format);
            for (int y = statusHeight; y < height; y++) {
                source.limit((y + 1) * stride - scrollWidth * bpp);
                crc.update(source.position(y * stride));
            }
            center = crc.getValue();
        }
    }

    void read(DataInputStream in) throws IOException {
        int count = in.readInt();
        if (count <= 0 || count > MAX_WORDS / 6) throw new IOException("图元数量无效");
        for (int i = 0; i < count * 6; i += 6) {
            for (int j = 0; j < 6; j++) words[i+j] = in.readInt();
            int w = words[i+2], h = words[i+3], r = words[i+5];
            if (Math.abs((long)words[i]) > 4096 || Math.abs((long)words[i+1]) > 4096
                    || w < 0 || w > 4096 || h < 0 || h > 4096 || r < 0 || r > Math.min(w, h) / 2)
                throw new IOException("图元范围无效");
        }
        layerBytes = in.readInt();
        if (layerBytes == layer.length) in.readFully(layer);
        else if (layerBytes != -1 && layerBytes != 0) throw new IOException("无效的 Wayland 图层长度");
        size = count * 6;
    }
}
