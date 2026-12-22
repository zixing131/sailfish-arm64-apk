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

    static int desktopSlot(int message) throws IOException {
        if (message < 0 || message > 5) throw new IOException("非法桌面缓冲槽或像素格式");
        return message & 1;
    }

    // Additional regions diagnose clock and scrollbar updates. The full texture always drives frame timing.
    static final class Trace {
        private final CRC32 crc = new CRC32();
        long full, body, center;
        private byte[] previous, scratch;
        private int lastFormat = -1;
        private long lastTime;
        String damage = "";

        void sample(ByteBuffer pixels, int format, int width, int height, long time) {
            int bpp = format == 2 ? 2 : 4;
            int stride = width * bpp;
            var source = pixels.duplicate().limit(stride * height);
            // Keep the previous upload in test memory only. Report dimensions, never positions or pixels.
            int size = source.limit();
            if (previous == null || previous.length < size) {
                previous = new byte[size];
                scratch = new byte[size];
                lastFormat = -1;
            }
            source.rewind().get(scratch, 0, size);
            damage = "";
            if (format == lastFormat && time - lastTime >= 80_000_000L) {
                int left = width, top = height, right = -1, bottom = -1;
                for (int i = 0; i < size; i++) {
                    if (previous[i] == scratch[i]) continue;
                    int y = i / stride, x = i % stride / bpp;
                    left = Math.min(left, x);
                    right = Math.max(right, x);
                    top = Math.min(top, y);
                    bottom = Math.max(bottom, y);
                    i += bpp - 1 - i % bpp;
                }
                if (right >= left) damage = " base=" + full + " area=" + (right - left + 1) + "x" + (bottom - top + 1);
            }
            byte[] swap = previous;
            previous = scratch;
            scratch = swap;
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
