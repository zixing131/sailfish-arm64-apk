package org.sailfishos.nativequick;

import android.Manifest;
import android.content.pm.PackageManager;
import android.graphics.ImageDecoder;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.MeteringRectangle;
import android.graphics.Rect;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaRecorder;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.Size;
import android.view.Surface;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileAlreadyExistsException;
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

/** Private Camera2 channel: preview (0), JPEG (1), record (2), stop (3), silent record (4), focus (5), unlock (6), torch on (7), torch off (8). */
final class HostCamera implements AutoCloseable {
    private static final int PHOTO_PIXELS = 13_000_000;
    private static final DateTimeFormatter CAPTURE_TIME = DateTimeFormatter.ofPattern("yyyyMMdd_HHmmss_SSS", Locale.ROOT);

    private static final class Lens {
        String id;
        int face, rotation;
        Size preview, photo, video;
        Rect sensor;
        boolean autoFocus, continuous, flash;
    }

    private final QuickActivity activity;
    private final CameraManager manager;
    private final List<Lens> lenses = new ArrayList<>();
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final java.util.concurrent.ExecutorService worker =
            java.util.concurrent.Executors.newSingleThreadExecutor(r -> new Thread(r, "SailfishCameraStream"));
    private final boolean metadataOnly;
    private volatile Stream current;
    private volatile boolean closing;

    HostCamera(QuickActivity activity, File work) throws IOException {
        this.activity = activity;
        manager = activity.getSystemService(CameraManager.class);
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
                lens.photo = size(map.getOutputSizes(ImageFormat.JPEG), PHOTO_PIXELS);
                lens.flash = Boolean.TRUE.equals(c.get(CameraCharacteristics.FLASH_INFO_AVAILABLE));
                int[] modes = c.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
                if (modes != null) for (int mode : modes) {
                    if (mode == CaptureRequest.CONTROL_AF_MODE_AUTO) lens.autoFocus = true;
                    if (mode == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE) lens.continuous = true;
                }
                Integer regions = c.get(CameraCharacteristics.CONTROL_MAX_REGIONS_AF);
                if (lens.autoFocus && regions != null && regions > 0) {
                    Rect area = c.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
                    if (area != null && !area.isEmpty()) lens.sensor = area;
                }
                try {
                    lens.video = VideoClip.supportedSize(map.getOutputSizes(MediaRecorder.class));
                    if (lens.video != null && map.getOutputMinFrameDuration(MediaRecorder.class, lens.video) > 34_000_000)
                        lens.video = null;
                } catch (RuntimeException e) { lens.video = null; } // Keep still capture on devices without a usable video encoder.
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
                out.writeShort(lens.video == null ? 0 : lens.video.getWidth());
                out.writeShort(lens.video == null ? 0 : lens.video.getHeight());
                out.writeByte((lens.autoFocus ? 1 : 0) | (lens.sensor != null ? 2 : 0) | (lens.continuous ? 4 : 0));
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
    int regionCount() {
        int count = 0;
        for (var lens : lenses) if (lens.sensor != null) count++;
        return count;
    }
    int videoCount() {
        int count = 0;
        for (var lens : lenses) if (lens.video != null) count++;
        return count;
    }

    private void serve() {
        while (!closing) {
            LocalSocket socket = null;
            boolean handedOff = false;
            try {
                socket = server.accept();
                socket.setSoTimeout(6000);
                var peer = socket.getPeerCredentials();
                if (peer.getUid() != android.os.Process.myUid()) continue;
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
                Log.i(QuickActivity.TAG, "SFOS_CAMERA_OPEN pid=" + peer.getPid() + " index=" + index);
                Stream prev = current;
                if (prev != null) prev.stop();
                final LocalSocket clientSocket = socket;
                final Lens lens = lenses.get(index);
                final Stream stream = new Stream(clientSocket);
                current = stream;
                handedOff = true;
                worker.execute(() -> {
                    try (LocalSocket s = clientSocket) {
                        if (current == stream && !closing) stream.run(lens);
                    } catch (Exception e) {
                        if (!closing && !stream.stopped && activity.cameraForeground())
                            Log.w(QuickActivity.TAG, "相机会话已中断: " + e.getClass().getSimpleName());
                    } finally {
                        stream.stop();
                        if (current == stream) current = null;
                    }
                });
            } catch (Exception e) {
                if (!closing && activity.cameraForeground()) Log.w(QuickActivity.TAG, "相机会话已中断: " + e.getClass().getSimpleName());
            } finally {
                if (socket != null && !handedOff) {
                    try { socket.close(); } catch (IOException ignored) {}
                }
            }
        }
    }

    static void reply(DataOutputStream out, String text) throws IOException {
        byte[] bytes = text.getBytes(StandardCharsets.US_ASCII);
        out.writeInt(bytes.length);
        out.write(bytes);
    }

    static Path finishRecording(DataOutputStream out, VideoClip clip) throws IOException {
        Path file = clip.finish();
        reply(out, file.getFileName() + " " + clip.durationMs);
        return file;
    }

    private final class Stream {
        final LocalSocket socket;
        final CompletableFuture<CameraDevice> opened = new CompletableFuture<>();
        volatile CompletableFuture<CameraCaptureSession> configuring;
        final Semaphore frames = new Semaphore(0), photos = new Semaphore(0);
        volatile boolean stopped;

        Stream(LocalSocket socket) { this.socket = socket; }

        void stop() {
            if (stopped) return;
            stopped = true;
            // Close a device delivered concurrently with a timeout, even before try-with-resources owns it.
            if (!opened.cancel(false)) opened.thenAccept(CameraDevice::close);
            var pending = configuring;
            if (pending != null) pending.cancel(false);
            frames.release();
            photos.release();
            try { socket.shutdownInput(); } catch (IOException ignored) { }
            try { socket.shutdownOutput(); } catch (IOException ignored) { }
        }

        boolean active() { return !stopped && !closing && activity.cameraForeground(); }

        CameraCaptureSession configure(CameraDevice device, Surface preview, Surface target) throws Exception {
            var pending = configuring = new CompletableFuture<CameraCaptureSession>();
            var outputs = List.of(new OutputConfiguration(preview), new OutputConfiguration(target));
            try {
                device.createCaptureSession(new SessionConfiguration(SessionConfiguration.SESSION_REGULAR, outputs,
                        activity.getMainExecutor(), new CameraCaptureSession.StateCallback() {
                    @Override public void onConfigured(CameraCaptureSession session) {
                        if (!active() || !pending.complete(session)) session.close();
                    }
                    @Override public void onConfigureFailed(CameraCaptureSession session) {
                        session.close();
                        pending.completeExceptionally(new IOException("Unsupported camera stream combination"));
                    }
                }));
                return pending.get(5, TimeUnit.SECONDS);
            } finally {
                pending.cancel(false);
                configuring = null;
            }
        }

        // Each trigger gets its own callback so late results cannot complete a newer request.
        final class Focus extends CameraCaptureSession.CaptureCallback {
            volatile int status = 1;
            MeteringRectangle[] region;
            @Override public void onCaptureCompleted(CameraCaptureSession session, CaptureRequest request, TotalCaptureResult result) {
                Integer state = result.get(CaptureResult.CONTROL_AF_STATE);
                if (state == null || status != 1) return;
                if (state == CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED) status = 2;
                if (state == CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED) status = 3;
            }

            void apply(CaptureRequest.Builder builder) {
                builder.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_AUTO);
                if (region != null) builder.set(CaptureRequest.CONTROL_AF_REGIONS, region);
            }
        }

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
                var out = new DataOutputStream(socket.getOutputStream());
                var input = new DataInputStream(socket.getInputStream());
                byte[] yuv = new byte[w * h * 3 / 2];
                var home = activity.getFilesDir().toPath();
                VideoClip clip = null;
                try {
                    while (active()) {
                        // Keep two streams: some devices cannot combine a JPEG, encoder and preview at once.
                        Surface target = clip == null ? photo.getSurface() : clip.surface();
                        try (var session = configure(device, preview.getSurface(), target)) {
                            if (!active()) return;
                            var repeating = device.createCaptureRequest(clip == null ? CameraDevice.TEMPLATE_PREVIEW : CameraDevice.TEMPLATE_RECORD);
                            repeating.addTarget(preview.getSurface());
                            if (clip != null) repeating.addTarget(target);
                            if (clip == null && lens.continuous)
                                repeating.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
                            boolean torchOn = false;
                            var normal = repeating.build();
                            Focus focus = null;
                            session.setRepeatingRequest(normal, null, null);
                            if (clip != null) {
                                if (!active()) return;
                                clip.start(this::stop);
                                reply(out, "recording");
                            }
                            while (active()) {
                                int command = input.read();
                                if (!active()) return;
                                if (command == 0) {
                                    if (!sendPreview(preview, yuv, out, focus)) return;
                                    if (clip != null) clip.checkMicrophone();
                                } else if ((command == 7 || command == 8) && clip == null) {
                                    torchOn = (command == 7) && lens.flash;
                                    if (lens.flash) {
                                        repeating.set(CaptureRequest.FLASH_MODE,
                                                torchOn ? CaptureRequest.FLASH_MODE_TORCH : CaptureRequest.FLASH_MODE_OFF);
                                        if (focus != null) {
                                            focus.apply(repeating);
                                            repeating.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
                                            session.setRepeatingRequest(repeating.build(), focus, handler);
                                        } else {
                                            normal = repeating.build();
                                            session.setRepeatingRequest(normal, null, null);
                                        }
                                    }
                                    reply(out, torchOn ? "torch" : "off");
                                } else if ((command == 5 || command == 6) && clip == null && lens.autoFocus) {
                                    if (focus != null) {
                                        repeating.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_CANCEL);
                                        session.capture(repeating.build(), null, null);
                                        focus = null;
                                    }
                                    if (command == 6) {
                                        session.setRepeatingRequest(normal, null, null);
                                        reply(out, "reset");
                                        continue;
                                    }
                                    int custom = input.readUnsignedByte(), x = input.readUnsignedShort(), y = input.readUnsignedShort();
                                    if (!active() || custom > 1 || (custom == 1 && lens.sensor == null)) return;
                                    focus = new Focus();
                                    repeating = device.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
                                    repeating.addTarget(preview.getSurface());
                                    if (lens.flash && torchOn)
                                        repeating.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_TORCH);
                                    if (custom == 1) {
                                        Rect crop = normal.get(CaptureRequest.SCALER_CROP_REGION);
                                        if (crop == null || crop.isEmpty() || !lens.sensor.contains(crop)) crop = lens.sensor;
                                        int[] box = FocusRegion.map(crop.left, crop.top, crop.width(), crop.height(), w, h, x, y);
                                        focus.region = new MeteringRectangle[]{new MeteringRectangle(box[0], box[1], box[2], box[2], 1000)};
                                    }
                                    focus.apply(repeating);
                                    repeating.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_START);
                                    session.capture(repeating.build(), focus, handler);
                                    repeating.set(CaptureRequest.CONTROL_AF_TRIGGER, CaptureRequest.CONTROL_AF_TRIGGER_IDLE);
                                    session.setRepeatingRequest(repeating.build(), focus, handler);
                                    reply(out, "searching");
                                } else if (command == 1 && clip == null) {
                                    var still = device.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
                                    still.addTarget(photo.getSurface());
                                    still.set(CaptureRequest.JPEG_ORIENTATION, lens.rotation);
                                    if (focus != null) focus.apply(still);
                                    if (!active()) return;
                                    session.capture(still.build(), null, null);
                                    try (var image = next(photo, photos)) {
                                        if (image == null || !active()) return;
                                        reply(out, save(home, image.getPlanes()[0].getBuffer()));
                                    }
                                } else if ((command == 2 || command == 4) && clip == null && lens.video != null) {
                                    if (!activity.allowRecording(command == 2)) {
                                        reply(out, "denied");
                                        continue;
                                    }
                                    if (!active()) return;
                                    clip = new VideoClip(activity, home, lens.video, lens.rotation, command == 2);
                                    break;
                                } else if (command == 3 && clip != null) {
                                    session.stopRepeating();
                                    finishRecording(out, clip);
                                    clip = null;
                                    break;
                                } else return;
                            }
                        }
                    }
                } finally { if (clip != null) clip.close(); }
            }
        }

        boolean sendPreview(ImageReader preview, byte[] yuv, DataOutputStream out, Focus focus) throws IOException, InterruptedException {
            try (var image = next(preview, frames)) {
                if (image == null || !active()) return false;
                int offset = 0;
                var planes = image.getPlanes();
                for (int i = 0; i < 3; i++) {
                    var plane = planes[i];
                    int width = preview.getWidth() >> (i == 0 ? 0 : 1);
                    int height = preview.getHeight() >> (i == 0 ? 0 : 1);
                    Yuv420.plane(plane.getBuffer(), plane.getRowStride(), plane.getPixelStride(), width, height, yuv, offset);
                    offset += width * height;
                }
            }
            if (!active()) return false;
            out.writeInt(yuv.length | (focus == null ? 0 : focus.status << 24));
            out.write(yuv);
            return true;
        }

        Image next(ImageReader reader, Semaphore ready) throws InterruptedException {
            while (active() && ready.tryAcquire(5, TimeUnit.SECONDS)) {
                Image image = reader.acquireLatestImage();
                if (image != null) return image;
            }
            return null;
        }
    }

    static void discard(Path temp, Throwable failure) {
        try { Files.deleteIfExists(temp); }
        catch (IOException | RuntimeException cleanup) { failure.addSuppressed(cleanup); }
    }

    // Only called for complete captures. If renaming fails, keep the private temporary file for recovery.
    static Path publish(Path temp, String extension, LocalDateTime time) throws IOException {
        // Qt only accepts millisecond timestamps. Never replace an earlier capture on a clock collision.
        for (int i = 0; i < 1000; i++) {
            var name = CAPTURE_TIME.format(time.plusNanos(i * 1_000_000L)) + extension;
            try { return Files.move(temp, temp.resolveSibling(name)); }
            catch (FileAlreadyExistsException collision) { /* Try the next millisecond. */ }
        }
        throw new IOException("No free capture name");
    }

    static String save(Path home, ByteBuffer data) throws IOException {
        var jpeg = data.slice();
        int n = jpeg.remaining();
        if (n < 6 || jpeg.getShort(0) != (short)0xffd8 || jpeg.get(2) != (byte)0xff || jpeg.getShort(n - 2) != (short)0xffd9)
            throw new IOException("Invalid JPEG");
        // ImageDecoder rejects partial images by default. Sample the whole frame without allocating a full-size bitmap.
        ImageDecoder.decodeBitmap(ImageDecoder.createSource(jpeg.duplicate()), (decoder, info, source) -> {
            var size = info.getSize();
            if ((long)size.getWidth() * size.getHeight() > PHOTO_PIXELS) throw new IllegalArgumentException("Oversized JPEG");
            decoder.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE);
            decoder.setTargetSampleSize(8);
        }).recycle();
        var root = home.toRealPath();
        var dir = Files.createDirectories(root.resolve("Pictures/Camera")).toRealPath();
        if (!dir.equals(root.resolve("Pictures/Camera"))) throw new IOException("Unexpected photo directory");
        var temp = Files.createTempFile(dir, ".capture-", ".tmp");
        try (var file = FileChannel.open(temp, StandardOpenOption.WRITE)) {
            while (jpeg.hasRemaining()) file.write(jpeg);
            file.force(true);
        } catch (IOException | RuntimeException e) {
            discard(temp, e);
            throw e;
        }
        return publish(temp, ".jpg", LocalDateTime.now()).getFileName().toString();
    }

    void pause() {
        var stream = current;
        if (stream != null) stream.stop();
    }

    @Override public void close() {
        closing = true;
        pause();
        worker.shutdownNow();
        try { android.system.Os.shutdown(bound.getFileDescriptor(), android.system.OsConstants.SHUT_RDWR); }
        catch (android.system.ErrnoException ignored) { }
        try { server.close(); } catch (IOException ignored) { }
        try { bound.close(); } catch (IOException ignored) { }
    }
}
