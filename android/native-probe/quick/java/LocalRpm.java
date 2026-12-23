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

    private static final int MAX_RPM_BYTES = 192 * 1024 * 1024;
    private static final int MAX_CPIO_BYTES = 256 * 1024 * 1024;
    private static final String STORE_DIR = "local-apps";

    interface Decompressor {
        byte[] decompress(String compressor, byte[] payload, int offset, int length) throws IOException;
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
        if (!Files.isDirectory(home, NOFOLLOW_LINKS)) throw new IOException("无效的应用私有目录");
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
            if (zip != null && size > 0) {
                zip.putNextEntry(new ZipEntry(name.substring(2)));
                zip.write(cpio, data, size);
                zip.closeEntry();
            }
            pos = (data + size + 3) & ~3;
        }
        if (pos != cpio.length) throw new IOException("多余的 CPIO 数据");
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
        if (!validId(app)) throw new IOException("非法应用名");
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
        return (compressor, payload, offset, length) -> {
            File libDir = new File(context.getApplicationInfo().nativeLibraryDir);
            File work = new File(context.getCacheDir(), "rpmdec-env");
            if (!work.isDirectory() && !work.mkdirs()) throw new IOException("无法创建解压工作目录");
            for (String name : new String[]{"ld-linux-aarch64.so.1", "rpmdec", "libc.so.6",
                    "libz.so.1", "libzstd.so.1", "liblzma.so.5", "libpthread.so.0"}) {
                File src = new File(libDir, "libsf_" + name + ".so");
                File dst = new File(work, name);
                if (!src.isFile()) {
                    if (name.equals("libpthread.so.0")) continue;
                    throw new IOException("缺少内置解压组件: " + name);
                }
                try {
                    // Always refresh symlinks so APK upgrades (which rotate nativeLibraryDir) never leave stale links.
                    Files.deleteIfExists(dst.toPath());
                    Os.symlink(src.getPath(), dst.getPath());
                } catch (ErrnoException e) {
                    throw new IOException("无法链接解压器: " + name, e);
                }
            }
            var pb = new ProcessBuilder(new File(work, "ld-linux-aarch64.so.1").getPath(),
                    "--inhibit-cache", new File(work, "rpmdec").getPath(), compressor).directory(work);
            pb.environment().clear();
            pb.environment().put("LD_LIBRARY_PATH", work.getPath());
            Process p = pb.start();
            var writeErr = new IOException[1];
            var feeder = new Thread(() -> {
                try (var os = p.getOutputStream()) {
                    os.write(payload, offset, length);
                } catch (IOException e) {
                    writeErr[0] = e;
                }
            }, "RpmDecFeed");
            feeder.start();
            byte[] out;
            try (var is = p.getInputStream()) {
                out = readBounded(is, MAX_CPIO_BYTES, "解压后的 RPM 数据过大");
            } finally {
                try { feeder.join(10000); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            }
            int code;
            try { code = p.waitFor(); }
            catch (InterruptedException e) {
                p.destroyForcibly();
                Thread.currentThread().interrupt();
                throw new IOException("RPM 解压被中断", e);
            }
            if (code != 0) {
                String errText = "";
                try (var es = p.getErrorStream()) {
                    errText = new String(readBounded(es, 4096, ""), StandardCharsets.UTF_8).trim();
                } catch (IOException ignored) {}
                throw new IOException("RPM " + compressor + " 解压失败 (code=" + code
                        + (errText.isEmpty() ? "" : ": " + errText) + ")");
            }
            if (writeErr[0] != null) throw writeErr[0];
            return out;
        };
    }

    static PackageInfo installRpm(Path home, InputStream source, Decompressor decompressor) throws IOException {
        if (!Files.isDirectory(home, NOFOLLOW_LINKS)) throw new IOException("无效的应用私有目录");
        byte[] rpm = readBounded(source, MAX_RPM_BYTES, "RPM 文件超过 192 MB 限制");
        if (rpm.length < 112) throw new IOException("无效的 RPM 文件");
        ByteBuffer b = ByteBuffer.wrap(rpm).order(ByteOrder.BIG_ENDIAN);
        if (b.getInt(0) != 0xedabeedb) throw new IOException("不是有效的 RPM 文件");
        int sigEnd = parseHeaderEnd(b, 96, null, null);
        int hdrStart = (sigEnd + 7) & ~7;
        var tags = new HashMap<Integer, String>();
        var reqs = new ArrayList<String>();
        int payload = parseHeaderEnd(b, hdrStart, tags, reqs);

        String pkg = tags.getOrDefault(1000, "");
        String ver = tags.getOrDefault(1001, "");
        String rel = tags.getOrDefault(1002, "");
        String arch = tags.getOrDefault(1022, "");
        String format = tags.getOrDefault(1124, "cpio");
        String compressor = tags.getOrDefault(1125, "gzip");
        if (!validId(pkg) || ver.isEmpty() || rel.isEmpty()) throw new IOException("缺少 RPM 名称或版本信息");
        if (!arch.equals("aarch64") && !arch.equals("noarch"))
            throw new IOException("不支持的架构: " + arch + "（仅支持 aarch64 或 noarch）");
        if (!format.equals("cpio")) throw new IOException("不支持的 RPM 封装格式: " + format);

        byte[] cpio;
        if (compressor.equals("gzip")) {
            try (var gz = new GZIPInputStream(new ByteArrayInputStream(rpm, payload, rpm.length - payload))) {
                cpio = readBounded(gz, MAX_CPIO_BYTES, "解压后的 RPM 数据过大");
            }
        } else if (compressor.equals("zstd") || compressor.equals("xz") || compressor.equals("lzma")) {
            if (decompressor == null) throw new IOException("当前环境不支持 " + compressor + " 解压");
            cpio = decompressor.decompress(compressor, rpm, payload, rpm.length - payload);
        } else {
            throw new IOException("不支持的 RPM 压缩算法: " + compressor);
        }

        Path store = Files.createDirectories(storeDir(home));
        Path stage = Files.createDirectories(store.resolve(".stage-" + UUID.randomUUID().toString().substring(0, 8)));
        Path root = Files.createDirectories(stage.resolve("root"));
        try {
            var bins = new ArrayList<String>();
            var desktops = new ArrayList<Path>();
            extractCpio(cpio, root, bins, desktops);
            String fullVer = sanitizeTab(ver + "-" + rel);
            if (desktops.isEmpty()) {
                // Support component / library / plugin-only RPMs (e.g. input methods, services, QML plugins).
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
            if (!validId(appId)) throw new IOException("非法的桌面入口名: " + appId);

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
            if (mode == null) throw new IOException("未在 RPM 中找到可运行的 ARM64 程序或 QML 入口");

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

    private static int parseHeaderEnd(ByteBuffer b, int start, Map<Integer, String> tags, List<String> reqs) throws IOException {
        if (start < 0 || start + 16 > b.limit()) throw new IOException("RPM 页头截断");
        if (b.getInt(start) != 0x8eade801 || b.getInt(start + 4) != 0) throw new IOException("无效的 RPM 页头魔数");
        int count = b.getInt(start + 8);
        int size = b.getInt(start + 12);
        long store = (long) start + 16 + (long) count * 16;
        long end = store + size;
        if (count < 0 || size < 0 || end > b.limit()) throw new IOException("RPM 页头越界");
        if (tags != null || reqs != null) {
            byte[] raw = b.array();
            for (int i = 0; i < count; i++) {
                int entry = start + 16 + i * 16;
                int tag = b.getInt(entry);
                int type = b.getInt(entry + 4);
                int off = b.getInt(entry + 8);
                int ecnt = b.getInt(entry + 12);
                if (tags != null && (type == 6 || type == 9) && off >= 0 && off < size) {
                    int s = (int) store + off;
                    int e = s;
                    while (e < (int) end && raw[e] != 0) e++;
                    tags.put(tag, new String(raw, s, e - s, StandardCharsets.UTF_8));
                } else if (reqs != null && (tag == 1049 || tag == 5046) && type == 8 && off >= 0 && off < size) {
                    int s = (int) store + off;
                    for (int k = 0; k < ecnt && s < (int) end; k++) {
                        int e = s;
                        while (e < (int) end && raw[e] != 0) e++;
                        if (e > s) {
                            String req = new String(raw, s, e - s, StandardCharsets.UTF_8);
                            if (!req.startsWith("rpmlib(")) reqs.add(req);
                        }
                        s = e + 1;
                    }
                }
            }
        }
        return (int) end;
    }

    private static void extractCpio(byte[] cpio, Path root, List<String> bins, List<Path> desktops) throws IOException {
        int pos = 0;
        boolean sawTrailer = false;
        while (pos + 110 <= cpio.length) {
            String h = ascii(cpio, pos, 110);
            if (!h.startsWith("070701") && !h.startsWith("070702")) throw new IOException("无效的 CPIO 头部");
            int mode = (int) Long.parseLong(h.substring(14, 22), 16);
            int size = (int) Long.parseLong(h.substring(54, 62), 16);
            int namesize = (int) Long.parseLong(h.substring(94, 102), 16);
            if (namesize <= 0 || size < 0 || pos + 110 + namesize > cpio.length) throw new IOException("CPIO 条目越界");
            String rawName = new String(cpio, pos + 110, namesize - 1, StandardCharsets.UTF_8);
            int data = (pos + 110 + namesize + 3) & ~3;
            if ((long) data + size > cpio.length) throw new IOException("CPIO 数据截断");
            pos = (data + size + 3) & ~3;
            if (rawName.equals("TRAILER!!!")) { sawTrailer = true; break; }

            String rel = rawName;
            while (rel.startsWith("./")) rel = rel.substring(2);
            while (rel.startsWith("/")) rel = rel.substring(1);
            if (rel.isEmpty() || rel.equals(".")) continue;
            if (rel.contains("..") || rel.contains("\\") || rel.indexOf('\0') >= 0)
                throw new IOException("非法的 RPM 文件路径: " + rawName);
            int kind = mode & 0170000;
            if (kind == 0040000) continue; // directory
            if (!(rel.startsWith("usr/bin/") || rel.startsWith("usr/libexec/") || rel.startsWith("usr/lib64/")
                    || rel.startsWith("usr/lib/") || rel.startsWith("usr/share/") || rel.startsWith("etc/"))) continue;

            Path target = root.resolve(rel).normalize();
            if (!target.startsWith(root)) throw new IOException("RPM 文件路径越界: " + rawName);
            Files.createDirectories(target.getParent());

            if (kind == 0120000) {
                String linkTarget = new String(cpio, data, size, StandardCharsets.UTF_8);
                if (linkTarget.contains("\\") || linkTarget.indexOf('\0') >= 0)
                    throw new IOException("非法符号链接: " + rel);
                Path resolved = linkTarget.startsWith("/")
                        ? root.resolve(linkTarget.substring(1)).normalize()
                        : target.getParent().resolve(linkTarget).normalize();
                if (!resolved.startsWith(root)) throw new IOException("符号链接越界: " + rel + " -> " + linkTarget);
                if (File.separatorChar == '/') {
                    Path relLink = target.getParent().relativize(resolved);
                    Files.deleteIfExists(target);
                    Files.createSymbolicLink(target, relLink);
                }
                continue;
            }
            if (kind != 0100000) continue;

            boolean isBin = rel.startsWith("usr/bin/") && rel.indexOf('/', "usr/bin/".length()) < 0;
            boolean isLibexec = rel.startsWith("usr/libexec/");
            boolean isLib = rel.startsWith("usr/lib64/") || rel.startsWith("usr/lib/");
            boolean isElf = size >= 64 && cpio[data] == 0x7f && cpio[data + 1] == 'E'
                    && cpio[data + 2] == 'L' && cpio[data + 3] == 'F';
            if ((isBin || isLibexec || isLib) && isElf) {
                int machine = (cpio[data + 18] & 0xff) | ((cpio[data + 19] & 0xff) << 8);
                if (cpio[data + 4] != 2 || cpio[data + 5] != 1 || machine != 183)
                    throw new IOException("RPM 包含非 ARM64 可执行文件: " + rel);
            }
            try (var out = Files.newOutputStream(target, StandardOpenOption.CREATE, StandardOpenOption.TRUNCATE_EXISTING, StandardOpenOption.WRITE)) {
                out.write(cpio, data, size);
            }
            if (isBin || isLibexec || isLib || (mode & 0111) != 0) target.toFile().setExecutable(true, false);
            if (isBin && isElf) bins.add(rel.substring("usr/bin/".length()));
            if (rel.startsWith("usr/share/applications/") && rel.endsWith(".desktop")
                    && rel.indexOf('/', "usr/share/applications/".length()) < 0) {
                desktops.add(target);
            }
        }
        if (!sawTrailer) throw new IOException("RPM CPIO 缺少结束标记");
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
