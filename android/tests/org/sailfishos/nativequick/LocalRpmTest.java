package org.sailfishos.nativequick;

import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.Arrays;
import java.util.HashMap;
import java.util.zip.GZIPInputStream;
import java.util.zip.ZipInputStream;

public final class LocalRpmTest {
    private interface Action { void run() throws IOException; }

    private static void reject(Action action) {
        try {
            action.run();
            throw new AssertionError("Expected IOException");
        } catch (IOException expected) { }
    }

    private static void checkAssets(byte[] rpm, byte[] assets) throws IOException {
        byte[] data = new byte[63220];
        try (var gzip = new GZIPInputStream(new ByteArrayInputStream(rpm, 8001, rpm.length - 8001))) {
            new DataInputStream(gzip).readFully(data);
        }
        var expected = new HashMap<String, byte[]>();
        expected.put("usr/share/applications/harbour-geosphere-wetter.desktop", Arrays.copyOfRange(data, 168, 335));
        String qml = "usr/share/harbour-geosphere-wetter/qml/";
        expected.put(qml + "cover/CoverPage.qml", Arrays.copyOfRange(data, 968, 2296));
        expected.put(qml + "harbour-geosphere-wetter.qml", Arrays.copyOfRange(data, 2476, 2700));
        expected.put(qml + "pages/MainPage.qml", Arrays.copyOfRange(data, 3032, 27209));
        expected.put(qml + "stations.js", Arrays.copyOfRange(data, 27376, 62524));
        expected.put("usr/share/icons/hicolor/86x86/apps/harbour-geosphere-wetter.png", Arrays.copyOfRange(data, 62700, 63096));
        try (var zip = new ZipInputStream(new ByteArrayInputStream(assets))) {
            for (var entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                byte[] original = expected.remove(entry.getName());
                assert original != null : entry.getName();
                byte[] actual = new byte[original.length];
                new DataInputStream(zip).readFully(actual);
                assert zip.read() == -1 && Arrays.equals(actual, original) : entry.getName();
            }
        }
        assert expected.isEmpty() : expected.keySet();
    }

    public static void main(String[] args) throws IOException {
        if (!LocalRpmTest.class.desiredAssertionStatus()) throw new AssertionError("Run with -ea");
        byte[] rpm = Files.readAllBytes(Paths.get(args[0]));
        Path home = Files.createTempDirectory("local-rpm-");
        Path stored = home.resolve("." + LocalRpm.APP + ".rpm");
        Path other = home.resolve("other.rpm");
        try {
            Files.write(other, rpm);
            assert !LocalRpm.installed(home) && LocalRpm.assets(home) == null;
            byte[] bad = rpm.clone();
            bad[12000] ^= 1;
            reject(() -> LocalRpm.install(home, new ByteArrayInputStream(bad)));
            reject(() -> LocalRpm.install(home, new ByteArrayInputStream(rpm, 0, rpm.length - 1)));
            var longInput = new ByteArrayInputStream(Arrays.copyOf(rpm, rpm.length + 10));
            reject(() -> LocalRpm.install(home, longInput));
            assert longInput.available() == 9 && !Files.exists(stored);

            LocalRpm.install(home, new ByteArrayInputStream(rpm));
            assert LocalRpm.installed(home) && Arrays.equals(rpm, Files.readAllBytes(stored));
            checkAssets(rpm, LocalRpm.assets(home));
            reject(() -> LocalRpm.install(home, new ByteArrayInputStream(rpm)));
            Files.write(stored, bad);
            reject(() -> LocalRpm.assets(home));
            reject(() -> LocalRpm.installed(home));
            reject(() -> LocalRpm.remove(home));
            reject(() -> LocalRpm.install(home, new ByteArrayInputStream(rpm)));
            assert Arrays.equals(bad, Files.readAllBytes(stored));
            Files.write(stored, rpm);
            boolean removed = LocalRpm.remove(home);
            assert removed && !LocalRpm.remove(home);
            assert !LocalRpm.installed(home) && LocalRpm.assets(home) == null;
            if (java.io.File.separatorChar == '/') {
                Files.createSymbolicLink(stored, other.getFileName());
                reject(() -> LocalRpm.assets(home));
                reject(() -> LocalRpm.remove(home));
                reject(() -> LocalRpm.install(home, new ByteArrayInputStream(rpm)));
                assert Files.isSymbolicLink(stored);
            }
            assert Arrays.equals(rpm, Files.readAllBytes(other));

            // General RPM installer: gzip noarch QML RPM (harbour-geosphere-wetter).
            var info = LocalRpm.installRpm(home, new ByteArrayInputStream(rpm), null);
            assert info.app.equals(LocalRpm.APP) && info.arch.equals("noarch") && info.mode.equals("qml");
            assert LocalRpm.listInstalled(home).size() == 1;
            assert Files.isRegularFile(LocalRpm.appRoot(home, info.app).resolve(info.execTarget));
            assert LocalRpm.removeApp(home, info.app);
            assert LocalRpm.listInstalled(home).isEmpty();
            // Reject unsupported compressor when no decompressor is supplied.
            if (args.length > 1) {
                byte[] zstdRpm = Files.readAllBytes(Paths.get(args[1]));
                reject(() -> LocalRpm.installRpm(home, new ByteArrayInputStream(zstdRpm), null));
            }
        } finally {
            try { LocalRpm.removeApp(home, LocalRpm.APP); } catch (IOException ignored) { }
            Files.deleteIfExists(LocalRpm.storeDir(home));
            Files.deleteIfExists(stored);
            Files.deleteIfExists(other);
            Files.delete(home);
        }
    }
}
