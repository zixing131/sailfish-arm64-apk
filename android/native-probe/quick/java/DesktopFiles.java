package org.sailfishos.nativequick;

import java.io.BufferedInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

final class DesktopFiles {
    private static final String KEYBOARD = "usr/share/maliit/plugins/com/";
    static final String XUL = "usr/lib64/xulrunner-qt5-115.40.0/";
    private static final Pattern NSS_CHECK = Pattern.compile("usr/lib64/(libfreebl3|libfreeblpriv3|libnssdbm3|libsoftokn3)\\.chk");
    private static final Pattern LOCAL_IMPORT = Pattern.compile("(?m)^import \"([a-zA-Z0-9_./-]+)\"");
    private static final Pattern ANY_STRING_IMPORT = Pattern.compile("(?m)^(\\s*import\\s+)\"([^\"]+)\"");

    private static String relocateLocalQml(Path root, Path dst, Path qmlBase, String qml) {
        var imports = ANY_STRING_IMPORT.matcher(qml);
        var relocated = new StringBuffer();
        while (imports.find()) {
            String prefix = imports.group(1);
            String rawImp = imports.group(2);
            String replacement;
            if (rawImp.startsWith("file:///usr/") || rawImp.startsWith("file:///etc/")) {
                Path abs = root.resolve(rawImp.substring(8)).normalize();
                replacement = prefix + "\"" + abs.toUri().toASCIIString() + "\"";
            } else if (rawImp.startsWith("file:/usr/") || rawImp.startsWith("file:/etc/")) {
                Path abs = root.resolve(rawImp.substring(6)).normalize();
                replacement = prefix + "\"" + abs.toUri().toASCIIString() + "\"";
            } else if (rawImp.startsWith("/usr/") || rawImp.startsWith("/etc/")) {
                Path abs = root.resolve(rawImp.substring(1)).normalize();
                replacement = prefix + "\"" + abs.toUri().toASCIIString() + "\"";
            } else if (rawImp.contains("://") || rawImp.startsWith("file:") || rawImp.startsWith("qrc:") || rawImp.startsWith("/")) {
                replacement = imports.group(0);
            } else {
                Path target = dst.getParent().resolve(rawImp).normalize();
                replacement = target.startsWith(qmlBase)
                        ? (prefix + "\"" + target.toUri().toASCIIString() + "\"")
                        : imports.group(0);
            }
            imports.appendReplacement(relocated, Matcher.quoteReplacement(replacement));
        }
        String header = "import \"" + dst.getParent().toUri().toASCIIString() + "\"\n";
        String body = imports.appendTail(relocated).toString();
        var pragma = Pattern.compile("(?m)^\\s*pragma\\s+[^\\r\\n]+\\r?\\n?").matcher(body);
        int insertPos = 0;
        while (pragma.find()) insertPos = pragma.end();
        return insertPos > 0 ? (body.substring(0, insertPos) + header + body.substring(insertPos)) : (header + body);
    }
    private DesktopFiles() {}

    /**
     * Ensures {@code dir} exists as a real writable directory under {@code root}. If any ancestor
     * between {@code root} and {@code dir} is a symlink to a static-cache directory, materializes it
     * in place as a real directory containing symlinks to its original children so subsequent writes
     * or subdirectories never throw FileAlreadyExistsException or pollute the static cache.
     */
    static void ensureRealDir(Path root, Path dir) throws IOException {
        Path normRoot = root.normalize();
        Path normDir = dir.normalize();
        if (!normDir.startsWith(normRoot)) {
            Files.createDirectories(normDir);
            return;
        }
        Path cur = normRoot;
        Path rel = normRoot.relativize(normDir);
        for (int i = 0; i < rel.getNameCount(); i++) {
            String part = rel.getName(i).toString();
            if (part.isEmpty() || part.equals(".")) continue;
            cur = cur.resolve(part);
            if (Files.isSymbolicLink(cur)) {
                Path target = cur.toRealPath();
                if (Files.isDirectory(target)) {
                    Files.delete(cur);
                    Files.createDirectory(cur);
                    try (var list = Files.list(target)) {
                        for (Path child : list.collect(java.util.stream.Collectors.toList())) {
                            Path dst = cur.resolve(child.getFileName());
                            if (!Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS))
                                Files.createSymbolicLink(dst, child);
                        }
                    }
                } else {
                    Files.delete(cur);
                    Files.createDirectory(cur);
                }
            } else if (!Files.exists(cur, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                Files.createDirectory(cur);
            }
        }
    }

    private static String patchBrowserAsset(String name, String txt) {
        if (name.endsWith("prefs.js")) {
            if (!txt.contains("general.useragent.override")) {
                txt += "\nuser_pref(\"general.useragent.override\", \"Mozilla/5.0 (Android 13; Mobile; rv:115.0) Gecko/115.0 Firefox/115.0\");\n";
            }
            if (!txt.contains("media.ffmpeg.enabled")) {
                txt += "user_pref(\"media.ffmpeg.enabled\", true);\n"
                        + "user_pref(\"media.mp4.enabled\", true);\n"
                        + "user_pref(\"media.mediasource.enabled\", true);\n"
                        + "user_pref(\"media.mediasource.mp4.enabled\", true);\n"
                        + "user_pref(\"media.rdd-process.enabled\", false);\n";
            }
            if (!txt.contains("gfx.webrender.program-binary-disk")) {
                txt += "user_pref(\"gfx.webrender.all\", true);\n"
                        + "user_pref(\"gfx.webrender.enabled\", true);\n"
                        + "user_pref(\"gfx.webrender.software\", false);\n"
                        + "user_pref(\"gfx.webrender.pbo-uploads\", true);\n"
                        + "user_pref(\"gfx.webrender.precache-shaders\", true);\n"
                        + "user_pref(\"gfx.webrender.program-binary-disk\", true);\n"
                        + "user_pref(\"gfx.webrender.allow-partial-present-buffer-age\", true);\n"
                        + "user_pref(\"layers.acceleration.force-enabled\", true);\n"
                        + "user_pref(\"gfx.vsync.compositor.unobserve-count\", 10);\n"
                        + "user_pref(\"nglayout.initialpaint.delay\", 0);\n";
            }
            return txt;
        }
        txt = txt.replace(
                "let tab = UserAgent.getTabForWindow(aSubject);\n        if (tab) {\n          tab.desktopMode = (aData === \"true\");\n        }",
                "let tab = UserAgent.getTabForWindow(aSubject);\n        if (!tab && UserAgent._tabs.length > 0) tab = UserAgent._tabs[UserAgent._tabs.length - 1];\n        if (tab) {\n          tab.desktopMode = (aData === \"true\");\n          UserAgent.applyMode(tab.desktopMode);\n        }"
        );
        txt = txt.replace(
                "this.DESKTOP_UA = \"Mozilla/5.0 (X11; Linux x86_64; rv:\" + version + \") Gecko/20100101 Firefox/\" + version;",
                "this.DESKTOP_UA = \"Mozilla/5.0 (X11; Linux x86_64; rv:\" + version + \") Gecko/20100101 Firefox/\" + version;\n    this.MOBILE_UA = \"Mozilla/5.0 (Android 13; Mobile; rv:\" + version + \") Gecko/\" + version + \" Firefox/\" + version;\n    this._activeDesktopMode = false;\n    this.applyMode = function(isDesktop) {\n      this._activeDesktopMode = !!isDesktop;\n      try {\n        let ua = isDesktop ? this.DESKTOP_UA : this.MOBILE_UA;\n        Services.prefs.setCharPref(PREF_OVERRIDE, ua);\n        this._customUA = ua;\n      } catch (e) {}\n    };\n    this.applyMode(false);"
        );
        txt = txt.replace(
                "  getDefaultUserAgent : function ua_getDefaultUserAgent() {\n    if (this._customUA) {\n      return this._customUA;\n    } else if (this.userAgent) {\n      return this.userAgent;\n    }\n    return this.DESKTOP_UA;\n  },",
                "  getDefaultUserAgent : function ua_getDefaultUserAgent() {\n    if (this._activeDesktopMode) return this.DESKTOP_UA;\n    if (this._customUA && this._customUA !== this.DESKTOP_UA && this._customUA.indexOf(\"X11; Linux\") === -1) {\n      return this._customUA;\n    }\n    return this.MOBILE_UA || \"Mozilla/5.0 (Android 13; Mobile; rv:115.0) Gecko/115.0 Firefox/115.0\";\n  },"
        );
        txt = txt.replace(
                "      if (tabs[i].contentWindow == aWindow) {",
                "      if (tabs[i].contentWindow == aWindow || (aWindow && aWindow.top == tabs[i].contentWindow)) {"
        );
        txt = txt.replace(
                "    let tab = this.getTabForWindow(channelWindow);",
                "    let tab = this.getTabForWindow(channelWindow) || (this._tabs.length === 1 ? this._tabs[0] : null);"
        );
        return txt;
    }

    private static void extract(InputStream stream, Path root, Path libraries, String appId) throws IOException {
        long budget = appId == null ? 480L << 20 : 1L << 20;
        byte[] chunk = new byte[65536];
        try (var zip = new ZipInputStream(new BufferedInputStream(stream))) {
            for (var entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                String name = entry.getName();
                if (appId != null && (name.endsWith(".so") || !(name.startsWith("usr/share/" + appId + "/")
                        || name.equals("usr/share/applications/" + appId + ".desktop")
                        || (name.startsWith("usr/share/icons/hicolor/") && name.endsWith("/apps/" + appId + ".png")))))
                    throw new IOException("软件包资源超出应用目录");
                if (!(name.startsWith("usr/share/") || name.startsWith("usr/lib64/qt5/") || name.startsWith("etc/dconf/db/")
                        || name.startsWith("usr/lib64/mozembedlite/") || name.startsWith("usr/lib64/python3.11/")
                        || name.startsWith("usr/lib64/girepository-1.0/") || NSS_CHECK.matcher(name).matches()
                        || name.equals(XUL + "omni.ja") || name.equals(XUL + "dependentlibs.list") || name.equals(XUL + "platform.ini")
                        || name.equals("usr/lib64/maliit/plugins/jolla-keyboard.qml"))
                        || name.contains("..") || name.contains("\\") || entry.isDirectory())
                    throw new IOException("非法资源路径: " + name);
                Path file = root.resolve(name);
                ensureRealDir(root, file.getParent());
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
                        boolean relocate = appId != null || name.startsWith("usr/share/jolla-") || name.startsWith(KEYBOARD)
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
                                if (name.equals("usr/share/sailfish-browser/shared/WebView.qml")) {
                                    qml = qml.replace(
                                            "            Component.onCompleted: {\n                addMessageListener(\"Content:SelectionRange\")",
                                            "            onDesktopModeChanged: {\n                var mr = Math.max(2.0, Math.round((Math.min(Screen.width, Screen.height) / 390.0) * 100) / 100)\n                WebEngineSettings.pixelRatio = desktopMode ? Math.max(1.0, Math.round((Math.min(Screen.width, Screen.height) / 980.0) * 100) / 100) : mr\n            }\n            Component.onCompleted: {\n                var mr = Math.max(2.0, Math.round((Math.min(Screen.width, Screen.height) / 390.0) * 100) / 100)\n                WebEngineSettings.pixelRatio = desktopMode ? Math.max(1.0, Math.round((Math.min(Screen.width, Screen.height) / 980.0) * 100) / 100) : mr\n                addMessageListener(\"Content:SelectionRange\")"
                                    );
                                }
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
                        if (name.equals("usr/share/sailfish-browser/data/prefs.js")
                                || name.equals("usr/lib64/mozembedlite/components/UserAgentOverrideHelper.js")) {
                            var bytes = new java.io.ByteArrayOutputStream();
                            for (int n; (n = zip.read(chunk)) != -1;) {
                                budget -= n;
                                if (budget < 0) throw new IOException("桌面资源过大");
                                bytes.write(chunk, 0, n);
                            }
                            String txt = patchBrowserAsset(name, new String(bytes.toByteArray(), StandardCharsets.UTF_8));
                            out.write(txt.getBytes(StandardCharsets.UTF_8));
                            continue;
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
    }

    static final String MEECALC = "harbour-meecalc";
    static final String SAILFISHCLUB = "harbour-sailfishclub-repo";
    static void bind(Path root, String app, String version, Path executable, byte[] assets) throws IOException {
        if (!app.equals(MEECALC) && !app.equals(SAILFISHCLUB) && !app.equals(LocalRpm.APP)) throw new IOException("不支持的软件包");
        extract(new java.io.ByteArrayInputStream(assets), root, null, app);
        Path high = root.resolve("usr/share/icons/hicolor/172x172/apps/" + app + ".png");
        Path icon = Files.isRegularFile(high) ? high : root.resolve("usr/share/icons/hicolor/86x86/apps/" + app + ".png");
        if (!Files.isRegularFile(icon) || !Files.isRegularFile(root.resolve("usr/share/applications/" + app + ".desktop")))
            throw new IOException("缺少图标或启动入口");
        Path themeIcon = root.resolve("usr/share/themes/sailfish-default/silica/z2.0/icons/" + app + ".png");
        Files.createDirectories(themeIcon.getParent());
        Files.createSymbolicLink(themeIcon, icon);
        Path binary = root.resolve(app);
        if (!Files.exists(binary, java.nio.file.LinkOption.NOFOLLOW_LINKS))
            Files.createSymbolicLink(binary, executable);
        Files.write(root.resolve("usr/share/sailfish-native/applications.tsv"),
                (app + "\t" + app + "\t" + version + "\n").getBytes(StandardCharsets.US_ASCII), java.nio.file.StandardOpenOption.APPEND);
    }

    private static void bindHelperBinsAndEtc(Path root, Path pkgRoot) throws IOException {
        Path srcBin = pkgRoot.resolve("usr/bin");
        if (Files.isDirectory(srcBin, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            Path dstBin = root.resolve("bin");
            ensureRealDir(root, dstBin);
            try (var files = Files.list(srcBin)) {
                for (Path src : files.collect(java.util.stream.Collectors.toList())) {
                    if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    Path dst = dstBin.resolve(src.getFileName());
                    if (Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    if (!Files.isSymbolicLink(src)) {
                        try { android.system.Os.chmod(src.toString(), 0755); } catch (Throwable ignored) {}
                    }
                    if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                    else Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                }
            }
        }
        Path srcLibexec = pkgRoot.resolve("usr/libexec");
        if (Files.isDirectory(srcLibexec, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            try (var walk = Files.walk(srcLibexec)) {
                for (Path src : walk.collect(java.util.stream.Collectors.toList())) {
                    if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    Path rel = pkgRoot.relativize(src);
                    Path dst = root.resolve(rel);
                    ensureRealDir(root, dst.getParent());
                    Files.deleteIfExists(dst);
                    if (!Files.isSymbolicLink(src)) {
                        try { android.system.Os.chmod(src.toString(), 0755); } catch (Throwable ignored) {}
                    }
                    if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                    else Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                }
            }
        }
        Path srcEtc = pkgRoot.resolve("etc");
        if (Files.isDirectory(srcEtc, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            try (var walk = Files.walk(srcEtc)) {
                for (Path src : walk.collect(java.util.stream.Collectors.toList())) {
                    if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    Path rel = pkgRoot.relativize(src);
                    Path dst = root.resolve(rel);
                    ensureRealDir(root, dst.getParent());
                    if (Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                    else Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                }
            }
        }
        Path srcOpt = pkgRoot.resolve("opt");
        if (Files.isDirectory(srcOpt, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            Path dstOpt = root.resolve("opt");
            ensureRealDir(root, dstOpt);
            linkOptTree(srcOpt, dstOpt);
        }
    }

    static void linkOptTree(Path srcDir, Path dstDir) throws IOException {
        if (java.io.File.separatorChar != '/') return;
        Files.createDirectories(dstDir);
        try (var list = Files.list(srcDir)) {
            for (Path src : list.collect(java.util.stream.Collectors.toList())) {
                Path dst = dstDir.resolve(src.getFileName());
                if (!Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                    Files.createSymbolicLink(dst, src);
                    continue;
                }
                if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                    if (Files.isSymbolicLink(dst)) {
                        Path prev = Files.readSymbolicLink(dst);
                        if (!prev.isAbsolute()) prev = dst.getParent().resolve(prev).normalize();
                        if (prev.equals(src)) continue;
                        if (Files.isDirectory(prev, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                            Files.delete(dst);
                            Files.createDirectories(dst);
                            try (var prevList = Files.list(prev)) {
                                for (Path p : prevList.collect(java.util.stream.Collectors.toList())) {
                                    Files.createSymbolicLink(dst.resolve(p.getFileName()), p);
                                }
                            }
                            linkOptTree(src, dst);
                        }
                    } else if (Files.isDirectory(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                        linkOptTree(src, dst);
                    }
                }
            }
        }
    }

    static void syncMaliitHandlerLinks(Path root) {
        if (java.io.File.separatorChar != '/') return;
        Path jollaDir = root.resolve("usr/share/maliit/plugins/com/jolla");
        Path layoutsDir = jollaDir.resolve("layouts");
        Path handlersDir = jollaDir.resolve("handlers");
        if (!Files.isDirectory(layoutsDir)) return;
        try (var files = Files.list(layoutsDir)) {
            for (Path conf : files.collect(java.util.stream.Collectors.toList())) {
                if (!conf.getFileName().toString().endsWith(".conf")) continue;
                for (String raw : Files.readAllLines(conf, StandardCharsets.UTF_8)) {
                    String line = raw.trim();
                    if (!line.startsWith("handler=")) continue;
                    String h = line.substring(8).trim();
                    if (h.isEmpty() || h.contains("/") || h.contains("..")) continue;
                    Path hDst = handlersDir.resolve(h);
                    if (Files.exists(hDst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    if (Files.exists(jollaDir.resolve(h))) {
                        ensureRealDir(root, handlersDir);
                        Files.createSymbolicLink(hDst, java.nio.file.Paths.get("../" + h));
                    }
                }
            }
        } catch (Throwable ignored) {}
    }

    static void bindLibraryPackages(Path root, Path localAppsDir) throws IOException {
        if (!Files.isDirectory(localAppsDir, java.nio.file.LinkOption.NOFOLLOW_LINKS)) return;
        int libCount = 0;
        try (var dirs = Files.list(localAppsDir)) {
            for (Path dir : dirs.sorted().collect(java.util.stream.Collectors.toList())) {
                String name = dir.getFileName().toString();
                if (name.startsWith(".") || !Files.isDirectory(dir, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                if (Files.isRegularFile(dir.resolve("meta.tsv"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                Path pkgRoot = dir.resolve("root");
                if (!Files.isDirectory(pkgRoot, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                try {
                    libCount += bindSharedLibs(root, pkgRoot);
                    bindHelperBinsAndEtc(root, pkgRoot);
                    Path srcShare = pkgRoot.resolve("usr/share");
                    if (Files.isDirectory(srcShare, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                        try (var walk = Files.walk(srcShare)) {
                            for (Path src : walk.collect(java.util.stream.Collectors.toList())) {
                                if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                                Path rel = pkgRoot.relativize(src);
                                Path dst = root.resolve(rel);
                                String relUnix = rel.toString().replace('\\', '/');
                                if (relUnix.startsWith("usr/share/applications/") && relUnix.endsWith(".desktop")) continue;
                                ensureRealDir(root, dst.getParent());
                                Path qmlBase = qmlRelocationRoot(root, name, relUnix);
                                if (Files.isSymbolicLink(src)) {
                                    Files.deleteIfExists(dst);
                                    Files.createSymbolicLink(dst, Files.readSymbolicLink(src));
                                } else if (qmlBase != null) {
                                    String content = relocateLocalQml(root, dst, qmlBase,
                                            new String(Files.readAllBytes(src), StandardCharsets.UTF_8));
                                    Files.write(dst, content.getBytes(StandardCharsets.UTF_8),
                                            java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING);
                                } else if (!Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                                    if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                                    else Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                                }
                            }
                        }
                    }
                    if (name.equals("_shared-libs")) {
                        Path pkgsTsv = dir.resolve("pkgs.tsv");
                        if (Files.isRegularFile(pkgsTsv, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                            Path tsv = root.resolve("usr/share/sailfish-native/applications.tsv");
                            var lines = Files.isRegularFile(tsv)
                                    ? new java.util.ArrayList<>(Files.readAllLines(tsv, StandardCharsets.US_ASCII))
                                    : new java.util.ArrayList<String>();
                            boolean changed = false;
                            for (String ln : Files.readAllLines(pkgsTsv, StandardCharsets.UTF_8)) {
                                String[] cols = ln.trim().split("\t", -1);
                                if (cols.length >= 3 && !cols[0].isEmpty()) {
                                    String prefix = cols[0] + "\t";
                                    if (lines.stream().noneMatch(l -> l.startsWith(prefix))) {
                                        lines.add(cols[0] + "\t" + cols[0] + "\t" + cols[1] + "\t" + cols[2]);
                                        changed = true;
                                    }
                                }
                            }
                            if (changed) {
                                Files.write(tsv, (String.join("\n", lines) + "\n").getBytes(StandardCharsets.US_ASCII),
                                        java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING);
                            }
                        }
                    }
                    Path libMeta = dir.resolve("libmeta.tsv");
                    if (!Files.isRegularFile(libMeta, java.nio.file.LinkOption.NOFOLLOW_LINKS) && !name.equals("_shared-libs")) {
                        Files.write(libMeta, (name + "\t0\taarch64\n").getBytes(StandardCharsets.UTF_8),
                                java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING);
                    }
                    if (Files.isRegularFile(libMeta, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                        String line = new String(Files.readAllBytes(libMeta), StandardCharsets.UTF_8).replaceAll("[\\r\\n]+$", "");
                        String[] cols = line.split("\t", -1);
                        if (cols.length >= 3 && !cols[0].isEmpty()) {
                            Path tsv = root.resolve("usr/share/sailfish-native/applications.tsv");
                            var lines = Files.isRegularFile(tsv) ? new java.util.ArrayList<>(Files.readAllLines(tsv, StandardCharsets.US_ASCII))
                                    : new java.util.ArrayList<String>();
                            lines.removeIf(l -> l.startsWith(cols[0] + "\t"));
                            lines.add(cols[0] + "\t" + cols[0] + "\t" + cols[1] + "\t" + cols[2]);
                            Files.write(tsv, (String.join("\n", lines) + "\n").getBytes(StandardCharsets.US_ASCII),
                                    java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING);
                        }
                    }
                } catch (Exception e) {
                    android.util.Log.w(QuickActivity.TAG, "加载本地组件失败 " + name + ": " + e);
                }
            }
        }
        syncMaliitHandlerLinks(root);
        if (libCount > 0) android.util.Log.i(QuickActivity.TAG, "SFOS_SHARED_LIBS=" + libCount);
    }

    static int bindSharedLibs(Path root, Path sharedRoot) throws IOException {
        if (!Files.isDirectory(sharedRoot, java.nio.file.LinkOption.NOFOLLOW_LINKS)) return 0;
        int count = 0;
        for (String libDirName : new String[]{"usr/lib64", "usr/lib"}) {
            Path srcLib = sharedRoot.resolve(libDirName);
            if (!Files.isDirectory(srcLib, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
            try (var files = Files.list(srcLib)) {
                for (Path src : files.collect(java.util.stream.Collectors.toList())) {
                    if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    String fn = src.getFileName().toString();
                    Path dst = root.resolve(fn);
                    if (Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    if (java.io.File.separatorChar == '/') { Files.createSymbolicLink(dst, src); count++; }
                }
            }
            try (var subDirs = Files.list(srcLib)) {
                for (Path srcSub : subDirs.collect(java.util.stream.Collectors.toList())) {
                    if (!Files.isDirectory(srcSub, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    String dn = srcSub.getFileName().toString();
                    if (dn.equals(".build-id") || dn.equals("pkgconfig") || dn.equals("cmake")) continue;
                    boolean privateLibDir = !(dn.equals("qt5") || dn.equals("gstreamer-1.0") || dn.equals("maliit")
                            || dn.equals("python3.11") || dn.equals("gio") || dn.equals("gdk-pixbuf-2.0")
                            || dn.equals("girepository-1.0") || dn.equals("mozembedlite") || dn.equals("systemd")
                            || dn.startsWith("xulrunner"));
                    try (var walk = Files.walk(srcSub)) {
                        for (Path src : walk.collect(java.util.stream.Collectors.toList())) {
                            if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                            Path rel = srcLib.relativize(src);
                            Path dst = root.resolve("usr/lib64").resolve(rel);
                            if (!Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                                ensureRealDir(root, dst.getParent());
                                if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                            }
                            if (privateLibDir) {
                                String fn = src.getFileName().toString();
                                Path top = root.resolve(fn);
                                if (fn.contains(".so") && !Files.exists(top, java.nio.file.LinkOption.NOFOLLOW_LINKS)
                                        && java.io.File.separatorChar == '/') {
                                    Files.createSymbolicLink(top, src);
                                    count++;
                                }
                            }
                        }
                    }
                }
            }
        }
        return count;
    }

    private static Path qmlRelocationRoot(Path root, String appId, String relUnix) {
        if (!relUnix.endsWith(".qml")) return null;
        if (relUnix.startsWith("usr/share/" + appId + "/")) return root.resolve("usr/share").resolve(appId);
        if (relUnix.startsWith("usr/share/maliit/plugins/")) return root.resolve("usr/share/maliit/plugins");
        if (relUnix.startsWith("usr/share/jolla-settings/")) return root.resolve("usr/share/jolla-settings");
        if (relUnix.startsWith("usr/share/nemo-transferengine/")) return root.resolve("usr/share/nemo-transferengine");
        return null;
    }

    static void bindLocalApp(Path root, LocalRpm.PackageInfo info, Path appRoot) throws IOException {
        Path srcShare = appRoot.resolve("usr/share");
        if (Files.isDirectory(srcShare, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            try (var walk = Files.walk(srcShare)) {
                for (Path src : walk.collect(java.util.stream.Collectors.toList())) {
                    if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    Path rel = appRoot.relativize(src);
                    Path dst = root.resolve(rel);
                    ensureRealDir(root, dst.getParent());
                    String relUnix = rel.toString().replace('\\', '/');
                    Path qmlBase = qmlRelocationRoot(root, info.app, relUnix);
                    if (Files.isSymbolicLink(src)) {
                        Files.deleteIfExists(dst);
                        Files.createSymbolicLink(dst, Files.readSymbolicLink(src));
                    } else if (qmlBase != null) {
                        String content = relocateLocalQml(root, dst, qmlBase,
                                new String(Files.readAllBytes(src), StandardCharsets.UTF_8));
                        if (content.contains("container.width / 5 * 3")
                                && content.contains("container.contentX - container.originX === container.panelWidth")) {
                            // Fractional widths (e.g. 1216 / 5 * 3 = 729.6) never equal integer-snapped contentX,
                            // leaving the panel overlay MouseArea enabled forever and blocking all taps/scrolls.
                            content = content.replace("property real panelWidth: container.width / 5 * 3",
                                    "property real panelWidth: Math.round(container.width / 5 * 3)");
                            content = content.replace("readonly property bool closed: container.contentX - container.originX === container.panelWidth",
                                    "readonly property bool closed: Math.abs((container.contentX - container.originX) - container.panelWidth) < 1");
                        }
                        Files.write(dst, content.getBytes(StandardCharsets.UTF_8),
                                java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING);
                    } else if (relUnix.equals("usr/share/applications/" + info.app + ".desktop")) {
                        Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                    } else if (relUnix.startsWith("usr/share/applications/") && relUnix.endsWith(".desktop")) {
                        continue;
                    } else {
                        Files.deleteIfExists(dst);
                        if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                        else Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                        String lower = relUnix.toLowerCase(java.util.Locale.ROOT);
                        if (lower.endsWith(".ttf") || lower.endsWith(".otf")) {
                            Path appFonts = root.resolve("usr/share/fonts/app-fonts");
                            ensureRealDir(root, appFonts);
                            Path fontDst = appFonts.resolve(info.app + "-" + src.getFileName().toString());
                            Files.deleteIfExists(fontDst);
                            if (java.io.File.separatorChar == '/') Files.createSymbolicLink(fontDst, src);
                            else Files.copy(src, fontDst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                        }
                        // Harbour convention: expose private shared libs under usr/share/<app>/lib/*.so* in local-libs/<app>.
                        String fname = src.getFileName().toString();
                        if (relUnix.contains("/lib/") && fname.contains(".so")) {
                            Path dstLib = Files.createDirectories(root.resolve("local-libs").resolve(info.app));
                            if (!Files.isSymbolicLink(src)) {
                                try { android.system.Os.chmod(src.toString(), 0755); } catch (Throwable ignored) {}
                            }
                            Path libDst = dstLib.resolve(fname);
                            Files.deleteIfExists(libDst);
                            if (java.io.File.separatorChar == '/') Files.createSymbolicLink(libDst, src);
                            else Files.copy(src, libDst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                            Path top = root.resolve(fname);
                            if (!Files.exists(top, java.nio.file.LinkOption.NOFOLLOW_LINKS)
                                    && java.io.File.separatorChar == '/') {
                                Files.createSymbolicLink(top, src);
                            }
                        }
                    }
                }
            }
        }
        // Link bundled shared libraries into per-app lib dir and Qt5 QML/plugin trees into work/usr/lib64/qt5/.
        for (String libDirName : new String[]{"usr/lib64", "usr/lib"}) {
            Path srcLib = appRoot.resolve(libDirName);
            if (!Files.isDirectory(srcLib, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
            Path dstLib = Files.createDirectories(root.resolve("local-libs").resolve(info.app));
            try (var files = Files.list(srcLib)) {
                for (Path src : files.collect(java.util.stream.Collectors.toList())) {
                    if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    Path dst = dstLib.resolve(src.getFileName());
                    Files.deleteIfExists(dst);
                    if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                    else Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                    // Also expose shared libraries in session root so Lipstick/QML plugins can resolve them.
                    String fn = src.getFileName().toString();
                    if (fn.contains(".so") && !Files.exists(root.resolve(fn), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                        if (java.io.File.separatorChar == '/') Files.createSymbolicLink(root.resolve(fn), src);
                    }
                }
            }
            try (var subDirs = Files.list(srcLib)) {
                for (Path srcSub : subDirs.collect(java.util.stream.Collectors.toList())) {
                    if (!Files.isDirectory(srcSub, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                    String dn = srcSub.getFileName().toString();
                    if (dn.equals(".build-id") || dn.equals("pkgconfig") || dn.equals("cmake")) continue;
                    boolean privateLibDir = !(dn.equals("qt5") || dn.equals("gstreamer-1.0") || dn.equals("maliit")
                            || dn.equals("python3.11") || dn.equals("gio") || dn.equals("gdk-pixbuf-2.0")
                            || dn.equals("girepository-1.0") || dn.equals("mozembedlite") || dn.equals("systemd")
                            || dn.startsWith("xulrunner"));
                    try (var walk = Files.walk(srcSub)) {
                        for (Path src : walk.collect(java.util.stream.Collectors.toList())) {
                            if (Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                            Path rel = srcLib.relativize(src);
                            Path dst = root.resolve("usr/lib64").resolve(rel);
                            if (!Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                                ensureRealDir(root, dst.getParent());
                                if (java.io.File.separatorChar == '/') Files.createSymbolicLink(dst, src);
                                else Files.copy(src, dst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                            }
                            if (privateLibDir) {
                                String fn = src.getFileName().toString();
                                if (fn.contains(".so")) {
                                    Path appLibDst = dstLib.resolve(fn);
                                    Files.deleteIfExists(appLibDst);
                                    if (java.io.File.separatorChar == '/') Files.createSymbolicLink(appLibDst, src);
                                    else Files.copy(src, appLibDst, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
                                    Path top = root.resolve(fn);
                                    if (!Files.exists(top, java.nio.file.LinkOption.NOFOLLOW_LINKS)
                                            && java.io.File.separatorChar == '/') {
                                        Files.createSymbolicLink(top, src);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        // Link bundled helper executables under usr/bin/, usr/libexec/, and etc/ (e.g. musicfox-daemon).
        bindHelperBinsAndEtc(root, appRoot);
        // Locate highest-resolution icon for Silica theme lookup.
        Path icon = null;
        String iconBase = info.iconName.isEmpty() ? info.app : info.iconName;
        for (String size : new String[]{"172x172", "256x256", "128x128", "108x108", "86x86"}) {
            for (String ext : new String[]{".png", ".svg"}) {
                Path candidate = root.resolve("usr/share/icons/hicolor/" + size + "/apps/" + iconBase + ext);
                if (Files.exists(candidate)) { icon = candidate; break; }
            }
            if (icon != null) break;
        }
        if (icon != null) {
            String ext = icon.getFileName().toString().endsWith(".svg") ? ".svg" : ".png";
            Path themeIcon = root.resolve("usr/share/themes/sailfish-default/silica/z2.0/icons/" + iconBase + ext);
            Files.createDirectories(themeIcon.getParent());
            Files.deleteIfExists(themeIcon);
            if (java.io.File.separatorChar == '/') Files.createSymbolicLink(themeIcon, icon);
            else Files.copy(icon, themeIcon, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        }
        Path executable = info.mode.equals("elf") ? appRoot.resolve(info.execTarget) : root.resolve("quick");
        Path binary = root.resolve(info.app);
        Files.deleteIfExists(binary);
        if (java.io.File.separatorChar == '/') Files.createSymbolicLink(binary, executable);
        else Files.copy(executable, binary, java.nio.file.StandardCopyOption.REPLACE_EXISTING);

        syncMaliitHandlerLinks(root);
        Path tsv = root.resolve("usr/share/sailfish-native/applications.tsv");
        var lines = Files.isRegularFile(tsv) ? new java.util.ArrayList<>(Files.readAllLines(tsv, StandardCharsets.US_ASCII))
                : new java.util.ArrayList<String>();
        lines.removeIf(l -> l.startsWith(info.app + "\t"));
        lines.add(info.app + "\t" + info.pkg + "\t" + info.version + "\t" + info.arch);
        Files.write(tsv, (String.join("\n", lines) + "\n").getBytes(StandardCharsets.US_ASCII),
                java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING);

        Path localTsv = root.resolve("usr/share/sailfish-native/local-apps.tsv");
        Files.write(localTsv, (info.app + "\t" + info.mode + "\t" + info.execTarget + "\n").getBytes(StandardCharsets.UTF_8),
                java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.APPEND);
    }

    static void unpackAccounts(InputStream stream, Path root) throws IOException {
        long budget = 8L << 20;
        byte[] chunk = new byte[65536];
        try (var zip = new ZipInputStream(new BufferedInputStream(stream))) {
            for (var entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                String name = entry.getName();
                if (entry.isDirectory() || name.contains("..") || name.contains("\\") || name.endsWith(".so")
                        || !(name.startsWith("usr/share/accounts/") || name.startsWith("usr/share/libsailfishkeyprovider/")
                            || name.startsWith("usr/share/ssu/") || name.startsWith("etc/ssu/")
                            || name.startsWith("usr/share/jolla-supported-languages/")
                            || name.startsWith("usr/share/translations/")
                            || name.startsWith("usr/share/sailfish-utilities/")
                            || name.startsWith("usr/share/jolla/ambienced/")
                            || name.startsWith("usr/lib64/qt5/qml/org/nemomobile/mpris/")
                            || name.equals("usr/share/zoneinfo/iso3166.tab")
                            || name.equals("usr/share/zoneinfo/zone.tab")
                            || name.equals("usr/share/zoneinfo/zone1970.tab")
                            || name.equals("etc/locale.conf")
                            || name.equals("etc/os-release") || name.equals("etc/hw-release") || name.equals("etc/signond.conf")))
                    throw new IOException("非法账户资源路径: " + name);
                Path file = root.resolve(name);
                boolean provider = name.endsWith(".provider") && name.startsWith("usr/share/accounts/providers/");
                if (!provider && Files.exists(file, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                Files.createDirectories(file.getParent());
                try (var out = provider
                        ? Files.newOutputStream(file, java.nio.file.StandardOpenOption.CREATE, java.nio.file.StandardOpenOption.TRUNCATE_EXISTING)
                        : Files.newOutputStream(file, java.nio.file.StandardOpenOption.CREATE_NEW)) {
                    if (provider) {
                        var bytes = new java.io.ByteArrayOutputStream();
                        for (int n; (n = zip.read(chunk)) != -1;) {
                            budget -= n;
                            if (budget < 0 || bytes.size() + n > 512 * 1024) throw new IOException("账户配置过大");
                            bytes.write(chunk, 0, n);
                        }
                        // Android runs as a single app UID without Sailfish /etc/group multi-user groups.
                        String xml = new String(bytes.toByteArray(), StandardCharsets.UTF_8)
                                .replaceAll("<tag>\\s*user-group:[^<]+</tag>", "")
                                .replaceAll("<tags>\\s*</tags>", "");
                        out.write(xml.getBytes(StandardCharsets.UTF_8));
                        continue;
                    }
                    if (name.endsWith(".qml") && (name.startsWith("usr/share/accounts/ui/")
                            || name.startsWith("usr/share/sailfish-utilities/"))) {
                        String dir = file.getParent().toUri().toASCIIString();
                        out.write(("import \"" + dir + "\"\n").getBytes(StandardCharsets.UTF_8));
                        var bytes = new java.io.ByteArrayOutputStream();
                        for (int n; (n = zip.read(chunk)) != -1;) {
                            budget -= n;
                            if (budget < 0 || bytes.size() + n > 512 * 1024) throw new IOException("账户 QML 过大");
                            bytes.write(chunk, 0, n);
                        }
                        String qml = new String(bytes.toByteArray(), StandardCharsets.UTF_8);
                        var imports = LOCAL_IMPORT.matcher(qml);
                        var relocated = new StringBuffer();
                        Path uiRoot = name.startsWith("usr/share/sailfish-utilities/")
                                ? root.resolve("usr/share/sailfish-utilities")
                                : root.resolve("usr/share/accounts/ui");
                        while (imports.find()) {
                            Path path = file.getParent().resolve(imports.group(1)).normalize();
                            if (!path.startsWith(uiRoot)) throw new IOException("账户 QML 导入越界: " + name);
                            imports.appendReplacement(relocated, Matcher.quoteReplacement("import \"" + path.toUri().toASCIIString() + "\""));
                        }
                        out.write(imports.appendTail(relocated).toString().getBytes(StandardCharsets.UTF_8));
                        continue;
                    }
                    for (int n; (n = zip.read(chunk)) != -1;) {
                        budget -= n;
                        if (budget < 0) throw new IOException("账户资源过大");
                        out.write(chunk, 0, n);
                    }
                }
            }
        }
    }

    static boolean isStaticDesktopAsset(String name) {
        if (name.endsWith(".so")) return false;
        return name.startsWith("usr/share/ambience/")
                || name.startsWith("usr/share/fonts/")
                || name.startsWith("usr/share/translations/")
                || name.startsWith("usr/share/sailfish-tutorial/")
                || name.startsWith("usr/share/zoneinfo/")
                || name.startsWith("usr/share/sounds/")
                || name.startsWith("usr/share/ngfd/")
                || name.startsWith("usr/share/themes/")
                || name.startsWith("usr/lib64/mozembedlite/")
                || name.startsWith("usr/lib64/xulrunner-qt5-115.40.0/")
                || name.startsWith("usr/lib64/python3.11/")
                || name.startsWith("usr/lib64/girepository-1.0/")
                || name.startsWith("etc/dconf/db/");
    }

    private static void linkDirChildren(Path srcDir, Path dstDir) throws IOException {
        if (!Files.isDirectory(srcDir, java.nio.file.LinkOption.NOFOLLOW_LINKS)) return;
        Files.createDirectories(dstDir);
        try (var list = Files.list(srcDir)) {
            for (Path child : list.collect(java.util.stream.Collectors.toList())) {
                Path target = dstDir.resolve(child.getFileName());
                if (Files.exists(target, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
                Files.createSymbolicLink(target, child);
            }
        }
    }

    private static final Pattern CATALOG = Pattern.compile(".*-([a-z]{2,3})(?:_[A-Z]{2})?\\.qm");

    /** Link the cached catalogs of one language, plus English and the engineering ones. All of them would be thousands of links. */
    static void linkTranslations(Path assetCache, Path work, String language) throws IOException {
        Path source = assetCache.resolve("static/usr/share/translations");
        Path target = work.resolve("usr/share/translations");
        Files.createDirectories(target);
        if (!Files.isDirectory(source, java.nio.file.LinkOption.NOFOLLOW_LINKS)) return;
        try (var files = Files.newDirectoryStream(source)) {
            for (Path file : files) {
                var name = CATALOG.matcher(file.getFileName().toString());
                if (name.matches() && !name.group(1).equals(language) && !name.group(1).equals("en")) continue;
                Path link = target.resolve(file.getFileName());
                if (!Files.exists(link, java.nio.file.LinkOption.NOFOLLOW_LINKS)) Files.createSymbolicLink(link, file);
            }
        }
    }

    private static void linkStaticAssets(Path staticRoot, Path work) throws IOException {
        // Direct directory symlinks for completely immutable asset subtrees.
        for (String rel : new String[]{
                "usr/share/ambience", "usr/share/sailfish-tutorial", "usr/share/sounds",
                "usr/share/ngfd", "usr/lib64/mozembedlite", "usr/lib64/girepository-1.0",
                "usr/lib64/python3.11", "etc/dconf/db",
                "usr/share/themes/sailfish-default/meegotouch"}) {
            Path src = staticRoot.resolve(rel);
            if (!Files.isDirectory(src, java.nio.file.LinkOption.NOFOLLOW_LINKS)) continue;
            Path dst = work.resolve(rel);
            ensureRealDir(work, dst.getParent());
            if (!Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS))
                Files.createSymbolicLink(dst, src);
        }
        // Directories where session setup or local apps add files/subdirs: real dir with symlinked static children.
        linkDirChildren(staticRoot.resolve("usr/share/fonts"), work.resolve("usr/share/fonts"));
        linkDirChildren(staticRoot.resolve("usr/share/zoneinfo"), work.resolve("usr/share/zoneinfo"));
        linkDirChildren(staticRoot.resolve("usr/lib64/xulrunner-qt5-115.40.0"), work.resolve("usr/lib64/xulrunner-qt5-115.40.0"));
        Path silicaSrc = staticRoot.resolve("usr/share/themes/sailfish-default/silica");
        Path silicaDst = work.resolve("usr/share/themes/sailfish-default/silica");
        if (Files.isDirectory(silicaSrc, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
            Files.createDirectories(silicaDst);
            try (var list = Files.list(silicaSrc)) {
                for (Path child : list.collect(java.util.stream.Collectors.toList())) {
                    String name = child.getFileName().toString();
                    if (name.equals("z2.0")) {
                        // bind() / bindLocalApp() add app icons under z2.0/icons; symlink static files individually.
                        linkDirChildren(child, silicaDst.resolve("z2.0"));
                        Path z2IconsSrc = child.resolve("icons");
                        if (Files.isDirectory(z2IconsSrc, java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                            Path z2IconsDst = silicaDst.resolve("z2.0/icons");
                            Files.deleteIfExists(z2IconsDst);
                            linkDirChildren(z2IconsSrc, z2IconsDst);
                        }
                    } else {
                        Path dst = silicaDst.resolve(name);
                        if (!Files.exists(dst, java.nio.file.LinkOption.NOFOLLOW_LINKS))
                            Files.createSymbolicLink(dst, child);
                    }
                }
            }
        }
    }

    private static void finishDesktopUnpack(Path root) throws IOException {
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

    static void unpack(InputStream stream, Path root, Path libraries) throws IOException {
        extract(stream, root, libraries, null);
        finishDesktopUnpack(root);
    }

    static void unpackCached(InputStream stream, Path root, Path libraries, Path assetCache) throws IOException {
        long t0 = System.nanoTime();
        Path ready = assetCache.resolve(".ready");
        Path staticRoot = assetCache.resolve("static");
        Path dynamicZip = assetCache.resolve("dynamic.zip");
        if (java.io.File.separatorChar == '/' && Files.isRegularFile(ready) && Files.isRegularFile(dynamicZip)
                && Files.isDirectory(staticRoot)) {
            linkStaticAssets(staticRoot, root);
            try (var in = Files.newInputStream(dynamicZip)) {
                extract(in, root, libraries, null);
            }
            finishDesktopUnpack(root);
            android.util.Log.i(QuickActivity.TAG, "SFOS_DESKTOP_CACHE=hit ms=" + ((System.nanoTime() - t0) / 1000000L));
            return;
        }
        // Cold cache build: split desktop.zip once into static files (~122 MB) + dynamic.zip (~1.5 MB).
        if (Files.exists(assetCache)) QuickRuntime.clean(assetCache.toFile());
        Files.createDirectories(staticRoot);
        Path tmpDyn = assetCache.resolve("dynamic.zip.tmp");
        long budget = 480L << 20;
        byte[] chunk = new byte[65536];
        try (var zin = new ZipInputStream(new BufferedInputStream(stream));
             var zout = new ZipOutputStream(new java.io.BufferedOutputStream(Files.newOutputStream(tmpDyn)))) {
            zout.setLevel(1);
            for (var entry = zin.getNextEntry(); entry != null; entry = zin.getNextEntry()) {
                String name = entry.getName();
                if (!(name.startsWith("usr/share/") || name.startsWith("usr/lib64/qt5/") || name.startsWith("etc/dconf/db/")
                        || name.startsWith("usr/lib64/mozembedlite/") || name.startsWith("usr/lib64/python3.11/")
                        || name.startsWith("usr/lib64/girepository-1.0/") || NSS_CHECK.matcher(name).matches()
                        || name.equals(XUL + "omni.ja") || name.equals(XUL + "dependentlibs.list") || name.equals(XUL + "platform.ini")
                        || name.equals("usr/lib64/maliit/plugins/jolla-keyboard.qml"))
                        || name.contains("..") || name.contains("\\") || entry.isDirectory())
                    throw new IOException("非法资源路径: " + name);
                if (java.io.File.separatorChar == '/' && isStaticDesktopAsset(name)) {
                    Path outFile = staticRoot.resolve(name);
                    Files.createDirectories(outFile.getParent());
                    try (var out = Files.newOutputStream(outFile, java.nio.file.StandardOpenOption.CREATE,
                            java.nio.file.StandardOpenOption.TRUNCATE_EXISTING)) {
                        if (name.equals("usr/lib64/mozembedlite/components/UserAgentOverrideHelper.js")) {
                            var bytes = new java.io.ByteArrayOutputStream();
                            for (int n; (n = zin.read(chunk)) != -1;) {
                                budget -= n;
                                if (budget < 0) throw new IOException("桌面资源过大");
                                bytes.write(chunk, 0, n);
                            }
                            String patched = patchBrowserAsset(name, new String(bytes.toByteArray(), StandardCharsets.UTF_8));
                            out.write(patched.getBytes(StandardCharsets.UTF_8));
                        } else {
                            for (int n; (n = zin.read(chunk)) != -1;) {
                                budget -= n;
                                if (budget < 0) throw new IOException("桌面资源过大");
                                out.write(chunk, 0, n);
                            }
                        }
                    }
                } else {
                    zout.putNextEntry(new ZipEntry(name));
                    for (int n; (n = zin.read(chunk)) != -1;) {
                        budget -= n;
                        if (budget < 0) throw new IOException("桌面资源过大");
                        zout.write(chunk, 0, n);
                    }
                    zout.closeEntry();
                }
            }
        }
        Files.move(tmpDyn, dynamicZip, java.nio.file.StandardCopyOption.REPLACE_EXISTING);
        Files.write(ready, new byte[]{'1'});
        linkStaticAssets(staticRoot, root);
        try (var in = Files.newInputStream(dynamicZip)) {
            extract(in, root, libraries, null);
        }
        finishDesktopUnpack(root);
        android.util.Log.i(QuickActivity.TAG, "SFOS_DESKTOP_CACHE=populated ms=" + ((System.nanoTime() - t0) / 1000000L));
    }
}
