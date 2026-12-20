package org.sailfishos.vmprobe;

import android.hardware.HardwareBuffer;
import android.net.LocalSocket;
import android.opengl.GLES30;
import android.os.ParcelFileDescriptor;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.util.LinkedHashMap;

final class GuestDisplay implements DisplayBus.Listener {
    private final LinkedHashMap<String, ByteBuffer> buffers = new LinkedHashMap<>(8, .75f, true);
    private final FrameDamage damage = new FrameDamage();
    private ByteBuffer pixels;
    private int width, height, stride, format;
    private GuestScreen screen;
    private HardwareBuffer hardware;
    private GpuFrames.Fence fence;
    private boolean synchronous, reported;
    private LocalSocket transport;
    private int slot;
    private boolean shared;

    synchronized void attach(GuestScreen target) {
        // A fence cannot survive eglTerminate when the last Surface is paused.
        if (screen != null && screen != target && fence != null) screen.queueEvent(this::drain);
        screen = target;
        if (target != null) {
            damage.reset(width, height);
            target.requestRender();
        }
    }

    private synchronized void drain() {
        if (fence != null) {
            GLES30.glFinish();
            fence.destroy();
            fence = null;
        }
    }

    private static void check(int w, int h, int pitch, int fmt) throws IOException {
        if (w <= 0 || w > 4096 || h <= 0 || h > 4096 || pitch < w * 4 || (pitch & 3) != 0
                || (long)pitch * h > 32L << 20 || (fmt >>> 24) != 32 || ((fmt >>> 16 & 255) != 2 && (fmt >>> 16 & 255) != 3))
            throw new IOException("不支持的帧缓冲：" + w + "x" + h + " stride=" + pitch + " format=" + Integer.toHexString(fmt));
    }

    private ByteBuffer map(FileDescriptor fd, int offset, int size) throws IOException {
        if (fd == null || offset < 0) throw new IOException("帧缓冲缺失");
        try {
            var stat = Os.fstat(fd);
            if ((long)offset + size > stat.st_size) throw new IOException("共享帧缓冲过短");
            String key = stat.st_dev + ":" + stat.st_ino + ":" + offset + ":" + size;
            var mapped = buffers.get(key);
            if (mapped == null) {
                try (var stream = new ParcelFileDescriptor.AutoCloseInputStream(ParcelFileDescriptor.dup(fd))) {
                    mapped = stream.getChannel().map(FileChannel.MapMode.READ_ONLY, offset, size);
                }
                buffers.put(key, mapped);
                if (buffers.size() > 4) buffers.remove(buffers.keySet().iterator().next());
            }
            return mapped;
        } catch (ErrnoException e) { throw new IOException(e); }
    }

    @Override public synchronized void call(String method, ByteBuffer b, FileDescriptor fd) throws IOException {
        switch (method) {
            case "ScanoutMap", "Scanout" -> {
                boolean mapped = method.equals("ScanoutMap");
                if (b.remaining() < (mapped ? 24 : 20)) throw new IOException("帧头不完整");
                if (mapped && b.getInt() != 0) throw new IOException("共享句柄无效");
                int offset = mapped ? b.getInt() : 0;
                int w = b.getInt(), h = b.getInt(), pitch = b.getInt(), fmt = b.getInt();
                check(w, h, pitch, fmt);
                int size = pitch * h;
                if (mapped) pixels = map(fd, offset, size);
                else {
                    if (b.getInt() != size || b.remaining() < size) throw new IOException("帧数据不完整");
                    if (shared || pixels == null || pixels.capacity() != size) pixels = ByteBuffer.allocateDirect(size);
                    pixels.clear().put(b.array(), b.position(), size).flip();
                }
                if (width != w || height != h || shared != mapped)
                    Log.i("SailfishVm", method + " " + w + "x" + h + " format=" + Integer.toHexString(fmt));
                width = w; height = h; stride = pitch; format = fmt; shared = mapped;
                damage.reset(w, h);
            }
            case "Update" -> {
                if (b.remaining() < 28 || shared || pixels == null) throw new IOException("无效的局部更新");
                int x = b.getInt(), y = b.getInt(), w = b.getInt(), h = b.getInt(), pitch = b.getInt(), fmt = b.getInt();
                check(w, h, pitch, fmt);
                if (fmt != format || b.getInt() < h * pitch || b.remaining() < h * pitch)
                    throw new IOException("局部更新越界");
                damage.include(x, y, w, h, width, height);
                for (int i = 0; i < h; i++) pixels.position((y + i) * stride + x * 4).put(b.array(), b.position() + i * pitch, w * 4);
                pixels.rewind();
            }
            case "UpdateMap" -> {
                if (!shared || pixels == null) return;
                if (b.remaining() < 16) throw new IOException("共享帧更新区域不完整");
                damage.include(b.getInt(), b.getInt(), b.getInt(), b.getInt(), width, height);
            }
            case "Disable" -> pixels = null;
            default -> { return; }
        }
        if (screen != null) screen.frameAvailable();
    }

    synchronized GpuFrames.Fence hardware(LocalSocket socket, int index, HardwareBuffer frame) {
        var previous = fence;
        fence = null;
        transport = socket;
        slot = index;
        hardware = frame;
        if (screen != null) screen.frameAvailable();
        return previous;
    }

    synchronized void draw(GuestScreen target) {
        if (screen != target) return;
        if (hardware != null) {
            // Surface recreation can request a second draw of the same slot.
            var previous = fence;
            fence = null;
            if ((previous != null && !previous.await()) || !target.sample(slot, hardware)) {
                Log.w("SailfishVm", "GPU 同步或纹理导入失败，回退到 Display1");
                try { transport.shutdownInput(); transport.shutdownOutput(); } catch (IOException ignored) {}
                hardware = null;
                return;
            }
            if (!synchronous) {
                var next = new GpuFrames.Fence();
                if (next.valid()) {
                    fence = next;
                    GLES30.glFlush();
                    if (!reported) Log.i("SailfishVm", "SFOS_AHB_RELEASE=egl-fence");
                    reported = true;
                } else {
                    synchronous = true;
                    Log.w("SailfishVm", "SFOS_AHB_RELEASE=glFinish");
                }
            }
            if (synchronous) GLES30.glFinish();
        } else if (pixels != null) {
            target.blit(pixels, width, height, stride, (format >>> 16 & 255) == 2, damage);
            damage.reset(0, 0);
        }
    }
}
