package org.sailfishos.nativequick;

import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipInputStream;

final class DesktopFiles {
    private static final String KEYBOARD = "usr/share/maliit/plugins/com/";
    static final String XUL = "usr/lib64/xulrunner-qt5-115.40.0/";
    private static final Pattern NSS_CHECK = Pattern.compile("usr/lib64/(libfreebl3|libfreeblpriv3|libnssdbm3|libsoftokn3)\\.chk");
    private static final Pattern LOCAL_IMPORT = Pattern.compile("(?m)^import \"([a-zA-Z0-9_./-]+)\"");
    private DesktopFiles() {}

    static void unpack(InputStream stream, Path root, Path libraries) throws IOException {
        long budget = 128L << 20;
        byte[] chunk = new byte[65536];
        try (var zip = new ZipInputStream(new BufferedInputStream(stream))) {
            for (var entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                String name = entry.getName();
                if (!(name.startsWith("usr/share/") || name.startsWith("usr/lib64/qt5/") || name.startsWith("etc/dconf/db/")
                        || name.startsWith("usr/lib64/mozembedlite/") || NSS_CHECK.matcher(name).matches()
                        || name.equals(XUL + "omni.ja") || name.equals(XUL + "dependentlibs.list") || name.equals(XUL + "platform.ini")
                        || name.equals("usr/lib64/maliit/plugins/jolla-keyboard.qml"))
                        || name.contains("..") || name.contains("\\") || entry.isDirectory())
                    throw new IOException("非法资源路径: " + name);
                Path file = root.resolve(name);
                Files.createDirectories(file.getParent());
                if (name.endsWith(".so")) {
                    int n = 0;
                    for (int r; n < 16 && (r = zip.read(chunk, n, 16 - n)) > 0;) n += r;
                    String plugin = new String(chunk, 0, n, StandardCharsets.US_ASCII);
                    if (!plugin.matches("plugin[0-9]{1,4}")) throw new IOException("无效的插件编号");
                    Path target = libraries.resolve("libsf_" + plugin + ".so");
                    if (!Files.isRegularFile(target)) throw new IOException("缺少插件: " + name);
                    Files.createSymbolicLink(file, target);
                } else {
                    try (var out = Files.newOutputStream(file, java.nio.file.StandardOpenOption.CREATE_NEW)) {
                        // Qt 5.6 probes sibling QML types with POSIX stat, outside the Qt file engine.
                        boolean relocate = name.startsWith("usr/share/jolla-") || name.startsWith(KEYBOARD)
                                || name.startsWith("usr/share/voicecall-ui-jolla/") || name.startsWith("usr/share/sailfish-browser/")
                                || name.startsWith("usr/share/store-client/") || name.startsWith("usr/share/silicacomponentgallery-qt5/");
                        if (name.endsWith(".qml") && (relocate || name.startsWith("usr/share/lipstick-jolla-home-qt5/eventsview/weather/"))) {
                            String dir = file.getParent().toUri().toASCIIString();
                            out.write(("import \"" + dir + "\"\n").getBytes(StandardCharsets.UTF_8));
                            if (relocate) {
                                var bytes = new java.io.ByteArrayOutputStream();
                                for (int n; (n = zip.read(chunk)) != -1;) {
                                    budget -= n;
                                    if (budget < 0 || bytes.size() + n > 1024 * 1024) throw new IOException("QML 文件过大");
                                    bytes.write(chunk, 0, n);
                                }
                                String qml = new String(bytes.toByteArray(), StandardCharsets.UTF_8);
                                var imports = LOCAL_IMPORT.matcher(qml);
                                var relocated = new StringBuffer();
                                Path app = name.startsWith(KEYBOARD) ? root.resolve(KEYBOARD)
                                        : root.resolve(root.relativize(file).subpath(0, 3));
                                while (imports.find()) {
                                    Path path = file.getParent().resolve(imports.group(1)).normalize();
                                    if (!path.startsWith(app)) throw new IOException("QML 导入越界: " + name);
                                    imports.appendReplacement(relocated, Matcher.quoteReplacement("import \"" + path.toUri().toASCIIString() + "\""));
                                }
                                out.write(imports.appendTail(relocated).toString().getBytes(StandardCharsets.UTF_8));
                                continue;
                            }
                        }
                        for (int n; (n = zip.read(chunk)) != -1;) {
                            budget -= n;
                            if (budget < 0) throw new IOException("桌面资源过大");
                            out.write(chunk, 0, n);
                        }
                    }
                }
            }
        }
        for (String path : new String[]{"lipstick-jolla-home-qt5/compositor.qml", "lipstick-jolla-home-qt5/main.qml",
                                         "jolla-settings/settings.qml"}) {
            if (!Files.isRegularFile(root.resolve("usr/share").resolve(path))) throw new IOException("缺少资源: " + path);
        }
        // FileWatcher needs a real inotify path; the private supervisor publishes it after display negotiation.
        Path compositor = root.resolve("usr/share/lipstick-jolla-home-qt5/compositor.qml");
        String source = new String(Files.readAllBytes(compositor), StandardCharsets.UTF_8);
        String marker = "/run/systemd/boot-status/init-done";
        if (!source.contains(marker)) throw new IOException("未知的桌面启动通知路径");
        Files.write(compositor, source.replace(marker, root.resolve("init-done").toString()).getBytes(StandardCharsets.UTF_8));
    }
}
