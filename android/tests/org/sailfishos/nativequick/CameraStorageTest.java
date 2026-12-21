package org.sailfishos.nativequick;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.time.LocalDateTime;

public final class CameraStorageTest {
    private static void reject(long duration, boolean video, boolean requested, boolean audio) {
        try {
            VideoClip.needsAudioWarning(duration, video, requested, audio);
            throw new AssertionError("Invalid recording accepted");
        } catch (IOException expected) { }
    }

    public static void main(String[] args) throws IOException {
        assert VideoClip.needsAudioWarning(1, true, true, false); // Keep the video and warn.
        assert !VideoClip.needsAudioWarning(1, true, true, true);
        assert !VideoClip.needsAudioWarning(1, true, false, false);
        reject(1, true, false, true);
        reject(0, true, true, true);
        reject(1, false, true, true);

        var dir = Files.createTempDirectory("camera-test-");
        var jpeg = ByteBuffer.allocateDirect(9).put((byte)0).putInt(0xffd8ffe0).putInt(0x0002ffd9);
        jpeg.position(1).limit(7); // The end marker is outside the camera buffer's valid range.
        try {
            HostCamera.save(dir, jpeg);
            throw new AssertionError("Truncated JPEG accepted");
        } catch (IOException expected) { }
        assert jpeg.position() == 1 && !Files.exists(dir.resolve("Pictures"));

        var time = LocalDateTime.of(2026, 1, 1, 0, 0);
        for (String ext : new String[]{".jpg", ".mp4"}) {
            var previous = Files.writeString(dir.resolve("20260101_000000_000" + ext), "old");
            var temp = Files.writeString(dir.resolve(".capture-test.tmp"), "new");
            var saved = HostCamera.publish(temp, ext, time);
            assert saved.equals(dir.resolve("20260101_000000_001" + ext)) && !Files.exists(temp);
            assert Files.readString(previous).equals("old") && Files.readString(saved).equals("new");
            Files.delete(previous);
            Files.delete(saved);
        }
        Files.delete(dir);
    }
}
