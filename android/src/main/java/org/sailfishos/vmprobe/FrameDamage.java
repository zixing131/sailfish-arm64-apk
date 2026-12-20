package org.sailfishos.vmprobe;

import java.io.IOException;

// One upload covers every update coalesced before the next Android frame.
final class FrameDamage {
    int left, top, right, bottom;

    void reset(int width, int height) {
        left = top = 0;
        right = width;
        bottom = height;
    }

    void include(int x, int y, int w, int h, int width, int height) throws IOException {
        if (x < 0 || y < 0 || w <= 0 || h <= 0 || x > width - w || y > height - h)
            throw new IOException("帧更新区域越界");
        left = right == 0 ? x : Math.min(left, x);
        top = bottom == 0 ? y : Math.min(top, y);
        right = Math.max(right, x + w);
        bottom = Math.max(bottom, y + h);
    }
}
