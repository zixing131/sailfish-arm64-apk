package org.sailfishos.vmprobe;

import android.media.AudioTrack;
import android.util.Log;
import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;

final class GuestAudio implements DisplayBus.Listener, AutoCloseable {
    private AudioTrack track;
    private boolean started;

    @Override public void call(String method, ByteBuffer b, FileDescriptor fd) throws IOException {
        switch (method) {
            case "Init" -> {
                close();
                if (b.remaining() < 40 || b.get(8) != 16 || b.getInt(12) == 0 || b.getInt(16) != 0
                        || b.getInt(20) != 48000 || b.get(24) != 2 || b.getInt(28) != 4 || b.getInt(36) != 0)
                    throw new IOException("QEMU PCM 格式不匹配");
                track = PcmOutput.create();
                Log.i("SailfishVm", "AudioTrack PCM16 48000 stereo ready");
            }
            case "SetEnabled" -> {
                if (track != null && b.getInt(8) == 0 && started) { track.stop(); started = false; }
            }
            case "SetVolume" -> {
                if (track != null && b.remaining() >= 17) track.setVolume(b.getInt(8) != 0 ? 0 : (b.get(16) & 255) / 255f);
            }
            case "Write" -> {
                if (track == null) return;
                int bytes = b.getInt(8);
                if (bytes < 0 || bytes != b.remaining() - 12 || bytes % 4 != 0) throw new IOException("PCM 长度错误");
                if (!started) { track.play(); started = true; Log.i("SailfishVm", "Guest PCM playback"); }
                PcmOutput.write(track, b.array(), 12, bytes);
            }
            case "Fini" -> close();
        }
    }
    @Override public void close() {
        if (track != null) track.release();
        track = null;
        started = false;
    }
}
