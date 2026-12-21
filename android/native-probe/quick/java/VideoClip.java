package org.sailfishos.nativequick;

import android.Manifest;
import android.content.pm.PackageManager;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.media.MediaRecorder;
import android.os.Build;
import android.util.Size;
import android.view.Surface;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.LocalDateTime;
import java.time.format.DateTimeFormatter;
import java.util.Locale;

/** A foreground recording. Only the host chooses paths, and only a finalized MP4 becomes visible. */
final class VideoClip implements AutoCloseable {
    static final int FPS = 30, BITRATE = 12_000_000;
    private final Path temp;
    private final boolean audio;
    private final MediaRecorder recorder;
    private Surface surface;
    private boolean started, released;
    long durationMs;

    static Size supportedSize(Size[] choices) {
        if (choices == null) return null;
        Size selected = null;
        var codecs = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        for (Size size : choices) {
            int w = size.getWidth(), h = size.getHeight();
            if (w < 640 || w > 1280 || ((w | h) & 1) != 0 || h * 16 != w * 9
                    || (selected != null && w <= selected.getWidth())) continue;
            var format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h);
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            format.setInteger(MediaFormat.KEY_FRAME_RATE, FPS);
            format.setInteger(MediaFormat.KEY_BIT_RATE, BITRATE);
            if (codecs.findEncoderForFormat(format) != null) selected = size;
        }
        return selected;
    }

    @SuppressWarnings("deprecation") // Android 11 has no MediaRecorder(Context) constructor.
    VideoClip(QuickActivity activity, Path home, Size size, int rotation, boolean audio) throws IOException {
        if (audio && (!activity.cameraForeground() || activity.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                != PackageManager.PERMISSION_GRANTED)) throw new SecurityException("Microphone unavailable");
        this.audio = audio;
        Path root = home.toRealPath();
        Path dir = Files.createDirectories(root.resolve("Videos/Camera")).toRealPath();
        if (!dir.equals(root.resolve("Videos/Camera"))) throw new IOException("Unexpected video directory");
        long available = dir.toFile().getUsableSpace();
        if (available < (32L << 20)) throw new IOException("Insufficient recording space");
        recorder = Build.VERSION.SDK_INT >= 31 ? new MediaRecorder(activity) : new MediaRecorder();
        Path file = null;
        try {
            temp = file = Files.createTempFile(dir, ".capture-", ".tmp");
            if (audio) recorder.setAudioSource(MediaRecorder.AudioSource.CAMCORDER);
            recorder.setVideoSource(MediaRecorder.VideoSource.SURFACE);
            recorder.setOutputFormat(MediaRecorder.OutputFormat.MPEG_4);
            recorder.setOutputFile(temp.toFile());
            recorder.setMaxFileSize(available - (16L << 20));
            recorder.setVideoSize(size.getWidth(), size.getHeight());
            recorder.setVideoFrameRate(FPS);
            recorder.setVideoEncodingBitRate(BITRATE);
            recorder.setVideoEncoder(MediaRecorder.VideoEncoder.H264);
            if (audio) {
                recorder.setAudioSamplingRate(48000);
                recorder.setAudioChannels(2);
                recorder.setAudioEncodingBitRate(128000);
                recorder.setAudioEncoder(MediaRecorder.AudioEncoder.AAC);
            }
            recorder.setOrientationHint(rotation);
            recorder.prepare();
            surface = recorder.getSurface();
        } catch (IOException | RuntimeException error) {
            release();
            if (file != null) Files.deleteIfExists(file);
            throw error;
        }
    }

    Surface surface() { return surface; }

    void start(Runnable interrupted) {
        recorder.setOnErrorListener((r, what, extra) -> interrupted.run());
        recorder.setOnInfoListener((r, what, extra) -> {
            if (what == MediaRecorder.MEDIA_RECORDER_INFO_MAX_FILESIZE_REACHED) interrupted.run();
        });
        recorder.start();
        started = true;
    }

    private void release() {
        released = true;
        try { recorder.release(); }
        finally { if (surface != null) surface.release(); }
    }

    Path finish() throws IOException {
        if (!started || released) throw new IOException("No recording in progress");
        started = false;
        RuntimeException stopError = null;
        try { recorder.stop(); }
        catch (RuntimeException e) { stopError = e; } // Android may already have stopped at the file size limit.
        finally { release(); }
        try (var metadata = new MediaMetadataRetriever()) {
            metadata.setDataSource(temp.toString());
            durationMs = Long.parseLong(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION));
            if (durationMs <= 0 || !"yes".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_HAS_VIDEO))
                    || audio != "yes".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_HAS_AUDIO)))
                throw new IOException("Incomplete MP4");
        } catch (IOException | RuntimeException e) {
            if (stopError != null) e.addSuppressed(stopError);
            Files.deleteIfExists(temp);
            throw new IOException("Recording could not be finalized", e);
        }
        String name = LocalDateTime.now().format(DateTimeFormatter.ofPattern("yyyyMMdd_HHmmss_SSS'.mp4'", Locale.ROOT));
        return Files.move(temp, temp.resolveSibling(name));
    }

    @Override public void close() throws IOException {
        if (released) return;
        // Preserve a usable recording on pause or peer exit. Never publish an incomplete file as a success.
        if (started) finish();
        else {
            release();
            Files.deleteIfExists(temp);
        }
    }
}
