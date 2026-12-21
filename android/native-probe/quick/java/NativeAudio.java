package org.sailfishos.nativequick;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.file.Files;
import java.util.Map;
import java.util.concurrent.TimeUnit;
import org.sailfishos.vmprobe.PcmOutput;

final class NativeAudio implements AutoCloseable {
    private final AudioManager manager;
    private final AudioFocusRequest focus;
    private final Process pulse;
    private final Thread reader;
    private volatile boolean resumed, closing, focused;
    private volatile float volume = 1;
    volatile int playedFrames, signalFrames, outputType;
    volatile boolean paused;

    NativeAudio(Context context, File work, Map<String, String> env) throws IOException {
        manager = context.getSystemService(AudioManager.class);
        focus = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
            .setAudioAttributes(new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).build())
            .setOnAudioFocusChangeListener(change -> {
                focused = change == AudioManager.AUDIOFOCUS_GAIN || change == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK;
                volume = change == AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK ? .2f : 1f;
            }).build();
        var runtime = Files.createDirectory(work.toPath().resolve("pulse"));
        var pipe = runtime.resolve("output").toFile();
        var socket = runtime.resolve("native");
        env.put("PULSE_RUNTIME_PATH", runtime.toString());
        env.put("PULSE_SERVER", "unix:" + socket);
        env.put("PULSE_SINK", "android");
        var pb = new ProcessBuilder(new File(work, "ld-linux-aarch64.so.1").getPath(), "--inhibit-cache",
            new File(work, "pulseaudio").getPath(), "-n", "--daemonize=no", "--high-priority=no", "--realtime=no",
            "--exit-idle-time=-1", "--disable-shm=yes", "--use-pid-file=no", "--log-target=stderr",
            "--dl-search-path=" + work, "--load=module-pipe-sink sink_name=android file=" + pipe
                + " format=s16le rate=48000 channels=2", "--load=module-native-protocol-unix socket=" + socket,
            "--load=module-suspend-on-idle timeout=1").directory(work).redirectErrorStream(true);
        pb.environment().clear();
        pb.environment().putAll(env);
        pb.environment().remove("PULSE_SERVER");
        pb.environment().remove("PULSE_SINK");
        pulse = pb.start();
        new Thread(() -> {
            try (var log = new java.io.BufferedReader(new java.io.InputStreamReader(pulse.getInputStream()))) {
                for (String line; (line = log.readLine()) != null;) Log.i(QuickActivity.TAG, "Pulse: " + line);
            } catch (IOException e) { if (!closing) Log.w(QuickActivity.TAG, "PulseAudio 日志中断", e); }
        }, "PulseLog").start();
        reader = new Thread(() -> pump(pipe), "SailfishAudio");
        reader.start();
    }

    void setResumed(boolean active) { resumed = active; }

    static AudioTrack write(AudioTrack track, float volume, byte[] data, int length) {
        try {
            boolean start = track == null;
            if (start) track = PcmOutput.create();
            if (track.setVolume(QuickActivity.deviceChecks ? 0 : volume) != AudioTrack.SUCCESS)
                throw new IOException("无法设置播放音量");
            if (start) track.play();
            PcmOutput.write(track, data, 0, length);
            return track;
        } catch (IOException | IllegalStateException | UnsupportedOperationException e) {
            // A route change can invalidate the output without invalidating the PulseAudio pipe.
            if (track != null) track.release();
            Log.w(QuickActivity.TAG, "音频输出中断，等待重建", e);
            return null;
        }
    }

    private void pump(File pipe) {
        FileDescriptor fd = null;
        AudioTrack track = null;
        boolean requested = false;
        int previousHead = 0;
        try {
            for (int i = 0; i < 100 && !pipe.exists() && pulse.isAlive(); i++) Thread.sleep(50);
            fd = Os.open(pipe.getPath(), OsConstants.O_RDONLY | OsConstants.O_NONBLOCK | OsConstants.O_NOFOLLOW, 0);
            if (!OsConstants.S_ISFIFO(Os.fstat(fd).st_mode)) throw new IOException("PCM 管道类型不符");
            var data = new byte[3840];
            android.system.StructPollfd poll = new android.system.StructPollfd();
            poll.fd = fd;
            poll.events = (short)OsConstants.POLLIN;
            var descriptors = new android.system.StructPollfd[]{poll};
            long lastSound = 0, retryAt = 0;
            int used = 0;
            Log.i(QuickActivity.TAG, "SFOS_AUDIO=pipe-ready");
            while (!closing && pulse.isAlive()) {
                int n;
                try {
                    n = Os.poll(descriptors, 100) > 0 ? Os.read(fd, data, used, data.length - used) : 0;
                }
                catch (ErrnoException e) {
                    if (e.errno != OsConstants.EAGAIN && e.errno != OsConstants.EINTR) throw e;
                    n = 0;
                }
                used += n;
                int length = used & ~3;
                long now = android.os.SystemClock.elapsedRealtime();
                boolean sound = false;
                for (int i = 0; i < length; i++) if (data[i] != 0) { sound = true; break; }
                if (QuickActivity.deviceChecks && sound) {
                    int count = 0;
                    for (int i = 0; i < length; i += 4)
                        if ((data[i] | data[i + 1] | data[i + 2] | data[i + 3]) != 0) count++;
                    signalFrames += count;
                }
                if (sound && resumed) lastSound = now;
                if (!resumed || now - lastSound > 400) {
                    if (track != null) { track.release(); track = null; }
                    if (requested) { manager.abandonAudioFocusRequest(focus); requested = focused = false; }
                }
                if (QuickActivity.deviceChecks) paused = !resumed && track == null && !requested;
                if (resumed && sound && !requested) {
                    requested = true;
                    volume = 1f;
                    focused = manager.requestAudioFocus(focus) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
                    Log.i(QuickActivity.TAG, "SFOS_PCM focus=" + focused + " format=48000x2s16");
                }
                if (length > 0 && resumed && requested && focused && now >= retryAt && (track != null || sound)) {
                    if (track == null) previousHead = 0;
                    track = write(track, volume, data, length);
                    // Keep draining at real time. Never replay a block that may already be partly audible.
                    if (track == null) retryAt = now + 250;
                } else {
                    if (track != null && !focused) { track.release(); track = null; }
                    // A pipe sink advances as quickly as it is drained. Pace it even when silent.
                    Thread.sleep(Math.max(4, length / 192));
                }
                if (QuickActivity.deviceChecks && track != null) {
                    int head = track.getPlaybackHeadPosition();
                    if (head > previousHead) {
                        var device = track.getRoutedDevice();
                        if (device != null) outputType = device.getType();
                    }
                    playedFrames += head - previousHead;
                    previousHead = head;
                }
                used -= length;
                if (used > 0) System.arraycopy(data, length, data, 0, used);
            }
        } catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
        catch (IOException | ErrnoException | RuntimeException e) { if (!closing) Log.w(QuickActivity.TAG, "音频输出不可用", e); }
        finally {
            if (track != null) track.release();
            if (requested) manager.abandonAudioFocusRequest(focus);
            if (fd != null) try { Os.close(fd); } catch (ErrnoException ignored) { }
        }
    }

    @Override public void close() {
        closing = true;
        reader.interrupt();
        pulse.destroy();
        try {
            if (!pulse.waitFor(500, TimeUnit.MILLISECONDS)) pulse.destroyForcibly();
            reader.join(500);
        } catch (InterruptedException e) { pulse.destroyForcibly(); Thread.currentThread().interrupt(); }
    }
}
