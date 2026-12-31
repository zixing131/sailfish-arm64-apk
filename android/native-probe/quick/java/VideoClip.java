package org.sailfishos.nativequick;

import android.Manifest;
import android.content.pm.PackageManager;
import android.media.AudioManager;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.media.MediaMetadataRetriever;
import android.media.MediaRecorder;
import android.os.Build;
import android.os.SystemClock;
import android.util.Log;
import android.util.Size;
import android.view.Surface;
import android.widget.Toast;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.LocalDateTime;

/** A foreground recording. Only the host chooses paths, and only a finalized MP4 becomes visible. */
final class VideoClip implements AutoCloseable {
    static final int FPS = 30, BITRATE = 12_000_000;
    private final QuickActivity activity;
    private final Path temp;
    private final boolean audio;
    private final MediaRecorder recorder;
    private Surface surface;
    private boolean started, released, warnedMuted;
    private long nextMicCheck;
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

    private void requireMicrophone() {
        if (audio && (!activity.cameraForeground() || activity.checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                != PackageManager.PERMISSION_GRANTED)) throw new SecurityException("Microphone unavailable");
    }

    @SuppressWarnings("deprecation") // Android 11 has no MediaRecorder(Context) constructor.
    VideoClip(QuickActivity activity, Path home, Size size, int rotation, boolean audio) throws IOException {
        this.activity = activity;
        this.audio = audio;
        requireMicrophone();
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
            if (file != null) HostCamera.discard(file, error);
            throw error;
        }
    }

    Surface surface() { return surface; }

    void start(Runnable interrupted) {
        recorder.setOnErrorListener((r, what, extra) -> interrupted.run());
        recorder.setOnInfoListener((r, what, extra) -> {
            if (what == MediaRecorder.MEDIA_RECORDER_INFO_MAX_FILESIZE_REACHED) interrupted.run();
        });
        requireMicrophone();
        recorder.start();
        started = true;
        checkMicrophone();
    }

    private void notifyUser(String message) {
        activity.runOnUiThread(() -> {
            if (activity.cameraForeground()) Toast.makeText(activity, message, Toast.LENGTH_LONG).show();
        });
    }

    // Only query this recording during foreground preview. An audio track alone says nothing about audibility.
    void checkMicrophone() {
        if (!audio || !started || warnedMuted || SystemClock.elapsedRealtime() < nextMicCheck) return;
        nextMicCheck = SystemClock.elapsedRealtime() + 1000;
        if (!activity.cameraForeground()) return;
        try {
            var config = recorder.getActiveRecordingConfiguration();
            if ((config != null && config.isClientSilenced()) || activity.getSystemService(AudioManager.class).isMicrophoneMute()) {
                warnedMuted = true;
                notifyUser(Tr.s("系统已将麦克风静音，本段录像可能部分或全部无声", "Android muted the microphone, so this recording may be partly or fully silent"));
            }
        } catch (RuntimeException ignored) { } // Optional status may be unavailable on this device.
    }

    private void release() {
        released = true;
        try { recorder.release(); }
        catch (RuntimeException e) { Log.w(QuickActivity.TAG, "录像器释放失败"); }
        if (surface != null) {
            try { surface.release(); }
            catch (RuntimeException e) { Log.w(QuickActivity.TAG, "录像表面释放失败"); }
        }
    }

    static boolean needsAudioWarning(long duration, boolean hasVideo, boolean requestedAudio, boolean hasAudio) throws IOException {
        if (duration <= 0 || !hasVideo || (!requestedAudio && hasAudio)) throw new IOException("Invalid MP4 tracks");
        return requestedAudio && !hasAudio;
    }

    private boolean inspectRecording() throws IOException {
        var metadata = new MediaMetadataRetriever();
        try {
            metadata.setDataSource(temp.toString());
            durationMs = Long.parseLong(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION));
            boolean hasVideo = "yes".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_HAS_VIDEO));
            boolean hasAudio;
            try { hasAudio = "yes".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_HAS_AUDIO)); }
            catch (RuntimeException e) {
                if (!audio) throw e; // Never publish an unverified silent recording.
                hasAudio = false;
            }
            return needsAudioWarning(durationMs, hasVideo, audio, hasAudio);
        } finally {
            // A cleanup failure must not invalidate a clip whose metadata was already verified.
            try { metadata.release(); }
            catch (IOException | RuntimeException e) { Log.w(QuickActivity.TAG, "录像元数据读取器释放失败"); }
        }
    }

    Path finish() throws IOException {
        if (!started || released) throw new IOException("No recording in progress");
        nextMicCheck = 0; // A short clip may end before the first active configuration reached preview.
        checkMicrophone();
        started = false;
        RuntimeException stopError = null;
        try { recorder.stop(); }
        catch (RuntimeException e) { stopError = e; } // Android may already have stopped at the file size limit.
        finally { release(); }
        boolean warn;
        try { warn = inspectRecording(); }
        catch (IOException | RuntimeException e) {
            if (stopError != null) e.addSuppressed(stopError);
            HostCamera.discard(temp, e);
            throw new IOException("Recording could not be finalized", e);
        }
        Path file = HostCamera.publish(temp, ".mp4", LocalDateTime.now());
        if (warn) notifyUser(Tr.s("视频已保存，未检测到音轨，可能无声", "Video saved, but no audio track was found, so it may be silent"));
        return file;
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
