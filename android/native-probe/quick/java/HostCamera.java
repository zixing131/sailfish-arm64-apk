package org.sailfishos.nativequick;

import android.Manifest;
import android.content.pm.PackageManager;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.media.Image;
import android.media.ImageReader;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.Size;

import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.time.LocalDateTime;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.Semaphore;
import java.util.concurrent.TimeUnit;

/** Camera2 remains on Android. The Qt client pulls one I420 preview or one still at a time. */
final class HostCamera implements AutoCloseable {
    private static final class Lens {
        String id;
        int face, rotation;
        Size preview, photo;
    }

    private final QuickActivity activity;
    private final CameraManager manager;
    private final List<Lens> lenses = new ArrayList<>();
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final Path pid;
    private final boolean metadataOnly;
    private volatile Stream current;
    private volatile boolean closing;

    HostCamera(QuickActivity activity, File work) throws IOException {
        this.activity = activity;
        manager = activity.getSystemService(CameraManager.class);
        pid = work.toPath().resolve("camera.pid");
        metadataOnly = QuickActivity.deviceChecks || new File(work, "cameracheck").isFile();
        try {
            for (String id : manager.getCameraIdList()) {
                if (lenses.size() == 16) break;
                var c = manager.getCameraCharacteristics(id);
                var map = c.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
                Integer face = c.get(CameraCharacteristics.LENS_FACING);
                Integer rotation = c.get(CameraCharacteristics.SENSOR_ORIENTATION);
                if (map == null || face == null || rotation == null || rotation < 0 || rotation >= 360 || rotation % 90 != 0) continue;
                var lens = new Lens();
                lens.id = id;
                lens.face = face == CameraCharacteristics.LENS_FACING_BACK ? 1 : face == CameraCharacteristics.LENS_FACING_FRONT ? 2 : 0;
                lens.rotation = rotation;
                lens.preview = size(map.getOutputSizes(ImageFormat.YUV_420_888), 640 * 480);
                lens.photo = size(map.getOutputSizes(ImageFormat.JPEG), 13_000_000);
                if (lens.face != 0 && lens.preview != null && lens.photo != null) lenses.add(lens);
            }
        } catch (CameraAccessException e) { throw new IOException(e); }
        lenses.sort((a, b) -> Integer.compare(a.face, b.face));
        try (var out = new DataOutputStream(Files.newOutputStream(work.toPath().resolve("cameras")))) {
            out.writeByte(lenses.size());
            for (Lens lens : lenses) {
                out.writeByte(lens.face);
                out.writeShort(lens.rotation);
                out.writeShort(lens.preview.getWidth());
                out.writeShort(lens.preview.getHeight());
                out.writeShort(lens.photo.getWidth());
                out.writeShort(lens.photo.getHeight());
            }
        }
        try {
            bound.bind(new LocalSocketAddress(new File(work, "camera").getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) { bound.close(); throw e; }
        new Thread(this::serve, "SailfishCamera").start();
    }

    private static Size size(Size[] options, int budget) {
        Size best = null;
        int pixels = 0;
        if (options != null) for (Size size : options) {
            int w = size.getWidth(), h = size.getHeight();
            if (w > 0 && h > 0 && w <= 65535 && h <= 65535 && ((w | h) & 1) == 0 && (long)w * h <= budget && w * h > pixels) {
                pixels = w * h;
                best = size;
            }
        }
        return best;
    }

    int count() { return lenses.size(); }

    private void serve() {
        while (!closing) {
            try (var socket = server.accept()) {
                socket.setSoTimeout(6000);
                var peer = socket.getPeerCredentials();
                if (peer.getUid() != android.os.Process.myUid() || Files.size(pid) > 10
                        || !Integer.toString(peer.getPid()).equals(new String(Files.readAllBytes(pid), StandardCharsets.US_ASCII))) continue;
                int index = socket.getInputStream().read();
                if (index < 0 || index >= lenses.size() || closing) continue;
                if (metadataOnly) {
                    Log.i(QuickActivity.TAG, "SFOS_CAMERA_TEST_BLOCKED index=" + index);
                    continue;
                }
                if (!activity.cameraForeground()) continue;
                if (activity.checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
                    activity.askCameraPermission();
                    continue;
                }
                Stream stream = current = new Stream(socket);
                try { stream.run(lenses.get(index)); }
                finally { stream.stop(); current = null; }
            } catch (Exception e) {
                if (!closing && activity.cameraForeground()) Log.w(QuickActivity.TAG, "相机会话已中断", e);
            }
        }
    }

    private final class Stream {
        final LocalSocket socket;
        final CompletableFuture<CameraDevice> opened = new CompletableFuture<>();
        final CompletableFuture<CameraCaptureSession> configured = new CompletableFuture<>();
        final Semaphore frames = new Semaphore(0), photos = new Semaphore(0);
        volatile boolean stopped;

        Stream(LocalSocket socket) { this.socket = socket; }

        void stop() {
            if (stopped) return;
            stopped = true;
            // Close a device delivered concurrently with a timeout, even before try-with-resources owns it.
            if (!opened.cancel(false)) opened.thenAccept(CameraDevice::close);
            configured.cancel(false);
            frames.release();
            photos.release();
            try { socket.shutdownInput(); } catch (IOException ignored) { }
            try { socket.shutdownOutput(); } catch (IOException ignored) { }
        }

        boolean active() { return !stopped && !closing && activity.cameraForeground(); }

        void run(Lens lens) throws Exception {
            if (!active()) return;
            var executor = activity.getMainExecutor();
            manager.openCamera(lens.id, executor, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice device) {
                    if (!opened.complete(device)) device.close();
                }
                @Override public void onDisconnected(CameraDevice device) { device.close(); stop(); }
                @Override public void onError(CameraDevice device, int error) { device.close(); stop(); }
            });
            int w = lens.preview.getWidth(), h = lens.preview.getHeight();
            try (var device = opened.get(5, TimeUnit.SECONDS);
                 var preview = ImageReader.newInstance(w, h, ImageFormat.YUV_420_888, 3);
                 var photo = ImageReader.newInstance(lens.photo.getWidth(), lens.photo.getHeight(), ImageFormat.JPEG, 2)) {
                if (!active()) return;
                var handler = new Handler(Looper.getMainLooper());
                preview.setOnImageAvailableListener(r -> { if (frames.availablePermits() == 0) frames.release(); }, handler);
                photo.setOnImageAvailableListener(r -> photos.release(), handler);
                var outputs = List.of(new OutputConfiguration(preview.getSurface()), new OutputConfiguration(photo.getSurface()));
                device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs, executor,
                    new CameraCaptureSession.StateCallback() {
                        @Override public void onConfigured(CameraCaptureSession session) {
                            if (!configured.complete(session)) session.close();
                        }
                        @Override public void onConfigureFailed(CameraCaptureSession session) { session.close(); stop(); }
                    }));
                try (var session = configured.get(5, TimeUnit.SECONDS)) {
                    if (!active()) return;
                    var repeating = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                    repeating.addTarget(preview.getSurface());
                    session.setRepeatingRequest(repeating.build(), null, null);
                    var out = new DataOutputStream(socket.getOutputStream());
                    byte[] yuv = new byte[w * h * 3 / 2];
                    while (active()) {
                        int command = socket.getInputStream().read();
                        if (!active()) break;
                        if (command == 0) {
                            try (var image = next(preview, frames)) {
                                if (image == null || !active()) break;
                                int offset = 0;
                                for (int i = 0; i < 3; i++) {
                                    var plane = image.getPlanes()[i];
                                    int width = i == 0 ? w : w / 2, height = i == 0 ? h : h / 2;
                                    Yuv420.plane(plane.getBuffer(), plane.getRowStride(), plane.getPixelStride(), width, height, yuv, offset);
                                    offset += width * height;
                                }
                            }
                            if (!active()) break;
                            out.writeInt(yuv.length);
                            out.write(yuv);
                        } else if (command == 1) {
                            var still = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
                            still.addTarget(photo.getSurface());
                            still.set(CaptureRequest.JPEG_ORIENTATION, lens.rotation);
                            if (!active()) break;
                            session.capture(still.build(), null, null);
                            try (var image = next(photo, photos)) {
                                if (image == null || !active()) break;
                                byte[] file = save(activity.getFilesDir().toPath(), image.getPlanes()[0].getBuffer())
                                        .getBytes(StandardCharsets.US_ASCII);
                                out.writeInt(file.length);
                                out.write(file);
                            }
                        } else break;
                    }
                }
            }
        }

        Image next(ImageReader reader, Semaphore ready) throws InterruptedException {
            while (active() && ready.tryAcquire(5, TimeUnit.SECONDS)) {
                Image image = reader.acquireLatestImage();
                if (image != null) return image;
            }
            return null;
        }
    }

    static String save(Path home, java.nio.ByteBuffer data) throws IOException {
        if (data.remaining() < 4 || data.get(data.position()) != (byte)0xff || data.get(data.position() + 1) != (byte)0xd8)
            throw new IOException("Invalid JPEG");
        var root = home.toRealPath();
        var dir = Files.createDirectories(root.resolve("Pictures/Camera")).toRealPath();
        if (!dir.equals(root.resolve("Pictures/Camera"))) throw new IOException("Unexpected photo directory");
        String name = LocalDateTime.now().format(DateTimeFormatter.ofPattern("yyyyMMdd_HHmmss_SSS'.jpg'", Locale.ROOT));
        var temp = Files.createTempFile(dir, ".capture-", ".tmp");
        try {
            try (var file = FileChannel.open(temp, StandardOpenOption.WRITE)) {
                while (data.hasRemaining()) file.write(data);
                file.force(true);
            }
            Files.move(temp, dir.resolve(name));
            return name;
        } finally { Files.deleteIfExists(temp); }
    }

    void pause() {
        var stream = current;
        if (stream != null) stream.stop();
    }

    @Override public void close() {
        closing = true;
        pause();
        try { android.system.Os.shutdown(bound.getFileDescriptor(), android.system.OsConstants.SHUT_RDWR); }
        catch (android.system.ErrnoException ignored) { }
        try { server.close(); } catch (IOException ignored) { }
        try { bound.close(); } catch (IOException ignored) { }
    }
}
