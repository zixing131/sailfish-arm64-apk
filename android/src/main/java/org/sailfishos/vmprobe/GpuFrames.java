package org.sailfishos.vmprobe;

import android.hardware.HardwareBuffer;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.opengl.EGL14;
import android.opengl.EGL15;
import android.opengl.EGLDisplay;
import android.opengl.EGLSync;
import android.os.ParcelFileDescriptor;
import android.util.Log;

import java.io.File;
import java.io.IOException;

final class GpuFrames {
    static final int SLOTS = 3;
    private static final int NEW_HANDLE = 16;
    private static native HardwareBuffer receive(int fd);
    static native boolean bind(HardwareBuffer buffer);

    // The next slot may be drawn while the socket thread waits to release the previous one.
    static final class Fence {
        private static final long[] ATTRIBUTES = {EGL14.EGL_NONE};
        private final EGLDisplay display = EGL14.eglGetCurrentDisplay();
        private final EGLSync sync = EGL15.eglCreateSync(display, EGL15.EGL_SYNC_FENCE, ATTRIBUTES, 0);

        boolean valid() { return sync != null && !sync.equals(EGL15.EGL_NO_SYNC); }

        void destroy() { EGL15.eglDestroySync(display, sync); }

        boolean await() {
            try {
                return EGL15.eglClientWaitSync(display, sync, 0, 500_000_000L) == EGL15.EGL_CONDITION_SATISFIED;
            } finally {
                destroy();
            }
        }
    }

    static void listen(File path, Process process, GuestDisplay display) {
        HardwareBuffer[] buffers = new HardwareBuffer[SLOTS];
        try (var socket = new LocalSocket(LocalSocket.SOCKET_SEQPACKET)) {
            System.loadLibrary("sfos_gpu");
            // QEMU creates gpu.sock on the first VirGL scanout, not at process startup.
            for (int delay = 100; process.isAlive() && !path.exists(); delay = Math.min(1000, delay + 100)) {
                Thread.sleep(delay);
            }
            if (!process.isAlive()) return;
            socket.connect(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            try (var fd = ParcelFileDescriptor.dup(socket.getFileDescriptor())) {
                var in = socket.getInputStream();
                var out = socket.getOutputStream();
                int current = -1;
                for (int msg; (msg = in.read()) != -1;) {
                    int slot = msg & ~NEW_HANDLE;
                    if (slot >= SLOTS || slot == current) throw new IOException("无效的硬件缓冲槽");
                    if ((msg & NEW_HANDLE) != 0) {
                        if (buffers[slot] != null) buffers[slot].close();
                        var b = buffers[slot] = receive(fd.getFd());
                        if (b == null || b.getFormat() != HardwareBuffer.RGBA_8888 || b.getLayers() != 1
                                || b.getWidth() > 4096 || b.getHeight() > 4096 || (long)b.getWidth() * b.getHeight() > 8388608)
                            throw new IOException("无法接收 Android 硬件缓冲");
                        continue;
                    }
                    if (buffers[slot] == null) throw new IOException("缺少硬件缓冲句柄");
                    Fence previous = display.hardware(socket, slot, buffers[slot]);
                    if (previous != null && !previous.await()) throw new IOException("GPU 缓冲释放等待失败");
                    if (current >= 0) out.write(current);
                    current = slot;
                }
            }
        } catch (IOException | InterruptedException | RuntimeException | UnsatisfiedLinkError e) {
            if (process.isAlive()) Log.w("SailfishVm", "共享 GPU 缓冲不可用，回退到 Display1", e);
        } finally {
            Fence last = display.hardware(null, -1, null);
            try { if (last != null) last.await(); }
            finally { for (var b : buffers) if (b != null) b.close(); }
        }
    }
}
