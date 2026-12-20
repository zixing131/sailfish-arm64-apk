package org.sailfishos.vmprobe;

import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import java.io.IOException;

/** Both Linux runtimes deliver 48 kHz, stereo, little-endian signed PCM16. */
public final class PcmOutput {
    private PcmOutput() {}

    public static AudioTrack create() {
        return new AudioTrack.Builder().setAudioAttributes(new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA).build()).setAudioFormat(new AudioFormat.Builder()
            .setSampleRate(48000).setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
            .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
            .setBufferSizeInBytes(Math.max(19200, AudioTrack.getMinBufferSize(48000,
                AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT))).build();
    }

    public static void write(AudioTrack track, byte[] pcm, int start, int bytes) throws IOException {
        for (int offset = 0; offset < bytes;) {
            int n = track.write(pcm, start + offset, bytes - offset, AudioTrack.WRITE_BLOCKING);
            if (n <= 0) throw new IOException("音频输出中断：" + n);
            offset += n;
        }
    }
}
