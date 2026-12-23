package org.sailfishos.nativequick;

import android.graphics.Bitmap;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.media.MediaMetadataRetriever;
import android.media.MediaPlayer;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;
import java.util.regex.Pattern;

/** I: private MP4 metadata and poster. P: one foreground Gallery player. No Android media library access. */
final class HostVideos implements AutoCloseable {
    private static final Pattern NAME = Pattern.compile("[0-9]{8}_[0-9]{6}_[0-9]{3}[.]mp4");
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final Path home, work;
    private final QuickActivity activity;
    private final AtomicReference<LocalSocket> playback = new AtomicReference<>();
    private volatile boolean closed;

    HostVideos(QuickActivity activity, Path home, Path work) throws IOException {
        this.activity = activity;
        this.home = home;
        this.work = work;
        try {
            bound.bind(new LocalSocketAddress(work.resolve("video").toString(), LocalSocketAddress.Namespace.FILESYSTEM));
            server = new LocalServerSocket(bound.getFileDescriptor());
        } catch (IOException e) { bound.close(); throw e; }
        new Thread(this::serve, "SailfishVideoIndex").start();
    }

    private void serve() {
        while (!closed) {
            LocalSocket client = null;
            try {
                client = server.accept();
                var peer = client.getPeerCredentials();
                if (peer.getUid() != android.os.Process.myUid()) continue;
                client.setSoTimeout(3000);
                var in = new DataInputStream(client.getInputStream());
                int op = in.readUnsignedByte();
                if (op == 'A') {
                    int len = in.readUnsignedShort();
                    if (len < 1 || len > 1024) continue;
                    byte[] pbytes = new byte[len];
                    in.readFully(pbytes);
                    Path audioFile = resolveAudioFile(new String(pbytes, StandardCharsets.UTF_8));
                    if (audioFile == null || closed || !activity.videoForeground()) continue;
                    pause();
                    var connection = client;
                    playback.set(connection);
                    new Thread(() -> playAudio(connection, audioFile), "SailfishAudioPreview").start();
                    client = null;
                    continue;
                }
                byte[] bytes = new byte[23];
                in.readFully(bytes);
                String name = new String(bytes, StandardCharsets.US_ASCII);
                if (!NAME.matcher(name).matches()) continue;
                Path file = home.toRealPath().resolve("Videos/Camera").resolve(name);
                if (!Files.isRegularFile(file, LinkOption.NOFOLLOW_LINKS) || !file.equals(file.toRealPath())) continue;
                if (op == 'P') {
                    Path pid = work.resolve("gallery.pid");
                    if (closed || !activity.videoForeground() || Files.size(pid) > 10 || !Integer.toString(peer.getPid())
                            .equals(new String(Files.readAllBytes(pid), StandardCharsets.US_ASCII))) continue;
                    pause();
                    var connection = client;
                    playback.set(connection);
                    new Thread(() -> play(connection, file), "SailfishMovie").start();
                    client = null; // The playback thread now owns the connection.
                    continue;
                }
                if (op != 'I') continue;
                var fd = Os.open(file.toString(), OsConstants.O_RDONLY | OsConstants.O_NOFOLLOW, 0);
                try (var media = new MediaMetadataRetriever()) {
                    media.setDataSource(fd);
                    describe(media, name, new DataOutputStream(client.getOutputStream()));
                } finally { Os.close(fd); }
            } catch (IOException | ErrnoException | RuntimeException e) {
                if (!closed) Log.w(QuickActivity.TAG, "读取私有视频失败: " + e.getClass().getSimpleName());
            } finally {
                if (client != null) try { client.close(); } catch (IOException ignored) { }
            }
        }
    }

    private void describe(MediaMetadataRetriever media, String name, DataOutputStream out) throws IOException {
        if (!"video/mp4".equals(media.extractMetadata(MediaMetadataRetriever.METADATA_KEY_MIMETYPE))) return;
        int width = Integer.parseInt(media.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_WIDTH));
        int height = Integer.parseInt(media.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_HEIGHT));
        int rotation = Integer.parseInt(media.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_ROTATION));
        long duration = Long.parseLong(media.extractMetadata(MediaMetadataRetriever.METADATA_KEY_DURATION));
        if (width < 640 || width > 1280 || height < 1 || height > 720 || height * 16 != width * 9 || duration <= 0
                || rotation < 0 || rotation >= 360 || rotation % 90 != 0) return;
        // On this device a time-based seek to zero can return a later keyframe.
        Bitmap frame = media.getFrameAtIndex(0);
        if (frame == null) return;
        try {
            boolean portrait = rotation == 90 || rotation == 270;
            var poster = Bitmap.createScaledBitmap(frame, portrait ? 270 : 480, portrait ? 480 : 270, true);
            try { savePoster(poster, name); }
            finally { poster.recycle(); }
        } finally { frame.recycle(); }
        out.writeInt(width);
        out.writeInt(height);
        out.writeInt(rotation);
        out.writeLong(duration);
    }

    private void savePoster(Bitmap poster, String name) throws IOException {
        Path temp = Files.createTempFile(work, "poster-", ".tmp");
        try {
            try (var image = Files.newOutputStream(temp)) {
                if (!poster.compress(Bitmap.CompressFormat.JPEG, 90, image)) throw new IOException("Video poster");
            }
            Files.move(temp, work.resolve(name + ".jpg"), StandardCopyOption.REPLACE_EXISTING);
        } finally { Files.deleteIfExists(temp); }
    }

    private void play(LocalSocket socket, Path file) {
        try (socket) {
            var fd = Os.open(file.toString(), OsConstants.O_RDONLY | OsConstants.O_NOFOLLOW, 0);
            try {
                boolean portrait, audio;
                try (var metadata = new MediaMetadataRetriever()) {
                    metadata.setDataSource(fd);
                    int rotation = Integer.parseInt(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_VIDEO_ROTATION));
                    portrait = rotation == 90 || rotation == 270;
                    audio = "yes".equals(metadata.extractMetadata(MediaMetadataRetriever.METADATA_KEY_HAS_AUDIO));
                }
                try (var frames = new VideoFrames(portrait)) {
                    stream(socket, fd, frames, audio);
                }
            } finally { Os.close(fd); }
        } catch (IOException | ErrnoException | InterruptedException | RuntimeException e) {
            if (playback.get() == socket) Log.w(QuickActivity.TAG, "视频播放中断: " + e.getClass().getSimpleName());
        } finally { playback.compareAndSet(socket, null); }
    }

    private void stream(LocalSocket socket, java.io.FileDescriptor fd, VideoFrames frames, boolean audio)
            throws IOException, InterruptedException {
        var in = new DataInputStream(socket.getInputStream());
        var out = new DataOutputStream(socket.getOutputStream());
        var manager = activity.getSystemService(AudioManager.class);
        var attrs = new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build();
        var focus = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN).setAudioAttributes(attrs)
                .setOnAudioFocusChangeListener(change -> { if (change < 0 && playback.get() == socket) pause(); }).build();
        boolean focused = false, playing = false;
        var ended = new AtomicBoolean();
        var player = new MediaPlayer();
        try {
            player.setAudioAttributes(attrs);
            player.setVolume(0, 0);
            player.setOnCompletionListener(p -> ended.set(true));
            player.setOnErrorListener((p, what, extra) -> { if (playback.get() == socket) pause(); return true; });
            player.setDataSource(fd);
            player.setSurface(frames.surface());
            player.prepare();
            int duration = player.getDuration();
            if (duration <= 0 || player.getVideoWidth() <= 0) throw new IOException("Missing video track");
            out.writeInt(frames.width);
            out.writeInt(frames.height);
            out.writeInt(duration);
            out.writeInt(audio ? 1 : 0);
            socket.setSoTimeout(0);
            int lastVolume = -1;
            while (!closed && playback.get() == socket && activity.videoForeground()) {
                int run = in.read();
                if (run == -1) break;
                int level = in.readUnsignedByte(), seek = in.readInt();
                if (run > 1 || level > 100 || seek < -1 || seek > duration || !activity.videoForeground()
                        || closed || playback.get() != socket) break;
                boolean play = run == 1;
                if (!audio || QuickActivity.deviceChecks) level = 0;
                if (level > 0 && play && !focused) {
                    focused = manager.requestAudioFocus(focus) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
                    if (!focused) throw new IOException("No playback focus");
                }
                if (level != lastVolume) {
                    player.setVolume(level / 100f, level / 100f);
                    lastVolume = level;
                }
                if (seek >= 0) {
                    ended.set(false);
                    player.seekTo(seek, MediaPlayer.SEEK_CLOSEST);
                }
                if (play != playing) {
                    if (play) player.start(); else player.pause();
                    playing = play;
                    socket.setSoTimeout(playing ? 4000 : 0);
                }
                boolean ready = (playing || seek >= 0) && frames.read();
                boolean complete = playing && !ready && ended.getAndSet(false);
                if (complete) playing = false;
                if ((!playing || level == 0) && focused) {
                    manager.abandonAudioFocusRequest(focus);
                    focused = false;
                }
                out.writeInt(complete ? duration : Math.max(0, player.getCurrentPosition()));
                out.writeInt(ready ? frames.bgra.length : complete ? -1 : 0);
                if (ready) out.write(frames.bgra);
                if (complete) socket.setSoTimeout(0);
            }
        } finally {
            player.release();
            if (focused) manager.abandonAudioFocusRequest(focus);
        }
    }

    private Path resolveAudioFile(String raw) {
        if (raw == null || raw.isEmpty() || raw.contains("..")) return null;
        String lower = raw.toLowerCase(java.util.Locale.ROOT);
        if (!(lower.endsWith(".ogg") || lower.endsWith(".oga") || lower.endsWith(".wav")
                || lower.endsWith(".mp3") || lower.endsWith(".m4a") || lower.endsWith(".flac")
                || lower.endsWith(".opus") || lower.endsWith(".aac"))) return null;
        try {
            Path candidate;
            if (raw.startsWith("/usr/share/sounds/") || raw.startsWith("/usr/share/ambience/")) {
                candidate = work.resolve(raw.substring(1));
            } else {
                candidate = Path.of(raw);
            }
            if (!Files.exists(candidate)) return null;
            Path real = candidate.toRealPath();
            if (!Files.isRegularFile(real)) return null;
            Path homeReal = home.toRealPath();
            Path cacheReal = activity.getCacheDir().toPath().toRealPath();
            if (real.startsWith(homeReal) || real.startsWith(cacheReal)) return real;
        } catch (IOException | RuntimeException ignored) { }
        return null;
    }

    private void playAudio(LocalSocket socket, Path file) {
        try (socket) {
            var fd = Os.open(file.toString(), OsConstants.O_RDONLY, 0);
            var player = new MediaPlayer();
            var manager = activity.getSystemService(AudioManager.class);
            var attrs = new AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_MEDIA)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC).build();
            var focus = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN_TRANSIENT)
                    .setAudioAttributes(attrs)
                    .setOnAudioFocusChangeListener(change -> { if (change < 0 && playback.get() == socket) pause(); }).build();
            boolean focused = false;
            try {
                var done = new AtomicBoolean();
                player.setAudioAttributes(attrs);
                player.setOnCompletionListener(p -> done.set(true));
                player.setOnErrorListener((p, w, e) -> { done.set(true); return true; });
                player.setDataSource(fd);
                player.prepare();
                int duration = Math.max(0, player.getDuration());
                var out = new DataOutputStream(socket.getOutputStream());
                out.writeInt(duration);
                out.flush();
                focused = manager.requestAudioFocus(focus) == AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
                player.start();
                var pfd = new android.system.StructPollfd();
                pfd.fd = socket.getFileDescriptor();
                pfd.events = (short) OsConstants.POLLIN;
                var pfds = new android.system.StructPollfd[]{pfd};
                var in = socket.getInputStream();
                while (!closed && playback.get() == socket && activity.videoForeground() && !done.get()) {
                    pfd.revents = 0;
                    int ready = Os.poll(pfds, 120);
                    if (ready > 0) {
                        if ((pfd.revents & (OsConstants.POLLHUP | OsConstants.POLLERR)) != 0) break;
                        if ((pfd.revents & OsConstants.POLLIN) != 0) {
                            int b = in.read();
                            if (b == -1 || b == 0) break;
                        }
                    }
                }
                if (done.get()) {
                    out.writeInt(-1);
                    out.flush();
                }
            } finally {
                player.release();
                if (focused) manager.abandonAudioFocusRequest(focus);
                Os.close(fd);
            }
        } catch (IOException | ErrnoException | RuntimeException e) {
            if (playback.get() == socket) Log.w(QuickActivity.TAG, "音频预览中断: " + e.getClass().getSimpleName());
        } finally { playback.compareAndSet(socket, null); }
    }

    void pause() {
        var socket = playback.getAndSet(null);
        if (socket == null) return;
        try { socket.shutdownInput(); } catch (IOException ignored) { }
        try { socket.shutdownOutput(); } catch (IOException ignored) { }
    }

    @Override public void close() {
        closed = true;
        pause();
        try { Os.shutdown(bound.getFileDescriptor(), OsConstants.SHUT_RDWR); }
        catch (ErrnoException ignored) { }
        try { server.close(); } catch (IOException ignored) { }
        try { bound.close(); } catch (IOException ignored) { }
    }
}
