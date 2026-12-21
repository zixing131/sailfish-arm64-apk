package org.sailfishos.nativequick;

import android.graphics.Bitmap;
import android.media.MediaMetadataRetriever;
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
import java.util.regex.Pattern;

/** Extract only private camera MP4s requested by the gallery index, never the Android media library. */
final class HostVideos implements AutoCloseable {
    private static final Pattern NAME = Pattern.compile("[0-9]{8}_[0-9]{6}_[0-9]{3}[.]mp4");
    private final LocalSocket bound = new LocalSocket();
    private final LocalServerSocket server;
    private final Path home, work;
    private volatile boolean closed;

    HostVideos(Path home, Path work) throws IOException {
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
            try (var client = server.accept()) {
                if (client.getPeerCredentials().getUid() != android.os.Process.myUid()) continue;
                client.setSoTimeout(3000);
                byte[] bytes = new byte[23];
                new DataInputStream(client.getInputStream()).readFully(bytes);
                String name = new String(bytes, StandardCharsets.US_ASCII);
                if (!NAME.matcher(name).matches()) continue;
                Path file = home.toRealPath().resolve("Videos/Camera").resolve(name);
                if (!Files.isRegularFile(file, LinkOption.NOFOLLOW_LINKS) || !file.equals(file.toRealPath())) continue;
                var fd = Os.open(file.toString(), OsConstants.O_RDONLY | OsConstants.O_NOFOLLOW, 0);
                try (var media = new MediaMetadataRetriever()) {
                    media.setDataSource(fd);
                    describe(media, name, new DataOutputStream(client.getOutputStream()));
                } finally { Os.close(fd); }
            } catch (IOException | ErrnoException | RuntimeException e) {
                if (!closed) Log.w(QuickActivity.TAG, "读取私有视频失败: " + e.getClass().getSimpleName());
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

    @Override public void close() {
        closed = true;
        try { Os.shutdown(bound.getFileDescriptor(), OsConstants.SHUT_RDWR); }
        catch (ErrnoException ignored) { }
        try { server.close(); } catch (IOException ignored) { }
        try { bound.close(); } catch (IOException ignored) { }
    }
}
