package org.sailfishos.nativequick;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.zip.GZIPInputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

import static java.nio.file.LinkOption.NOFOLLOW_LINKS;

final class LocalRpm {
    static final String APP = "harbour-geosphere-wetter";
    private static final int LENGTH = 21539;
    private static final String SHA256 = "5d93f7fb67d5675872b2041b4e59fd42128149a8b59b7bfdd28f270e74f65824";
    private static final String DIR = "./usr/share/" + APP;
    private static final String QML = DIR + "/qml";
    private static final String[] NAMES = {
        "./usr/share/applications/" + APP + ".desktop", DIR, QML, QML + "/cover",
        QML + "/cover/CoverPage.qml", QML + "/" + APP + ".qml", QML + "/pages",
        QML + "/pages/MainPage.qml", QML + "/stations.js",
        "./usr/share/icons/hicolor/86x86/apps/" + APP + ".png", "TRAILER!!!"
    };
    private static final int[] SIZES = {167, 0, 0, 0, 1328, 224, 0, 24177, 35148, 396, 0};

    private LocalRpm() {}

    private static Path file(Path home) throws IOException {
        if (!Files.isDirectory(home, NOFOLLOW_LINKS)) throw new IOException("无效的应用私有目录");
        return home.resolve("." + APP + ".rpm");
    }

    static void install(Path home, InputStream source) throws IOException {
        byte[] rpm = verify(source, null);
        Path target = file(home);
        // CREATE_NEW uses O_CREAT|O_EXCL without link(2), which Android 15 SELinux denies for untrusted_app.
        try (var out = Files.newOutputStream(target, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE, NOFOLLOW_LINKS)) {
            try {
                out.write(rpm);
            } catch (IOException | RuntimeException e) {
                try { Files.deleteIfExists(target); } catch (IOException suppressed) { e.addSuppressed(suppressed); }
                throw e;
            }
        }
    }

    static boolean installed(Path home) throws IOException {
        return load(file(home), null);
    }

    static boolean remove(Path home) throws IOException {
        Path target = file(home);
        return load(target, null) && Files.deleteIfExists(target);
    }

    static byte[] assets(Path home) throws IOException {
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        try (ZipOutputStream zip = new ZipOutputStream(bytes)) {
            if (!load(file(home), zip)) return null;
        }
        return bytes.toByteArray();
    }

    private static boolean load(Path path, ZipOutputStream zip) throws IOException {
        try {
            BasicFileAttributes attrs = Files.readAttributes(path, BasicFileAttributes.class, NOFOLLOW_LINKS);
            if (!attrs.isRegularFile() || attrs.size() != LENGTH) throw new IOException("无效的本地 RPM 文件");
            try (InputStream input = Files.newInputStream(path, NOFOLLOW_LINKS)) {
                verify(input, zip);
            }
            return true;
        } catch (NoSuchFileException missing) {
            return false;
        }
    }

    private static byte[] exact(InputStream input, int length) throws IOException {
        byte[] bytes = new byte[length];
        new DataInputStream(input).readFully(bytes);
        if (input.read() != -1) throw new IOException("RPM 数据超长");
        return bytes;
    }

    private static int header(ByteBuffer rpm, int start, int count, int size) throws IOException {
        if (rpm.getLong(start) != 0x8eade80100000000L || rpm.getInt(start + 8) != count
                || rpm.getInt(start + 12) != size) throw new IOException("无效的 RPM 页头");
        return start + 16 + count * 16 + size;
    }

    private static byte[] verify(InputStream source, ZipOutputStream zip) throws IOException {
        byte[] rpm = exact(source, LENGTH);
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(rpm);
            if (!SHA256.equals(new BigInteger(1, digest).toString(16))) throw new IOException("未批准的 RPM");
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        ByteBuffer b = ByteBuffer.wrap(rpm);
        if (b.getLong(0) != 0xedabeedb03000000L || !ascii(rpm, 5926, 7).equals("noarch\0")
                || !ascii(rpm, 7504, 10).equals("cpio\0gzip\0")) throw new IOException("不支持的 RPM 格式");
        int signatureEnd = header(b, 96, 7, 4276);
        int payload = header(b, (signatureEnd + 7) & ~7, 55, 2601);
        try (GZIPInputStream gzip = new GZIPInputStream(new ByteArrayInputStream(rpm, payload, rpm.length - payload))) {
            unpack(exact(gzip, 63220), zip);
        }
        return rpm;
    }

    private static String ascii(byte[] bytes, int offset, int size) {
        return new String(bytes, offset, size, StandardCharsets.US_ASCII);
    }

    private static void unpack(byte[] cpio, ZipOutputStream zip) throws IOException {
        int pos = 0;
        for (int i = 0; i < NAMES.length; i++) {
            String name = NAMES[i];
            int mode = i == NAMES.length - 1 ? 0 : SIZES[i] == 0 ? 040755 : 0100644;
            String h = ascii(cpio, pos, 110);
            int size = Integer.parseInt(h.substring(54, 62), 16);
            int namesize = Integer.parseInt(h.substring(94, 102), 16);
            if (!h.startsWith("070701") || Integer.parseInt(h.substring(14, 22), 16) != mode
                    || !h.startsWith("00000001", 38) || size != SIZES[i] || namesize != name.length() + 1
                    || !ascii(cpio, pos + 110, namesize).equals(name + '\0')) throw new IOException("无效的 CPIO 条目");
            int data = (pos + 110 + namesize + 3) & ~3;
            // The supervisor checks the original desktop entry, then binds a fixed launcher of its own.
            if (zip != null && size > 0) {
                zip.putNextEntry(new ZipEntry(name.substring(2)));
                zip.write(cpio, data, size);
                zip.closeEntry();
            }
            pos = (data + size + 3) & ~3;
        }
        if (pos != cpio.length) throw new IOException("多余的 CPIO 数据");
    }
}
