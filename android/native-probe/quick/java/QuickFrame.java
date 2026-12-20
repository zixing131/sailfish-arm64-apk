package org.sailfishos.nativequick;

import java.io.DataInputStream;
import java.io.IOException;

final class QuickFrame {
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
