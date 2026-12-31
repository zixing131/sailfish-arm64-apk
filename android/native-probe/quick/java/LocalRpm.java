package org.sailfishos.nativequick;

import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.math.BigInteger;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;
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

    private static final long MAX_RPM_BYTES = 2048L * 1024 * 1024;
    private static final long MAX_CPIO_BYTES = 4096L * 1024 * 1024;
    private static final int MAX_HEADER_BYTES = 32 * 1024 * 1024;
    private static final String STORE_DIR = "local-apps";

    interface Decompressor {
        void extract(String compressor, Path rpmFile, long payloadOffset, CpioConsumer consumer) throws IOException;
    }

    interface CpioConsumer {
        void accept(InputStream cpioStream) throws IOException;
    }

    static final class PackageInfo {
        final String app;
        final String pkg;
        final String version;
        final String arch;
        final String mode; // "elf" or "qml"
        final String execTarget; // relative path under root/, e.g. usr/bin/foo or usr/share/foo/qml/foo.qml
        final String displayName;
        final String iconName;

        PackageInfo(String app, String pkg, String version, String arch, String mode,
                    String execTarget, String displayName, String iconName) {
            this.app = app;
            this.pkg = pkg;
            this.version = version;
            this.arch = arch;
            this.mode = mode;
            this.execTarget = execTarget;
            this.displayName = displayName;
            this.iconName = iconName;
        }
    }

    private LocalRpm() {}

    // --- Legacy single-package API preserved for existing LocalRpmTest & backwards compatibility ---

    private static Path file(Path home) throws IOException {
        if (!Files.isDirectory(home, NOFOLLOW_LINKS)) throw new IOException(Tr.s("无效的应用私有目录", "Invalid private app folder"));
        return home.resolve("." + APP + ".rpm");
    }

    static void install(Path home, InputStream source) throws IOException {
        byte[] rpm = verify(source, null);
        Path target = file(home);
        // CREATE_NEW uses O_CREAT|O_EXCL without link(2).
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
            if (!attrs.isRegularFile() || attrs.size() != LENGTH) throw new IOException(Tr.s("无效的本地 RPM 文件", "Invalid local RPM file"));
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
        if (input.read() != -1) throw new IOException(Tr.s("RPM 数据超长", "RPM data is too long"));
        return bytes;
    }

    private static int header(ByteBuffer rpm, int start, int count, int size) throws IOException {
        if (rpm.getLong(start) != 0x8eade80100000000L || rpm.getInt(start + 8) != count
                || rpm.getInt(start + 12) != size) throw new IOException(Tr.s("无效的 RPM 页头", "Invalid RPM header"));
        return start + 16 + count * 16 + size;
    }

    private static byte[] verify(InputStream source, ZipOutputStream zip) throws IOException {
        byte[] rpm = exact(source, LENGTH);
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(rpm);
            if (!SHA256.equals(new BigInteger(1, digest).toString(16))) throw new IOException(Tr.s("未批准的 RPM", "RPM not approved"));
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
        ByteBuffer b = ByteBuffer.wrap(rpm);
        if (b.getLong(0) != 0xedabeedb03000000L || !ascii(rpm, 5926, 7).equals("noarch\0")
                || !ascii(rpm, 7504, 10).equals("cpio\0gzip\0")) throw new IOException(Tr.s("不支持的 RPM 格式", "Unsupported RPM format"));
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
                    || !ascii(cpio, pos + 110, namesize).equals(name + '\0')) throw new IOException(Tr.s("无效的 CPIO 条目", "Invalid CPIO entry"));
            int data = (pos + 110 + namesize + 3) & ~3;
            if (zip != null && size > 0) {
                zip.putNextEntry(new ZipEntry(name.substring(2)));
                zip.write(cpio, data, size);
                zip.closeEntry();
            }
            pos = (data + size + 3) & ~3;
        }
        if (pos != cpio.length) throw new IOException(Tr.s("多余的 CPIO 数据", "Unexpected extra CPIO data"));
    }

    // --- General Sailfish ARM64 & noarch RPM installer (gzip / zstd / xz) ---

    static Path storeDir(Path home) {
        return home.resolve(STORE_DIR);
    }

    static Path appRoot(Path home, String app) {
        return storeDir(home).resolve(app).resolve("root");
    }

    static List<PackageInfo> listInstalled(Path home) throws IOException {
        var result = new ArrayList<PackageInfo>();
        Path base = storeDir(home);
        if (Files.isDirectory(base, NOFOLLOW_LINKS)) {
            try (var dirs = Files.list(base)) {
                for (Path dir : dirs.sorted().collect(java.util.stream.Collectors.toList())) {
                    String name = dir.getFileName().toString();
                    if (name.startsWith(".") || !Files.isDirectory(dir, NOFOLLOW_LINKS)) continue;
                    Path meta = dir.resolve("meta.tsv");
                    if (!Files.isRegularFile(meta, NOFOLLOW_LINKS)) continue;
                    String line = new String(Files.readAllBytes(meta), StandardCharsets.UTF_8).replaceAll("[\\r\\n]+$", "");
                    String[] p = line.split("\t", -1);
                    if (p.length != 8 || !p[0].equals(name) || !validId(p[0])) continue;
                    if (!Files.exists(dir.resolve("root").resolve(p[5]))) continue;
                    result.add(new PackageInfo(p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]));
                }
            }
        }
        return result;
    }

    static boolean removeApp(Path home, String app) throws IOException {
        if (!validId(app)) throw new IOException(Tr.s("非法应用名", "Invalid app name"));
        boolean removed = false;
        Path dir = storeDir(home).resolve(app);
        if (Files.exists(dir, NOFOLLOW_LINKS)) {
            deleteTree(dir);
            removed = true;
        }
        if (app.equals(APP)) {
            Path legacy = home.resolve("." + APP + ".rpm");
            if (Files.exists(legacy, NOFOLLOW_LINKS)) {
                Files.deleteIfExists(legacy);
                removed = true;
            }
        }
        return removed;
    }

    static Decompressor nativeDecompressor(Context context) {
        return (compressor, rpmFile, payloadOffset, consumer) -> {
            File libDir = new File(context.getApplicationInfo().nativeLibraryDir);
            File work = new File(context.getCacheDir(), "rpmdec-env");
            if (!work.isDirectory() && !work.mkdirs()) throw new IOException(Tr.s("无法创建解压工作目录", "Could not create a folder for unpacking"));
            for (String name : new String[]{"ld-linux-aarch64.so.1", "rpmdec", "libc.so.6",
                    "libz.so.1", "libzstd.so.1", "liblzma.so.5", "libpthread.so.0"}) {
                File src = new File(libDir, "libsf_" + name + ".so");
                File dst = new File(work, name);
                if (!src.isFile()) {
                    if (name.equals("libpthread.so.0")) continue;
                    throw new IOException(Tr.s("缺少内置解压组件: ", "Missing built-in unpacker: ") + name);
                }
                try {
                    // Always refresh symlinks so APK upgrades (which rotate nativeLibraryDir) never leave stale links.
                    Files.deleteIfExists(dst.toPath());
                    Os.symlink(src.getPath(), dst.getPath());
                } catch (ErrnoException e) {
                    throw new IOException(Tr.s("无法链接解压器: ", "Could not link the unpacker: ") + name, e);
                }
            }
            var pb = new ProcessBuilder(new File(work, "ld-linux-aarch64.so.1").getPath(),
                    "--inhibit-cache", new File(work, "rpmdec").getPath(), compressor,
                    rpmFile.toAbsolutePath().toString(), Long.toString(payloadOffset)).directory(work);
            pb.environment().clear();
            pb.environment().put("LD_LIBRARY_PATH", work.getPath());
            Process p = pb.start();
            p.getOutputStream().close();
            IOException consumeErr = null;
            try (var is = new java.io.BufferedInputStream(p.getInputStream(), 65536)) {
                consumer.accept(is);
                byte[] drain = new byte[8192];
                while (is.read(drain) != -1) { /* drain trailing padding */ }
            } catch (IOException e) {
                consumeErr = e;
                p.destroyForcibly();
            }
            int code;
            try { code = p.waitFor(); }
            catch (InterruptedException e) {
                p.destroyForcibly();
                Thread.currentThread().interrupt();
                throw new IOException(Tr.s("RPM 解压被中断", "Unpacking the RPM was interrupted"), e);
            }
            if (consumeErr != null) throw consumeErr;
            if (code != 0) {
                String errText = "";
                try (var es = p.getErrorStream()) {
                    errText = new String(readBounded(es, 4096, ""), StandardCharsets.UTF_8).trim();
                } catch (IOException ignored) {}
                throw new IOException("RPM " + compressor + Tr.s(" 解压失败 (code=", " unpacking failed (code=") + code
                        + (errText.isEmpty() ? "" : ": " + errText) + ")");
            }
        };
    }

    static PackageInfo installRpm(Path home, InputStream source, Decompressor decompressor) throws IOException {
        if (!Files.isDirectory(home, NOFOLLOW_LINKS)) throw new IOException(Tr.s("无效的应用私有目录", "Invalid private app folder"));
        Path store = Files.createDirectories(storeDir(home));
        Path tmpRpm = store.resolve(".rpm-in-" + UUID.randomUUID().toString().substring(0, 8) + ".rpm");
        try {
            long rpmLen = 0;
            byte[] copyBuf = new byte[65536];
            try (var out = Files.newOutputStream(tmpRpm, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
                for (int n; (n = source.read(copyBuf)) != -1; ) {
                    rpmLen += n;
                    if (rpmLen > MAX_RPM_BYTES) throw new IOException(Tr.s("RPM 文件超过 2 GB 限制", "The RPM is over the 2 GB limit"));
                    out.write(copyBuf, 0, n);
                }
            }
            if (rpmLen < 112) throw new IOException(Tr.s("无效的 RPM 文件", "Invalid RPM file"));

            var tags = new HashMap<Integer, String>();
            var reqs = new ArrayList<String>();
            long payload;
            try (var raf = new java.io.RandomAccessFile(tmpRpm.toFile(), "r")) {
                if (raf.readInt() != 0xedabeedb) throw new IOException(Tr.s("不是有效的 RPM 文件", "Not a valid RPM file"));
                long sigEnd = parseHeaderEndFromFile(raf, 96, rpmLen, null, null);
                long hdrStart = (sigEnd + 7L) & ~7L;
                payload = parseHeaderEndFromFile(raf, hdrStart, rpmLen, tags, reqs);
            }

            String pkg = tags.getOrDefault(1000, "");
            String ver = tags.getOrDefault(1001, "");
            String rel = tags.getOrDefault(1002, "");
            String arch = tags.getOrDefault(1022, "");
            String format = tags.getOrDefault(1124, "cpio");
            String compressor = tags.getOrDefault(1125, "gzip");
            if (!validId(pkg) || ver.isEmpty() || rel.isEmpty()) throw new IOException(Tr.s("缺少 RPM 名称或版本信息", "The RPM has no name or version"));
            if (!arch.equals("aarch64") && !arch.equals("noarch"))
                throw new IOException(Tr.s("不支持的架构: ", "Unsupported architecture: ") + arch + Tr.s("（仅支持 aarch64 或 noarch）", " (only aarch64 and noarch work)"));
            if (!format.equals("cpio")) throw new IOException(Tr.s("不支持的 RPM 封装格式: ", "Unsupported RPM payload format: ") + format);

            Path stage = Files.createDirectories(store.resolve(".stage-" + UUID.randomUUID().toString().substring(0, 8)));
            Path root = Files.createDirectories(stage.resolve("root"));
            try {
                var bins = new ArrayList<String>();
                var desktops = new ArrayList<Path>();
                if (compressor.equals("gzip")) {
                    try (var fis = Files.newInputStream(tmpRpm)) {
                        skipFully(fis, payload);
                        try (var gz = new GZIPInputStream(new java.io.BufferedInputStream(fis, 65536), 65536)) {
                            extractCpioStream(gz, root, bins, desktops);
                        }
                    }
                } else if (compressor.equals("zstd") || compressor.equals("xz") || compressor.equals("lzma")) {
                    if (decompressor == null) throw new IOException(Tr.s("当前环境不支持 ", "This build cannot unpack ") + compressor + Tr.s(" 解压", ""));
                    decompressor.extract(compressor, tmpRpm, payload, cpioIn -> extractCpioStream(cpioIn, root, bins, desktops));
                } else {
                    throw new IOException(Tr.s("不支持的 RPM 压缩算法: ", "Unsupported RPM compression: ") + compressor);
                }

                String fullVer = sanitizeTab(ver + "-" + rel);
                if (desktops.isEmpty()) {
                    // Support component / library / plugin-only RPMs (e.g. input methods, services, QML plugins, /opt runtimes).
                    String libMeta = String.join("\t", pkg, fullVer, arch) + "\n";
                    Files.write(stage.resolve("libmeta.tsv"), libMeta.getBytes(StandardCharsets.UTF_8),
                            StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE);
                    writeReqs(stage.resolve("reqs.txt"), reqs);
                    Path dest = store.resolve(pkg);
                    if (Files.exists(dest, NOFOLLOW_LINKS)) deleteTree(dest);
                    Files.move(stage, dest);
                    return new PackageInfo(pkg, pkg, fullVer, arch, "lib", "", pkg, "");
                }
                Path chosenDesktop = desktops.get(0);
                for (Path d : desktops) {
                    if (d.getFileName().toString().equals(pkg + ".desktop")) { chosenDesktop = d; break; }
                }
                String desktopFileName = chosenDesktop.getFileName().toString();
                String appId = desktopFileName.substring(0, desktopFileName.length() - ".desktop".length());
                if (!validId(appId)) throw new IOException(Tr.s("非法的桌面入口名: ", "Invalid desktop entry name: ") + appId);

                var desktopProps = parseDesktop(chosenDesktop);
                String execLine = desktopProps.getOrDefault("Exec", "").trim();
                String displayName = sanitizeTab(desktopProps.getOrDefault("Name", appId));
                String iconName = sanitizeTab(desktopProps.getOrDefault("Icon", appId));

                String mode = null;
                String execTarget = null;
                String binCandidate = resolveBinaryCandidate(execLine, appId, pkg, bins);
                if (binCandidate != null) {
                    mode = "elf";
                    execTarget = "usr/bin/" + binCandidate;
                } else {
                    String qmlCandidate = resolveQmlCandidate(execLine, appId, pkg, root);
                    if (qmlCandidate != null) {
                        mode = "qml";
                        execTarget = qmlCandidate;
                    }
                }
                if (mode == null) throw new IOException(Tr.s("未在 RPM 中找到可运行的 ARM64 程序或 QML 入口", "The RPM has no ARM64 program or QML app to run"));

                var info = new PackageInfo(appId, pkg, fullVer, arch, mode, execTarget, displayName, iconName);
                String meta = String.join("\t", info.app, info.pkg, info.version, info.arch,
                        info.mode, info.execTarget, info.displayName, info.iconName) + "\n";
                Files.write(stage.resolve("meta.tsv"), meta.getBytes(StandardCharsets.UTF_8),
                        StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE);
                writeReqs(stage.resolve("reqs.txt"), reqs);

                Path dest = store.resolve(appId);
                if (Files.exists(dest, NOFOLLOW_LINKS)) deleteTree(dest);
                Files.move(stage, dest);
                return info;
            } catch (IOException | RuntimeException e) {
                try { deleteTree(stage); } catch (IOException suppressed) { e.addSuppressed(suppressed); }
                throw e;
            }
        } finally {
            try { Files.deleteIfExists(tmpRpm); } catch (IOException ignored) {}
        }
    }

    private static void writeReqs(Path path, List<String> reqs) throws IOException {
        if (reqs == null || reqs.isEmpty()) return;
        var seen = new java.util.LinkedHashSet<String>();
        for (String r : reqs) {
            if (r == null) continue;
            String t = r.trim();
            if (!t.isEmpty() && !t.startsWith("rpmlib(") && !t.startsWith("config(")) seen.add(t);
        }
        if (seen.isEmpty()) return;
        Files.write(path, (String.join("\n", seen) + "\n").getBytes(StandardCharsets.UTF_8),
                StandardOpenOption.CREATE, StandardOpenOption.TRUNCATE_EXISTING, StandardOpenOption.WRITE);
    }

    private static long parseHeaderEndFromFile(java.io.RandomAccessFile raf, long start, long fileLen,
                                               Map<Integer, String> tags, List<String> reqs) throws IOException {
        if (start < 0 || start + 16 > fileLen) throw new IOException(Tr.s("RPM 页头截断", "The RPM header is cut off"));
        raf.seek(start);
        byte[] intro = new byte[16];
        raf.readFully(intro);
        ByteBuffer ib = ByteBuffer.wrap(intro).order(ByteOrder.BIG_ENDIAN);
        if (ib.getInt(0) != 0x8eade801 || ib.getInt(4) != 0) throw new IOException(Tr.s("无效的 RPM 页头魔数", "Invalid RPM header magic"));
        int count = ib.getInt(8);
        int size = ib.getInt(12);
        long bodyBytes = (long) count * 16 + size;
        long end = start + 16 + bodyBytes;
        if (count < 0 || size < 0 || bodyBytes > MAX_HEADER_BYTES || end > fileLen) throw new IOException(Tr.s("RPM 页头越界", "The RPM header is out of bounds"));
        if (tags != null || reqs != null) {
            byte[] raw = new byte[(int) bodyBytes];
            raf.readFully(raw);
            ByteBuffer b = ByteBuffer.wrap(raw).order(ByteOrder.BIG_ENDIAN);
            int store = count * 16;
            for (int i = 0; i < count; i++) {
                int entry = i * 16;
                int tag = b.getInt(entry);
                int type = b.getInt(entry + 4);
                int off = b.getInt(entry + 8);
                int ecnt = b.getInt(entry + 12);
                if (tags != null && (type == 6 || type == 9) && off >= 0 && off < size) {
                    int s = store + off;
                    int e = s;
                    while (e < raw.length && raw[e] != 0) e++;
                    tags.put(tag, new String(raw, s, e - s, StandardCharsets.UTF_8));
                } else if (reqs != null && (tag == 1049 || tag == 5046) && type == 8 && off >= 0 && off < size) {
                    int s = store + off;
                    for (int k = 0; k < ecnt && s < raw.length; k++) {
                        int e = s;
                        while (e < raw.length && raw[e] != 0) e++;
                        if (e > s) {
                            String req = new String(raw, s, e - s, StandardCharsets.UTF_8);
                            if (!req.startsWith("rpmlib(")) reqs.add(req);
                        }
                        s = e + 1;
                    }
                }
            }
        }
        return end;
    }

    private static void skipFully(InputStream in, long bytes) throws IOException {
        byte[] skipBuf = new byte[8192];
        long rem = bytes;
        while (rem > 0) {
            long s = in.skip(rem);
            if (s > 0) { rem -= s; continue; }
            int n = in.read(skipBuf, 0, (int) Math.min(skipBuf.length, rem));
            if (n < 0) throw new IOException(Tr.s("RPM 数据截断", "The RPM data is cut off"));
            rem -= n;
        }
    }

    private static void readExact(InputStream in, byte[] buf, int off, int len, long[] total) throws IOException {
        int pos = 0;
        while (pos < len) {
            int n = in.read(buf, off + pos, len - pos);
            if (n < 0) throw new IOException(Tr.s("CPIO 数据截断", "The CPIO data is cut off"));
            pos += n;
            total[0] += n;
            if (total[0] > MAX_CPIO_BYTES) throw new IOException(Tr.s("解压后的 RPM 数据过大", "The unpacked RPM is too large"));
        }
    }

    private static void skipExact(InputStream in, long len, byte[] scratch, long[] total) throws IOException {
        long rem = len;
        while (rem > 0) {
            int want = (int) Math.min(scratch.length, rem);
            int n = in.read(scratch, 0, want);
            if (n < 0) throw new IOException(Tr.s("CPIO 数据截断", "The CPIO data is cut off"));
            rem -= n;
            total[0] += n;
            if (total[0] > MAX_CPIO_BYTES) throw new IOException(Tr.s("解压后的 RPM 数据过大", "The unpacked RPM is too large"));
        }
    }

    private static void extractCpioStream(InputStream cpio, Path root, List<String> bins, List<Path> desktops) throws IOException {
        byte[] hdr = new byte[110];
        byte[] buf = new byte[65536];
        long[] total = {0L};
        boolean sawTrailer = false;
        while (true) {
            int first = cpio.read();
            if (first < 0) break;
            hdr[0] = (byte) first;
            total[0] += 1;
            readExact(cpio, hdr, 1, 109, total);
            String h = ascii(hdr, 0, 110);
            if (!h.startsWith("070701") && !h.startsWith("070702")) throw new IOException(Tr.s("无效的 CPIO 头部", "Invalid CPIO header"));
            int mode = (int) Long.parseLong(h.substring(14, 22), 16);
            long size = Long.parseLong(h.substring(54, 62), 16);
            int namesize = (int) Long.parseLong(h.substring(94, 102), 16);
            if (namesize <= 0 || namesize > 65536 || size < 0) throw new IOException(Tr.s("CPIO 条目越界", "CPIO entry out of bounds"));
            byte[] nameBytes = new byte[namesize];
            readExact(cpio, nameBytes, 0, namesize, total);
            int namePad = (4 - ((110 + namesize) & 3)) & 3;
            if (namePad > 0) skipExact(cpio, namePad, buf, total);
            String rawName = new String(nameBytes, 0, namesize - 1, StandardCharsets.UTF_8);
            int dataPad = (int) ((4 - (size & 3)) & 3);
            if (rawName.equals("TRAILER!!!")) {
                if (size + dataPad > 0) skipExact(cpio, size + dataPad, buf, total);
                sawTrailer = true;
                break;
            }

            String rel = rawName;
            while (rel.startsWith("./")) rel = rel.substring(2);
            while (rel.startsWith("/")) rel = rel.substring(1);
            if (rel.isEmpty() || rel.equals(".")) {
                if (size + dataPad > 0) skipExact(cpio, size + dataPad, buf, total);
                continue;
            }
            if (rel.contains("..") || rel.contains("\\") || rel.indexOf('\0') >= 0)
                throw new IOException(Tr.s("非法的 RPM 文件路径: ", "Invalid file path in the RPM: ") + rawName);
            int kind = mode & 0170000;
            boolean allowed = rel.startsWith("usr/bin/") || rel.startsWith("usr/libexec/")
                    || rel.startsWith("usr/lib64/") || rel.startsWith("usr/lib/")
                    || rel.startsWith("usr/share/") || rel.startsWith("etc/") || rel.startsWith("opt/");
            if (kind == 0040000 || !allowed) {
                if (size + dataPad > 0) skipExact(cpio, size + dataPad, buf, total);
                continue;
            }

            Path target = root.resolve(rel).normalize();
            if (!target.startsWith(root)) throw new IOException(Tr.s("RPM 文件路径越界: ", "File path outside the app folder in the RPM: ") + rawName);
            Files.createDirectories(target.getParent());

            if (kind == 0120000) {
                if (size > 65536) throw new IOException(Tr.s("符号链接过长: ", "Symbolic link too long: ") + rel);
                byte[] linkBytes = new byte[(int) size];
                if (size > 0) readExact(cpio, linkBytes, 0, (int) size, total);
                if (dataPad > 0) skipExact(cpio, dataPad, buf, total);
                String linkTarget = new String(linkBytes, StandardCharsets.UTF_8);
                if (linkTarget.contains("\\") || linkTarget.indexOf('\0') >= 0)
                    throw new IOException(Tr.s("非法符号链接: ", "Invalid symbolic link: ") + rel);
                Path resolved = linkTarget.startsWith("/")
                        ? root.resolve(linkTarget.substring(1)).normalize()
                        : target.getParent().resolve(linkTarget).normalize();
                if (!resolved.startsWith(root)) throw new IOException(Tr.s("符号链接越界: ", "Symbolic link outside the app folder: ") + rel + " -> " + linkTarget);
                if (File.separatorChar == '/') {
                    Path relLink = target.getParent().relativize(resolved);
                    Files.deleteIfExists(target);
                    Files.createSymbolicLink(target, relLink);
                }
                continue;
            }
            if (kind != 0100000) {
                if (size + dataPad > 0) skipExact(cpio, size + dataPad, buf, total);
                continue;
            }

            boolean isBin = rel.startsWith("usr/bin/") && rel.indexOf('/', "usr/bin/".length()) < 0;
            boolean isLibexec = rel.startsWith("usr/libexec/");
            boolean isLib = rel.startsWith("usr/lib64/") || rel.startsWith("usr/lib/");
            boolean isElf = false;
            boolean skipEntry = false;
            try (var out = Files.newOutputStream(target, StandardOpenOption.CREATE, StandardOpenOption.TRUNCATE_EXISTING, StandardOpenOption.WRITE)) {
                long rem = size;
                boolean firstChunk = true;
                while (rem > 0) {
                    int want = (int) Math.min(buf.length, rem);
                    readExact(cpio, buf, 0, want, total);
                    if (firstChunk) {
                        firstChunk = false;
                        isElf = size >= 64 && want >= 20 && buf[0] == 0x7f && buf[1] == 'E'
                                && buf[2] == 'L' && buf[3] == 'F';
                        if ((isBin || isLibexec || isLib) && isElf) {
                            int machine = (buf[18] & 0xff) | ((buf[19] & 0xff) << 8);
                            if (buf[4] != 2 || buf[5] != 1 || machine != 183) {
                                if (isBin)
                                    throw new IOException(Tr.s("RPM 包含非 ARM64 可执行文件: ", "The RPM contains a program that is not ARM64: ") + rel);
                                // Skip auxiliary non-ARM64 ELFs (e.g. 32-bit droid-hybris shims in aarch64 RPMs).
                                rem -= want;
                                if (rem + dataPad > 0) skipExact(cpio, rem + dataPad, buf, total);
                                skipEntry = true;
                                break;
                            }
                        }
                    }
                    out.write(buf, 0, want);
                    rem -= want;
                }
            }
            if (skipEntry) {
                Files.deleteIfExists(target);
                continue;
            }
            if (dataPad > 0) skipExact(cpio, dataPad, buf, total);
            if (isBin || isLibexec || isLib || (mode & 0111) != 0) target.toFile().setExecutable(true, false);
            if (isBin && isElf) bins.add(rel.substring("usr/bin/".length()));
            if (rel.startsWith("usr/share/applications/") && rel.endsWith(".desktop")
                    && rel.indexOf('/', "usr/share/applications/".length()) < 0) {
                desktops.add(target);
            }
        }
        if (!sawTrailer) throw new IOException(Tr.s("RPM CPIO 缺少结束标记", "The RPM payload has no end marker"));
    }

    private static Map<String, String> parseDesktop(Path file) throws IOException {
        var map = new HashMap<String, String>();
        boolean inSection = false;
        for (String line : Files.readAllLines(file, StandardCharsets.UTF_8)) {
            String trimmed = line.trim();
            if (trimmed.isEmpty() || trimmed.startsWith("#")) continue;
            if (trimmed.startsWith("[")) {
                inSection = trimmed.equals("[Desktop Entry]");
                continue;
            }
            if (!inSection) continue;
            int eq = trimmed.indexOf('=');
            if (eq > 0) {
                String key = trimmed.substring(0, eq).trim();
                String val = trimmed.substring(eq + 1).trim();
                map.putIfAbsent(key, val);
            }
        }
        return map;
    }

    private static String resolveBinaryCandidate(String execLine, String appId, String pkg, List<String> bins) {
        if (bins.isEmpty()) return null;
        for (String token : execLine.split("\\s+")) {
            if (token.isEmpty() || token.startsWith("-") || token.startsWith("%")) continue;
            String base = token.contains("/") ? token.substring(token.lastIndexOf('/') + 1) : token;
            if (bins.contains(base)) return base;
        }
        if (bins.contains(appId)) return appId;
        if (bins.contains(pkg)) return pkg;
        return bins.size() == 1 ? bins.get(0) : null;
    }

    private static String resolveQmlCandidate(String execLine, String appId, String pkg, Path root) {
        String[] tokens = execLine.split("\\s+");
        for (int i = 0; i < tokens.length; i++) {
            String t = tokens[i];
            if (t.endsWith(".qml")) {
                String rel = t.startsWith("/") ? t.substring(1) : t;
                if (rel.startsWith("usr/share/") && !rel.contains("..") && Files.isRegularFile(root.resolve(rel)))
                    return rel;
            }
            if ((t.equals("sailfish-qml") || t.endsWith("/sailfish-qml")) && i + 1 < tokens.length) {
                String next = tokens[i + 1];
                if (validId(next)) {
                    String rel = "usr/share/" + next + "/qml/" + next + ".qml";
                    if (Files.isRegularFile(root.resolve(rel))) return rel;
                }
            }
        }
        for (String id : new String[]{appId, pkg}) {
            String rel = "usr/share/" + id + "/qml/" + id + ".qml";
            if (Files.isRegularFile(root.resolve(rel))) return rel;
            String main = "usr/share/" + id + "/qml/main.qml";
            if (Files.isRegularFile(root.resolve(main))) return main;
        }
        return null;
    }

    private static byte[] readBounded(InputStream in, int maxBytes, String errMsg) throws IOException {
        var out = new ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        int total = 0;
        for (int n; (n = in.read(buf)) != -1;) {
            total += n;
            if (total > maxBytes) throw new IOException(errMsg);
            out.write(buf, 0, n);
        }
        return out.toByteArray();
    }

    private static void deleteTree(Path dir) throws IOException {
        if (!Files.exists(dir, NOFOLLOW_LINKS)) return;
        try (var walk = Files.walk(dir)) {
            for (Path p : walk.sorted(Comparator.reverseOrder()).collect(java.util.stream.Collectors.toList())) Files.deleteIfExists(p);
        }
    }

    private static boolean validId(String s) {
        return s != null && !s.isEmpty() && !s.startsWith(".") && s.matches("[A-Za-z0-9_+.-]+");
    }

    private static String sanitizeTab(String s) {
        return s == null ? "" : s.replace('\t', ' ').replace('\r', ' ').replace('\n', ' ').trim();
    }
}
