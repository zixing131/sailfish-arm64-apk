package org.sailfishos.nativequick;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.media.AudioDeviceInfo;
import android.media.MediaExtractor;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.ConnectivityManager;
import android.net.NetworkCapabilities;
import android.os.BatteryManager;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Size;
import android.view.InputDevice;
import android.view.MotionEvent;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;

/** Opt-in instrumentation. Only dispatches touch to our own Activity; the test AudioTrack is muted. */
public final class SessionChecks extends DesktopChecks {
    public static final class PauseCover extends Activity { }

    private long videoDurationMs;
    private byte[] testPhoto;
    private int firstTag, lastTag, encodedFrames, seenTag;
    private final boolean[] encodedTags = new boolean[256];
    private final ArrayList<Long> frameTimes = new ArrayList<>();

    private void event(long start, int action, int... points) {
        runOnMainSync(() -> {
            int count = points.length / 2;
            var ids = new MotionEvent.PointerProperties[count];
            var coords = new MotionEvent.PointerCoords[count];
            var view = activity.getWindow().getDecorView();
            for (int i = 0; i < count; i++) {
                ids[i] = new MotionEvent.PointerProperties();
                ids[i].id = count == 1 && action != MotionEvent.ACTION_DOWN ? 5 : i == 0 ? 17 : 5;
                ids[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
                coords[i] = new MotionEvent.PointerCoords();
                coords[i].x = view.getWidth() * points[i * 2] / 100f;
                coords[i].y = view.getHeight() * points[i * 2 + 1] / 100f;
                coords[i].pressure = 1;
                coords[i].size = .1f;
            }
            var e = MotionEvent.obtain(start, SystemClock.uptimeMillis(), action, count, ids, coords,
                0, 0, 1, 1, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0);
            try { if (!view.dispatchTouchEvent(e)) throw new AssertionError("unhandled touch"); }
            finally { e.recycle(); }
        });
        SystemClock.sleep(75);
    }

    private String runChild(String program, byte[] input, String... options) throws Exception {
        var session = activity.checkRuntime;
        var cmd = new ArrayList<>(session.command());
        cmd.set(2, new File(session.directory(), program).getPath());
        if (program.equals("contactscheck"))
            cmd.addAll(2, java.util.List.of("--preload", new File(session.directory(), "libsfoscontacts.so").getPath()));
        cmd.addAll(java.util.List.of(options));
        var builder = new ProcessBuilder(cmd).directory(session.directory()).redirectErrorStream(true);
        builder.environment().clear();
        builder.environment().putAll(session.environment());
        if (program.equals("cameracheck")) {
            builder.directory(new File(session.directory(), "gallery-test"));
            builder.environment().put("HOME", builder.directory().getPath());
        }
        if (program.equals("gallerycheck") || program.equals("contactscheck")) {
            String folder = program.equals("gallerycheck") ? "gallery-test" : "contacts-test";
            var root = new File(session.directory(), folder).getPath();
            for (String name : new String[]{"HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"})
                builder.environment().put(name, root);
            builder.environment().put("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + new File(session.directory(), "user-bus"));
            builder.environment().put("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=" + new File(session.directory(), "device-bus"));
        }
        var process = builder.start();
        try {
            try (var stdin = process.getOutputStream()) { if (input != null) stdin.write(input); }
            if (!process.waitFor(28, TimeUnit.SECONDS)) throw new IOException(program + " timeout");
            var bytes = new byte[2048];
            int n = process.getInputStream().read(bytes);
            var result = new String(bytes, 0, Math.max(0, n), StandardCharsets.UTF_8);
            if (process.exitValue() != 0) throw new IOException(program + " exit=" + process.exitValue() + " " + result);
            return result;
        } finally { if (process.isAlive()) process.destroyForcibly(); }
    }

    private void waitForAudio(NativeAudio audio, boolean paused) {
        for (int i = 0; i < 80 && audio.paused != paused; i++) SystemClock.sleep(50);
        if (audio.paused != paused) throw new AssertionError("audio pause state did not reach " + paused);
    }

    private int qtAudio(NativeAudio audio, byte[] pcm, int expected) throws Exception {
        int before = audio.playedFrames, signal = audio.signalFrames;
        if (!runChild("audiocheck", pcm).contains("SFOS_QT_AUDIO=24000")) throw new AssertionError("Qt AudioOutput");
        SystemClock.sleep(350);
        if (audio.signalFrames - signal != expected)
            throw new AssertionError("non-silent frames reaching pipe: " + (audio.signalFrames - signal) + "/" + expected);
        return audio.playedFrames - before;
    }

    private void checkPhotoStorage() throws IOException {
        var root = Files.createDirectory(activity.checkRuntime.directory().toPath().resolve("gallery-test"));
        var pixels = Bitmap.createBitmap(8, 6, Bitmap.Config.ARGB_8888);
        pixels.eraseColor(0xff00ff00);
        var bytes = new ByteArrayOutputStream();
        if (!pixels.compress(Bitmap.CompressFormat.JPEG, 95, bytes)) throw new AssertionError("JPEG encode");
        testPhoto = bytes.toByteArray();
        String name = HostCamera.save(root, ByteBuffer.wrap(testPhoto));
        if (!name.matches("[0-9]{8}_[0-9]{6}_[0-9]{3}[.]jpg")) throw new AssertionError("unexpected JPEG name");
        var directory = root.resolve("Pictures/Camera");
        var saved = BitmapFactory.decodeFile(directory.resolve(name).toString());
        // The model must ignore non-camera names, incomplete files and links, even to a valid fixture.
        Files.copy(directory.resolve(name), directory.resolve("unrelated.jpg"));
        Files.write(directory.resolve("20000101_000000_000.jpg"), new byte[]{1, 2, 3});
        Files.createSymbolicLink(directory.resolve("20000101_000000_001.jpg"), directory.resolve(name));
        if (saved == null || saved.getWidth() != 8 || saved.getHeight() != 6
                || android.graphics.Color.green(saved.getPixel(0, 0)) < 245) throw new AssertionError("JPEG readback");
        if (activity.camera != null && activity.camera.videoCount() > 0) {
            // The Qt shutter must create the only valid camera JPEG for the subsequent gallery test.
            Files.delete(directory.resolve("20000101_000000_001.jpg"));
            Files.delete(directory.resolve(name));
        }
        try {
            HostCamera.save(root, ByteBuffer.allocate(4));
            throw new AssertionError("invalid JPEG header accepted");
        } catch (IOException expected) { }
    }

    // The test MP4 carries an 8-bit frame number followed by its complement. Solid colors are not valid tags.
    private static int readTag(Bitmap image) {
        int w = image.getWidth(), h = image.getHeight();
        boolean rotated = h > w;
        int height = rotated ? w * 16 / 9 : h;
        int word = 0;
        for (int bit = 0; bit < 16; bit++) {
            int offset = (2 * bit + 17) * (rotated ? height : w) / 64;
            int rgb = rotated ? image.getPixel(3 * w / 16, (h - height) / 2 + offset)
                    : image.getPixel(offset, 13 * h / 16);
            int lo = Math.min(Color.red(rgb), Math.min(Color.green(rgb), Color.blue(rgb)));
            int hi = Math.max(Color.red(rgb), Math.max(Color.green(rgb), Color.blue(rgb)));
            if (lo > 165) word |= 1 << bit;
            else if (hi > 80) return 0;
        }
        return ((word & 255) ^ (word >> 8)) == 255 ? word & 255 : 0;
    }

    private String checkVideo(Path path, Size size) throws IOException {
        var extractor = new MediaExtractor();
        try {
            extractor.setDataSource(path.toString());
            var format = extractor.getTrackFormat(0);
            if (extractor.getTrackCount() != 1 || !"video/avc".equals(format.getString(MediaFormat.KEY_MIME))
                    || format.getInteger(MediaFormat.KEY_WIDTH) != size.getWidth()
                    || format.getInteger(MediaFormat.KEY_HEIGHT) != size.getHeight()) throw new AssertionError("MP4 tracks");
        } finally { extractor.release(); }
        try (var decoder = new MediaMetadataRetriever()) {
            decoder.setDataSource(path.toString());
            long duration = Long.parseLong(decoder.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION));
            if (duration != videoDurationMs || duration < 1000 || !"90".equals(decoder.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_ROTATION)))
                throw new AssertionError("duration or rotation");
            int frames = Integer.parseInt(decoder.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_FRAME_COUNT));
            if (frames < 12) throw new AssertionError("too few MP4 frames: " + frames);
            encodedFrames = frames;
            for (int i = 0; i < frames; i += 4) {
                var batch = decoder.getFramesAtIndex(i, Math.min(4, frames - i));
                if (batch == null || batch.size() != Math.min(4, frames - i)) throw new AssertionError("MP4 frame batch " + i);
                for (var sample : batch) {
                    int tag = readTag(sample);
                    sample.recycle();
                    if (tag <= lastTag) throw new AssertionError("unordered MP4 frame tags " + lastTag + " -> " + tag);
                    if (firstTag == 0) firstTag = tag;
                    encodedTags[tag] = true;
                    lastTag = tag;
                }
            }
            for (int i = 0; i < 2; i++) {
                var frame = decoder.getFrameAtIndex(i == 0 ? 1 : frames - 2);
                if (frame == null) throw new AssertionError("MP4 decode");
                int rgb = frame.getPixel(frame.getWidth() / 2, frame.getHeight() / 2);
                frame.recycle();
                if ((i == 0 ? Color.red(rgb) - Color.green(rgb) : Color.green(rgb) - Color.red(rgb)) < 150)
                    throw new AssertionError("wrong MP4 color " + i + ": " + Integer.toHexString(rgb) + " duration=" + duration
                            + " frames=" + frames);
            }
            return "synthetic " + size + " AVC, " + duration + "ms, " + frames + " frames, 90 degrees, red/green decoded, no audio track";
        }
    }

    private String syntheticCamera(LocalServerSocket server, Path root) throws Exception {
        try (var socket = server.accept(); var lenses = new DataInputStream(Files.newInputStream(root.resolve("cameras")))) {
            socket.setSoTimeout(6000);
            var in = socket.getInputStream();
            var out = new DataOutputStream(socket.getOutputStream());
            int index = in.read();
            if (index < 0 || index >= lenses.readUnsignedByte()) throw new AssertionError("lens index");
            lenses.skipBytes(16 * index + 3);
            var yuv = new byte[lenses.readUnsignedShort() * lenses.readUnsignedShort() * 3 / 2];
            lenses.skipBytes(4);
            var size = new Size(lenses.readUnsignedShort(), lenses.readUnsignedShort());
            boolean regions = (lenses.readUnsignedByte() & 2) != 0;
            int attempts = 0, focusing = 0, resets = 0;
            boolean denied = false, photographed = false;
            VideoClip clip = null;
            long start = 0;
            var interrupted = new java.util.concurrent.atomic.AtomicBoolean();
            var marker = new android.graphics.Paint();
            int sequence = 0;
            try {
                while (true) {
                    int cmd = in.read();
                    if (cmd == 0) {
                        if (clip != null) {
                            var surface = clip.surface();
                            var canvas = surface.lockHardwareCanvas();
                            try {
                                long elapsed = SystemClock.elapsedRealtime() - start;
                                canvas.drawColor(elapsed < 1000 ? Color.RED : elapsed >= 1950 && elapsed < 2750 ? Color.BLUE : Color.GREEN);
                                marker.setColor(Color.WHITE);
                                if (elapsed >= 1000) canvas.drawRect(0, 0, size.getWidth() / 4f, size.getHeight() / 4f, marker);
                                if (++sequence > 255) throw new AssertionError("video tag overflow");
                                int word = sequence | ((255 ^ sequence) << 8);
                                float step = size.getWidth() / 32f;
                                for (int bit = 0; bit < 16; bit++) {
                                    marker.setColor((word & (1 << bit)) != 0 ? Color.WHITE : Color.BLACK);
                                    canvas.drawRect((8 + bit) * step, size.getHeight() * .8f, (9 + bit) * step,
                                            size.getHeight() * .825f, marker);
                                }
                            } finally { surface.unlockCanvasAndPost(canvas); }
                        }
                        SystemClock.sleep(33);
                        out.writeInt(yuv.length | (focusing << 24));
                        out.write(yuv);
                        if (focusing == 1) focusing = attempts == 1 ? 2 : 3;
                    } else if (cmd == 1 && clip == null && !photographed) {
                        if (regions && focusing != 2) throw new AssertionError("capture before focus lock");
                        String file = HostCamera.save(root, ByteBuffer.wrap(testPhoto));
                        Path folder = root.resolve("Pictures/Camera");
                        Files.createSymbolicLink(folder.resolve("20000101_000000_001.jpg"), folder.resolve(file));
                        photographed = true;
                        HostCamera.reply(out, file);
                    } else if (cmd == 5 && regions && clip == null && focusing == 0) {
                        var point = new DataInputStream(in);
                        if (point.readUnsignedByte() != 1 || point.readUnsignedShort() != 16384 || point.readUnsignedShort() != 49151)
                            throw new AssertionError("focus coordinates");
                        attempts++;
                        focusing = 1;
                        HostCamera.reply(out, "searching");
                    } else if (cmd == 6 && regions && focusing >= 2) {
                        focusing = 0;
                        resets++;
                        HostCamera.reply(out, "reset");
                    } else if (cmd == 2 && !denied && clip == null) {
                        if (!photographed || (regions && (attempts != 2 || resets != 2))) throw new AssertionError("shutter or focus lifecycle");
                        denied = true;
                        HostCamera.reply(out, "denied");
                    } else if (cmd == 4 && denied && clip == null) {
                        clip = new VideoClip(activity, root, size, 90, false);
                        clip.start(() -> interrupted.set(true));
                        start = SystemClock.elapsedRealtime();
                        HostCamera.reply(out, "recording");
                    } else if (cmd == 3 && clip != null) {
                        Path file = HostCamera.finishRecording(out, clip);
                        if (interrupted.get()) throw new AssertionError("recorder interrupted");
                        videoDurationMs = clip.durationMs;
                        Files.copy(file, file.resolveSibling("unrelated.mp4"));
                        Files.write(file.resolveSibling("20000101_000000_000.mp4"), new byte[]{1, 2, 3});
                        Files.createSymbolicLink(file.resolveSibling("20000101_000000_001.mp4"), file);
                        return checkVideo(file, size);
                    } else throw new AssertionError("unexpected video command " + cmd);
                }
            } finally { if (clip != null) clip.close(); }
        }
    }

    private void checkCamera() throws Exception {
        var camera = activity.camera;
        if (camera == null || camera.count() == 0 || activity.cameraForeground() || activity.allowRecording(true)
                || activity.allowRecording(false)) throw new AssertionError("missing metadata or test access not blocked");
        var work = activity.checkRuntime.directory().toPath();
        var root = work.resolve("gallery-test");
        Files.copy(work.resolve("cameras"), root.resolve("cameras"));
        try (var bound = new LocalSocket()) {
            bound.bind(new LocalSocketAddress(root.resolve("camera").toString(), LocalSocketAddress.Namespace.FILESYSTEM));
            try (var server = new LocalServerSocket(bound.getFileDescriptor())) {
                var video = new FutureTask<>(() -> syntheticCamera(server, root));
                if (camera.videoCount() > 0) new Thread(video, "GeneratedVideo").start();
                String devices;
                try { devices = runChild("cameracheck", null); }
                catch (Exception failure) {
                    if (video.isDone()) video.get();
                    throw failure;
                }
                String marker = "SFOS_CAMERA_CHECK=" + camera.count() + " ";
                if (!devices.contains(marker) || !devices.contains(" focus=" + camera.regionCount() + " video=" + camera.videoCount() + "\n"))
                    throw new AssertionError("Qt camera count: " + devices);
                report.putString("cameraMetadata", devices.substring(devices.indexOf(marker)).trim());
                if (camera.regionCount() > 0 && camera.videoCount() == camera.count()
                        && !devices.contains("SFOS_FOCUS_CHECK=synthetic-lock-unlock-failure")) throw new AssertionError("no focus protocol test");
                if (camera.videoCount() > 0) {
                    String verified = video.get(8, TimeUnit.SECONDS);
                    if (!devices.contains("SFOS_STILL_CHECK=synthetic-jpeg-readback")) throw new AssertionError("no Qt shutter readback");
                    if (!devices.contains("SFOS_VIDEO_CHECK=" + videoDurationMs + "ms ")) throw new AssertionError("Qt duration mismatch");
                    report.putString("video", verified);
                }
            } finally {
                try { android.system.Os.shutdown(bound.getFileDescriptor(), android.system.OsConstants.SHUT_RDWR); }
                catch (android.system.ErrnoException ignored) { }
            }
        }
    }

    private void awaitMovie(String stage, BooleanSupplier matches) throws Exception {
        await(stage, () -> {
            long now = SystemClock.elapsedRealtimeNanos();
            int tag = readTag(frame);
            // The first image could still be the static poster. Only later IDs establish motion.
            if (tag > firstTag && tag != seenTag) {
                if (tag < seenTag || !encodedTags[tag]) throw new AssertionError("unexpected screen tag " + seenTag + " -> " + tag);
                frameTimes.add(now);
                seenTag = tag;
            }
            return matches.getAsBoolean();
        }, 4);
    }

    private void checkGalleryUi() throws Exception {
        openDrawer();
        tapLauncher(gallerySlot);
        Pixel red = (r, g, b) -> r > 185 && g < 85 && b < 70;
        await("gallery categories", () -> count(102, 102, 204, 204, red) > 4500
                && count(102, 1, 204, 102, (r, g, b) -> g > 190 && r < 70 && b < 70) > 4500);
        gesture(159, 151, 159, 151, 55);
        await("video grid", () -> count(0, 85, 180, 260, red) > 30000 && count(1, 90, 8, 252, red) > 1050);
        // Silica blocks taps while finishing the slide to the grid, even after the thumbnail is visible.
        SystemClock.sleep(350);
        gesture(84, 172, 84, 172, 55);
        await("video poster", () -> count(35, 160, 325, 560, red) > 80000);
        await("full-screen red poster", () -> count(100, 95, 260, 185, red) > 11000 && count(100, 540, 260, 630, red) > 11000);
        report.putString("galleryUi", "original categories, video grid and full-screen poster verified");
        SystemClock.sleep(350);
        await("poster and play button before start", () -> count(35, 160, 325, 560, red) > 80000
                && count(160, 330, 200, 390, WHITE) > 140);
        gesture(180, 360, 180, 360, 55);
        long playRelease = SystemClock.elapsedRealtimeNanos();
        Pixel green = (r, g, b) -> g > 137 && r < 80 && b < 80;
        awaitMovie("decoded green video", () -> count(35, 160, 325, 560, green) > 80000);
        awaitMovie("clockwise video marker", () -> count(278, 58, 351, 188, WHITE) > 8100);
        awaitMovie("decoded blue video", () -> count(35, 160, 325, 560, (r, g, b) -> b > 165 && r < 80 && g < 80) > 80000);
        awaitMovie("green end frame", () -> count(35, 160, 325, 560, green) > 80000 && count(160, 330, 200, 390, WHITE) > 140);
        int n = frameTimes.size();
        if (n < 2 || n >= encodedFrames) throw new AssertionError("missing or extra video samples: " + n);
        var gaps = new ArrayList<Long>();
        for (int i = 1; i < n; i++) gaps.add(frameTimes.get(i) - frameTimes.get(i - 1));
        gaps.sort(null);
        report.putString("movieTiming", "PixelCopy distinct after poster=" + n + "/" + (encodedFrames - 1)
                + ", first movement ms=" + (frameTimes.get(0) - playRelease) / 1e6
                + ", span ms=" + (frameTimes.get(n - 1) - frameTimes.get(0)) / 1e6
                + ", p95/max ms=" + gaps.get((int)Math.ceil(gaps.size() * .95) - 1) / 1e6 + "/" + gaps.get(n - 2) / 1e6);
        if (n * 10 < (encodedFrames - 1) * 9 || seenTag < lastTag - 1 || gaps.get(n - 2) >= 100_000_000L)
            throw new AssertionError("video cadence or coverage");
        gesture(180, 360, 180, 360, 55);
        await("replay from beginning", () -> count(35, 160, 325, 560, red) > 80000 && count(160, 330, 200, 390, WHITE) < 30);
        await("replay advanced", () -> count(35, 160, 325, 560, green) > 80000);
        gesture(77, 344, 77, 344, 55);
        await("pause control", () -> count(160, 330, 200, 390, WHITE) > 140);
        gesture(180, 360, 180, 360, 55);
        SystemClock.sleep(1400);
        await("paused green video", () -> count(35, 160, 325, 560, green) > 80000 && count(160, 330, 200, 390, WHITE) > 140);
        gesture(180, 360, 180, 360, 55);
        await("resumed blue video", () -> count(35, 160, 325, 560, (r, g, b) -> b > 165 && r < 80 && g < 80) > 80000);
        report.putString("movieUi", "Gallery: green-blue-green, rotation marker, end, replay, pause and resume verified");
    }

    private void checkRecovery() throws Exception {
        if (!QuickActivity.deviceChecks || !"org.sailfishos.nativechecks".equals(activity.getPackageName())
                || !activity.videoForeground() || activity.checkRuntime == null) throw new AssertionError("not the isolated session");
        var previous = activity;
        var home = previous.getFilesDir().toPath();
        var work = previous.checkRuntime.directory().toPath();
        var fixture = Files.createTempFile(home, "recovery-", ".test");
        try {
            byte[] expected = {11, 23, 47, 95};
            Files.write(fixture, expected);
            var process = previous.child;
            if (process == null || !process.isAlive()) throw new AssertionError("no supervisor");
            process.destroyForcibly();
            if (!process.waitFor(3, TimeUnit.SECONDS)) throw new AssertionError("supervisor still alive");
            var monitor = addMonitor(QuickActivity.class.getName(), null, false);
            try {
                for (int i = 0; i < 100; i++) {
                    var click = new FutureTask<>(() -> {
                        var button = previous.retry;
                        if (button == null || !button.isShown() || !button.hasWindowFocus()) return false;
                        if (previous.screen.isShown()) throw new AssertionError("stale session visible");
                        button.setSoundEffectsEnabled(false);
                        return button.performClick();
                    });
                    runOnMainSync(click);
                    if (click.get()) break;
                    SystemClock.sleep(50);
                }
                var next = waitForMonitorWithTimeout(monitor, 6000);
                if (!(next instanceof QuickActivity) || next == previous) throw new AssertionError("retry did not recreate Activity");
                activity = (QuickActivity) next;
            } finally { removeMonitor(monitor); }
            openDrawer();
            if (activity.child == process || !activity.child.isAlive() || Files.exists(work)
                    || !Files.isDirectory(activity.checkRuntime.directory().toPath())
                    || !activity.getFilesDir().toPath().equals(home) || !java.util.Arrays.equals(Files.readAllBytes(fixture), expected))
                throw new AssertionError("failed to replace work directory or preserve private data");
            report.putString("recovery", "supervisor exit, retry, new session, old work removed, private fixture and drawer verified");
        } finally { Files.deleteIfExists(fixture); }
    }

    @Override public void onStart() {
        int result = Activity.RESULT_CANCELED;
        try {
            activity = (QuickActivity)startActivitySync(new Intent().setComponent(new ComponentName(
                    getTargetContext().getPackageName(), QuickActivity.class.getName())).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            for (int i = 0; i < 120 && activity.checkRuntime == null; i++) SystemClock.sleep(100);
            if (activity.checkRuntime == null) throw new AssertionError("no native desktop frame");
            long start = SystemClock.uptimeMillis();
            event(start, MotionEvent.ACTION_DOWN, 43, 63);
            event(start, MotionEvent.ACTION_POINTER_DOWN | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT), 43, 63, 57, 65);
            event(start, MotionEvent.ACTION_MOVE, 55, 63, 45, 65);
            event(start, MotionEvent.ACTION_POINTER_UP, 55, 63, 45, 65);
            event(start, MotionEvent.ACTION_MOVE, 41, 66);
            event(start, MotionEvent.ACTION_UP, 41, 66);
            SystemClock.sleep(250);
            String masks = activity.checkTouches.toString();
            if (!masks.contains("1,3,3,2,2,0,")) throw new AssertionError("Wayland contact masks: " + masks);
            report.putString("touch", "Wayland slots crossed and released independently: " + masks);
            var pcm = ByteBuffer.allocate(48000 * 4 / 2).order(ByteOrder.LITTLE_ENDIAN);
            int nonzero = 0;
            for (int i = 0; i < 24000; ++i) {
                short sample = (short)(Math.sin(i * Math.PI * 2 * 440 / 48000) * 512);
                if (sample != 0) nonzero++;
                pcm.putShort(sample).putShort(sample);
            }
            runChild("pacat", pcm.array(), "--playback", "--raw", "--format=s16le", "--rate=48000", "--channels=2");
            SystemClock.sleep(350);
            var audio = activity.audio;
            if (audio == null || audio.playedFrames < 12000) throw new AssertionError("insufficient PCM playback");
            report.putInt("mutedPlaybackFrames", audio.playedFrames);
            SystemClock.sleep(500);
            checkAudioRecovery();
            audio.outputType = AudioDeviceInfo.TYPE_UNKNOWN;
            int foreground = qtAudio(audio, pcm.array(), nonzero);
            int route = audio.outputType;
            if (foreground < 12000 || route == AudioDeviceInfo.TYPE_UNKNOWN) throw new AssertionError("no routed Qt audio playback: " + foreground);
            var cover = startActivitySync(new Intent().setComponent(new ComponentName(
                    getTargetContext().getPackageName(), PauseCover.class.getName())).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            try {
                waitForAudio(audio, true);
                if (qtAudio(audio, pcm.array(), nonzero) != 0 || !audio.paused) throw new AssertionError("playback continued in background");
            } finally { runOnMainSync(cover::finish); }
            waitForAudio(audio, false);
            audio.outputType = AudioDeviceInfo.TYPE_UNKNOWN;
            int restored = qtAudio(audio, pcm.array(), nonzero);
            if (restored < 12000 || audio.outputType == AudioDeviceInfo.TYPE_UNKNOWN) throw new AssertionError("no resumed playback: " + restored);
            report.putString("audioRouteTypes", "Android output before/after pause=" + route + "/" + audio.outputType);
            report.putString("qtAudio", "non-silent frames per input=" + nonzero + ", muted playback before/pause/after="
                    + foreground + "/0/" + restored);
            checkPhotoStorage();
            checkCamera();
            report.putString("jpegStorage", "8x6 generated bitmap saved and decoded, no sensor access");
            String gallery = runChild("gallerycheck", null, Long.toString(videoDurationMs));
            if (!gallery.contains("SFOS_GALLERY=verified") || (videoDurationMs > 0 && !gallery.contains("SFOS_VIDEO_GALLERY=verified")))
                throw new AssertionError("gallery readback: " + gallery);
            report.putString("gallery", "QtDocGallery: " + (videoDurationMs > 0 ? "JPEG, MP4, poster" : "JPEG")
                    + ", metadata, removal and reappearance verified");
            Files.createDirectory(activity.checkRuntime.directory().toPath().resolve("contacts-test"));
            if (!runChild("contactscheck", null, "write").contains("SFOS_CONTACT_WRITTEN")
                    || !runChild("contactscheck", null, "read").contains("SFOS_CONTACT_READ"))
                throw new AssertionError("contacts database did not persist");
            report.putString("contacts", "PeopleModel persisted a private fixture across two processes");
            String network = runChild("networkcheck", null);
            if (!network.contains("SFOS_DNS_TLS=verified")) throw new AssertionError("HTTPS not verified");
            var manager = activity.getSystemService(ConnectivityManager.class);
            var caps = manager.getNetworkCapabilities(manager.getActiveNetwork());
            if (caps == null) throw new AssertionError("Android default network lost");
            String transport = caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) ? "vpn"
                    : caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) ? "wifi"
                    : caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) ? "cellular"
                    : caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) ? "ethernet"
                    : caps.hasTransport(NetworkCapabilities.TRANSPORT_BLUETOOTH) ? "bluetooth" : "unknown";
            String state = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
                    && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    && caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_SUSPENDED) ? "online" : "ready";
            if (!network.contains("SFOS_NETWORK_STATE=" + state + " type=" + transport + "\n"))
                throw new AssertionError("ConnMan and Android disagree: " + network);
            report.putString("ConnMan", transport + " " + state + " verified by Sailfish QML");
            var status = Files.readAllBytes(activity.checkRuntime.directory().toPath().resolve("connectivity/network"));
            if (status.length != 4) throw new AssertionError("invalid Android network snapshot");
            boolean mobileDefault = transport.equals("cellular");
            boolean mobile = mobileDefault || (status[1] & 16) != 0;
            if (!network.contains("SFOS_CELLULAR=" + (mobile ? 1 : 0) + " default=" + (mobileDefault ? 1 : 0) + "\n"))
                throw new AssertionError("cellular transport does not match Android snapshot");
            report.putString("cellular", mobileDefault ? "default" : mobile ? "secondary, not used for HTTPS" : "not observed");
            int bluetooth = HostNetwork.bluetooth(activity);
            String expected = "SFOS_BLUETOOTH_STATE=" + bluetooth + " adapters=" + (bluetooth >= 2 ? 1 : 0);
            if (!network.contains(expected + "\n") || !network.contains("SFOS_BLUETOOTH_PRIVATE=empty"))
                throw new AssertionError("BluezQt and Android disagree or test package exposed devices: " + network);
            report.putString("Bluetooth", switch (bluetooth) {
                case 0 -> "no adapter";
                case 1 -> "hardware present, permission not granted, no adapter exposed";
                case 2 -> "adapter off";
                case 3 -> "adapter on";
                default -> throw new AssertionError("invalid adapter state");
            });
            if (HostPower.percent(1, 3) != 33 || HostPower.percent(3, 8) != 38 || HostPower.percent(0, 100) != 0
                    || HostPower.percent(1, 0) != -1 || HostPower.percent(101, 100) != -1 || HostPower.percent(-1, 100) != -1)
                throw new AssertionError("battery percentage conversion");
            var battery = activity.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
            int percent = activity.getSystemService(BatteryManager.class).getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY);
            int power = battery.getIntExtra(BatteryManager.EXTRA_STATUS, -1) - 1;
            int source = switch (battery.getIntExtra(BatteryManager.EXTRA_PLUGGED, -1)) {
                case 0 -> 0;
                case BatteryManager.BATTERY_PLUGGED_USB -> 1;
                case BatteryManager.BATTERY_PLUGGED_WIRELESS -> 5;
                default -> 6;
            };
            boolean saving = activity.getSystemService(PowerManager.class).isPowerSaveMode();
            String powerState = percent + ":" + power + ":" + source + ":" + saving;
            if (!network.contains("SFOS_POWER=" + powerState + "\n")) throw new AssertionError("battery mismatch: " + network);
            report.putString("power", "Sailfish and Android agree: percent:state:source:saver=" + powerState);
            report.putString("HTTPS", "Sailfish Qt: DNS, peer certificate, HTTP 200, repository digest verified");
            if (videoDurationMs > 0) checkGalleryUi();
            checkRecovery();
            checkBundledApps();
            result = Activity.RESULT_OK;
        } catch (Throwable failure) {
            report.putString("failure", failure.toString());
        } finally {
            if (activity != null) runOnMainSync(activity::finish);
            SystemClock.sleep(2500);
            finish(result, report);
        }
    }
}
