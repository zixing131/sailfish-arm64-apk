package org.sailfishos.vmprobe;

import java.util.Arrays;

final class TouchSlots {
    static final int MAX = 10;
    final int[] ids = new int[MAX];
    final float[] x = new float[MAX], y = new float[MAX];

    TouchSlots() { Arrays.fill(ids, -1); }
    TouchSlots(TouchSlots src) {
        System.arraycopy(src.ids, 0, ids, 0, MAX);
        System.arraycopy(src.x, 0, x, 0, MAX);
        System.arraycopy(src.y, 0, y, 0, MAX);
    }

    int index(int id) {
        for (int i = 0; i < MAX; i++) if (ids[i] == id) return i;
        return -1;
    }
    void set(int id, float px, float py, boolean down) {
        int slot = index(id);
        if (down && slot < 0 && px >= 0 && px <= 1 && py >= 0 && py <= 1) slot = index(-1);
        if (slot < 0) return;
        ids[slot] = id;
        x[slot] = Math.max(0, Math.min(1, px));
        y[slot] = Math.max(0, Math.min(1, py));
    }
    void release(int id) {
        int slot = index(id);
        if (slot >= 0) ids[slot] = -1;
    }
    boolean active() {
        for (int id : ids) if (id >= 0) return true;
        return false;
    }
}
