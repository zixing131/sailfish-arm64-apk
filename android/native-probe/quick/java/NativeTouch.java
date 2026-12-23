package org.sailfishos.vmprobe;

import java.nio.ByteBuffer;
import java.util.ArrayDeque;

/** One Android action, one Wayland touch frame. Slot identity survives pointer index changes. */
public final class NativeTouch {
    public static final int BYTES = 4 * (1 + TouchSlots.MAX);
    private final int width, height;
    private final ArrayDeque<int[]> queue = new ArrayDeque<>();
    private TouchSlots slots = new TouchSlots();
    private boolean tick, ready;

    public NativeTouch(int width, int height) {
        this.width = width;
        this.height = height;
    }

    // Only the UI thread updates the current slots, the I/O thread consumes completed packets.
    public void set(int id, float x, float y, boolean down) {
        slots.set(id, x, y, down);
    }

    public synchronized void finish(int downId, int upId) {
        int action = downId >= 0 ? 1 : upId >= 0 ? 3 : 2;
        if (action == 2 && !queue.isEmpty() && queue.peekLast()[0] == 2) queue.removeLast();
        if (queue.size() >= 32) {
            cancel();
            return;
        }
        int[] words = new int[TouchSlots.MAX + 1];
        words[0] = action;
        for (int i = 0; i < TouchSlots.MAX; ++i) {
            int id = slots.ids[i];
            if (id < 0) continue;
            int x = Math.min(width - 1, (int)(slots.x[i] * width));
            int y = Math.min(height - 1, (int)(slots.y[i] * height));
            int phase = id == downId ? 1 : id == upId ? 3 : 2;
            words[i+1] = (phase << 30) | (x << 16) | y;
        }
        if (upId >= 0) slots.release(upId);
        queue.add(words);
    }

    public synchronized void cancel() {
        queue.clear();
        slots = new TouchSlots();
        var words = new int[TouchSlots.MAX + 1];
        words[0] = 4;
        queue.add(words);
    }

    public synchronized void goToSwitcher() {
        queue.clear();
        slots = new TouchSlots();
        var words = new int[TouchSlots.MAX + 1];
        words[0] = 6;
        queue.add(words);
        tick = true;
        notify();
    }

    public synchronized boolean isActive() {
        if (!queue.isEmpty()) return true;
        for (int i = 0; i < TouchSlots.MAX; ++i) {
            if (slots.ids[i] >= 0) return true;
        }
        return false;
    }

    public synchronized void signal(boolean frameOnly) {
        if (frameOnly) ready = true;
        else tick = true;
        notify();
    }

    public synchronized void awaitTick() throws InterruptedException {
        while (!tick && !ready) wait();
    }

    public synchronized boolean write(ByteBuffer buffer, int keyguard) {
        int[] words = queue.poll();
        // A display tick or queued input always takes precedence over a presentation-only poll.
        int idle = ready && !tick && keyguard == 1 ? 5 : 0;
        ready = tick = false;
        buffer.clear();
        buffer.putInt((keyguard << 8) | (words == null ? idle : words[0]));
        for (int i = 1; i <= TouchSlots.MAX; i++) buffer.putInt(words == null ? 0 : words[i]);
        return !queue.isEmpty();
    }
}
