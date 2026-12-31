package org.sailfishos.nativequick;

import android.app.KeyguardManager;
import android.content.Context;
import android.os.UserManager;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.file.Files;

/** Shared setup for the foreground application and the separate windowless boot test. */
final class QuickRuntime {
    private static final String[] DEFAULT_LAUNCHER_ORDER = {
            "voicecall-ui.desktop",
            "jolla-messages.desktop",
            "sailfish-browser.desktop",
            "jolla-camera.desktop",
            "jolla-contacts.desktop",
            "store-client.desktop",
            "jolla-gallery.desktop",
            "jolla-settings.desktop",
            "sailfish-tutorial.desktop",
            "jolla-calendar.desktop",
            "jolla-email.desktop",
            "jolla-mediaplayer.desktop",
            "sailfish-office.desktop",
            "jolla-notes.desktop",
            "sailfish-maps.desktop",
            "jolla-clock.desktop",
            "jolla-calculator.desktop",
            "sailfish-weather.desktop",
            "fingerterm.desktop"
    };

    private static void symlinkReplace(java.nio.file.Path link, java.nio.file.Path target) throws IOException {
        Files.deleteIfExists(link);
        Files.createSymbolicLink(link, target);
    }

    private QuickRuntime() {}

    static int keyguard(Context context) {
        // Android itself enforces device lockscreen access; never block the foreground Sailfish UI.
        return 1;
    }

    static java.nio.file.Path assetCacheDir(Context context) {
        long updated = 0;
        try {
            updated = context.getPackageManager().getPackageInfo(context.getPackageName(), 0).lastUpdateTime;
        } catch (Throwable ignored) {}
        String libDir = new File(context.getApplicationInfo().nativeLibraryDir).getParentFile().getName();
        String stamp = updated + "-" + Integer.toHexString(libDir.hashCode());
        return context.getCacheDir().toPath().resolve("desktop-assets-" + stamp);
    }

    static void cleanStaleCachesAsync(File cacheDir, File keepWork, java.nio.file.Path keepAssets) {
        Thread t = new Thread(() -> {
            File[] children = cacheDir.listFiles();
            if (children == null) return;
            int pruned = 0;
            String keepWorkName = keepWork == null ? "" : keepWork.getName();
            String keepAssetsName = keepAssets == null ? "" : keepAssets.getFileName().toString();
            for (File f : children) {
                String name = f.getName();
                if (!f.isDirectory()) continue;
                if ((name.startsWith("quick-") && !name.equals(keepWorkName))
                        || (name.startsWith("desktop-assets-") && !name.equals(keepAssetsName))) {
                    clean(f);
                    pruned++;
                }
            }
            if (pruned > 0) Log.i(QuickActivity.TAG, "SFOS_CACHE_PRUNED=" + pruned);
        }, "CachePrune");
        t.setPriority(Thread.MIN_PRIORITY);
        t.setDaemon(true);
        t.start();
    }

    private static final class GpuConfig {
        final String driver;
        final java.nio.file.Path manifest;
        final String deviceName;
        GpuConfig(String driver, java.nio.file.Path manifest, String deviceName) {
            this.driver = driver;
            this.manifest = manifest;
            this.deviceName = deviceName;
        }
    }

    private static java.nio.file.Path writeIcdManifest(java.nio.file.Path root, String driver) throws IOException {
        boolean panvk = "panvk".equals(driver);
        java.nio.file.Path manifest = root.resolve(panvk ? "panfrost.json" : "freedreno.json");
        String lib = panvk ? "./libvulkan_panfrost.so" : "./libvulkan_freedreno.so";
        String api = panvk ? "1.3.370" : "1.4.368";
        Files.write(manifest, ("{\"file_format_version\":\"1.0.1\",\"ICD\":{\"library_path\":\"" + lib
                + "\",\"api_version\":\"" + api + "\"}}").getBytes(java.nio.charset.StandardCharsets.UTF_8));
        return manifest;
    }

    private static String runGpuCheck(File work, java.nio.file.Path manifest, String[] outDevice) {
        File gpucheck = new File(work, "gpucheck");
        if (!gpucheck.isFile()) return "no-gpucheck";
        Process p = null;
        try {
            var pb = new ProcessBuilder(new File(work, "ld-linux-aarch64.so.1").getPath(),
                    "--inhibit-cache", gpucheck.getPath()).directory(work).redirectErrorStream(true);
            var penv = pb.environment();
            penv.clear();
            penv.put("LD_LIBRARY_PATH", work.getPath());
            penv.put("TMPDIR", work.getPath());
            penv.put("XDG_RUNTIME_DIR", work.getPath());
            penv.put("VK_DRIVER_FILES", manifest.toString());
            penv.put("MESA_SHADER_CACHE_DISABLE", "true");
            penv.put("SFOS_GPU_PROBE", "1");
            if (manifest.getFileName().toString().equals("panfrost.json")) {
                File kbaseShim = new File(work, "libsfoskbase.so");
                if (kbaseShim.isFile()) penv.put("LD_PRELOAD", kbaseShim.getPath());
            }
            p = pb.start();
            var sb = new StringBuilder();
            var reader = new java.io.BufferedReader(new java.io.InputStreamReader(p.getInputStream()));
            Thread drain = new Thread(() -> {
                try {
                    for (String line; (line = reader.readLine()) != null;) sb.append(line).append('\n');
                } catch (IOException ignored) {}
            }, "GpuProbe");
            drain.start();
            if (p.waitFor(5, java.util.concurrent.TimeUnit.SECONDS)) {
                drain.join(500);
                String out = sb.toString();
                for (String line : out.split("\n")) {
                    int idx = line.indexOf("deviceName=");
                    if (idx >= 0) {
                        int end = line.indexOf(" type=", idx);
                        outDevice[0] = end > idx ? line.substring(idx + 11, end).trim() : line.substring(idx + 11).trim();
                    }
                }
                if (p.exitValue() == 0 && out.contains("SFOS_GPU_CHECK=clear-readback")) return "ok";
                return "exit-" + p.exitValue();
            }
            p.destroyForcibly();
            return "timeout";
        } catch (Throwable t) {
            if (p != null) p.destroyForcibly();
            return t.getClass().getSimpleName();
        }
    }

    private static GpuConfig probeGpu(Context context, File work) {
        if (android.os.Build.VERSION.SDK_INT < 28) return null;
        if (!new File(work, "libangle-wayland.so").isFile()) return null;
        boolean hasTurnip = new File(work, "libvulkan_freedreno.so").isFile();
        boolean hasPanvk = new File(work, "libvulkan_panfrost.so").isFile();
        if (!hasTurnip && !hasPanvk) return null;
        String soc = android.os.Build.VERSION.SDK_INT >= 31 && android.os.Build.SOC_MODEL != null
                ? android.os.Build.SOC_MODEL.trim() : "";
        String mfr = android.os.Build.VERSION.SDK_INT >= 31 && android.os.Build.SOC_MANUFACTURER != null
                ? android.os.Build.SOC_MANUFACTURER.trim() : "";
        String hw = android.os.Build.HARDWARE != null ? android.os.Build.HARDWARE.trim() : "";
        String socUp = soc.toUpperCase(java.util.Locale.ROOT);
        String mfrUp = mfr.toUpperCase(java.util.Locale.ROOT);
        String hwUp = hw.toUpperCase(java.util.Locale.ROOT);
        boolean kgsl = new File("/dev/kgsl-3d0").exists();
        boolean mali = new File("/dev/mali0").exists();
        boolean adrenoCandidate = hasTurnip && (kgsl || mfrUp.contains("QTI") || mfrUp.contains("QUALCOMM")
                || socUp.startsWith("SM") || socUp.startsWith("QCS")
                || socUp.startsWith("SDM") || socUp.startsWith("MSM")
                || hwUp.contains("QCOM"));
        boolean maliCandidate = hasPanvk && (mali || mfrUp.contains("MEDIATEK") || mfrUp.contains("MTK")
                || mfrUp.contains("ARM") || mfrUp.contains("SAMSUNG") || mfrUp.contains("HISILICON")
                || mfrUp.contains("GOOGLE") || socUp.startsWith("MT") || socUp.contains("DIMENSITY")
                || socUp.contains("EXYNOS") || socUp.contains("KIRIN") || socUp.contains("TENSOR")
                || hwUp.startsWith("MT") || hwUp.contains("EXYNOS") || hwUp.contains("KIRIN"));
        var candidates = new java.util.ArrayList<String>(2);
        if (adrenoCandidate) candidates.add("turnip");
        if (maliCandidate) candidates.add("panvk");
        if (candidates.isEmpty()) {
            Log.i(QuickActivity.TAG, "SFOS_GPU_MODE=software soc=" + soc + " hw=" + hw + " reason=unsupported-gpu");
            return null;
        }
        long updated = 0;
        try {
            updated = context.getPackageManager().getPackageInfo(context.getPackageName(), 0).lastUpdateTime;
        } catch (Throwable ignored) {}
        String cacheKey = "v3|" + updated + "|" + soc + "|" + hw + "|" + android.os.Build.FINGERPRINT;
        var prefs = context.getSharedPreferences("sfos_gpu_probe", Context.MODE_PRIVATE);
        if (!QuickActivity.deviceChecks && cacheKey.equals(prefs.getString("key", null))) {
            boolean ok = prefs.getBoolean("ok", false);
            String driver = prefs.getString("driver", "");
            String dev = prefs.getString("device", "");
            if (ok && (("turnip".equals(driver) && hasTurnip) || ("panvk".equals(driver) && hasPanvk))) {
                try {
                    var manifest = writeIcdManifest(work.toPath(), driver);
                    Log.i(QuickActivity.TAG, "SFOS_GPU_MODE=" + driver
                            + " soc=" + soc + " hw=" + hw + " cached=1 device=" + dev);
                    return new GpuConfig(driver, manifest, dev);
                } catch (IOException e) {
                    Log.w(QuickActivity.TAG, "写入 Vulkan ICD 配置失败: " + e);
                }
            }
            Log.i(QuickActivity.TAG, "SFOS_GPU_MODE=software soc=" + soc + " hw=" + hw + " cached=1 device=" + dev);
            return null;
        }
        String lastReason = "probe-failed";
        String lastDevice = "";
        for (String driver : candidates) {
            try {
                var manifest = writeIcdManifest(work.toPath(), driver);
                String[] devOut = {""};
                String reason = runGpuCheck(work, manifest, devOut);
                if ("ok".equals(reason)) {
                    if (!QuickActivity.deviceChecks) {
                        prefs.edit().putString("key", cacheKey).putBoolean("ok", true)
                                .putString("driver", driver).putString("device", devOut[0]).apply();
                    }
                    Log.i(QuickActivity.TAG, "SFOS_GPU_MODE=" + driver
                            + " soc=" + soc + " hw=" + hw + " cached=0 device=" + devOut[0] + " reason=ok");
                    return new GpuConfig(driver, manifest, devOut[0]);
                }
                if ("no-gpucheck".equals(reason) && "turnip".equals(driver) && "SM8750".equals(socUp)) {
                    Log.i(QuickActivity.TAG, "SFOS_GPU_MODE=turnip soc=" + soc + " reason=no-gpucheck");
                    return new GpuConfig("turnip", manifest, "");
                }
                lastReason = driver + ":" + reason;
                lastDevice = devOut[0];
                Log.i(QuickActivity.TAG, "SFOS_GPU_PROBE_FAIL driver=" + driver
                        + " soc=" + soc + " hw=" + hw + " device=" + devOut[0] + " reason=" + reason);
            } catch (IOException e) {
                lastReason = driver + ":" + e.getClass().getSimpleName();
            }
        }
        if (!QuickActivity.deviceChecks) {
            prefs.edit().putString("key", cacheKey).putBoolean("ok", false)
                    .putString("driver", "").putString("device", lastDevice).apply();
        }
        Log.i(QuickActivity.TAG, "SFOS_GPU_MODE=software soc=" + soc + " hw=" + hw
                + " cached=0 device=" + lastDevice + " reason=" + lastReason);
        return null;
    }

    /** The language chosen in Sailfish's settings, or the phone's until one is chosen. */
    private static String locale(Context context, java.nio.file.Path work) throws IOException {
        if (QuickActivity.deviceChecks) return Tr.FALLBACK;
        String locale = Tr.systemLocale(work.resolve("usr/share/jolla-supported-languages"));
        var localeFile = context.getFilesDir().toPath().resolve(".local/share/sailfish-native/locale.conf");
        if (Files.isRegularFile(localeFile)) {
            String saved = new String(Files.readAllBytes(localeFile), java.nio.charset.StandardCharsets.UTF_8).trim();
            for (String l : saved.split("\\R")) {
                if (l.startsWith("LANG=")) {
                    String loc = l.substring(5).replace("\"", "").trim();
                    if (loc.matches("[A-Za-z0-9_@.-]+")) locale = loc;
                }
            }
        }
        return locale;
    }

    static ProcessBuilder prepare(Context context, File work, boolean desktop) throws IOException, ErrnoException {
        // Keep XDG_RUNTIME_DIR strictly 0700 so daemons enforcing 0700 runtime sockets (e.g. Quick Share) accept it.
        Os.chmod(work.getPath(), 0700);
        File libraryDirectory = new File(context.getApplicationInfo().nativeLibraryDir);
        if (desktop) {
            var assetCache = assetCacheDir(context);
            cleanStaleCachesAsync(context.getCacheDir(), work, assetCache);
            try (var desktopStream = context.getAssets().open("desktop.zip")) {
                DesktopFiles.unpackCached(desktopStream, work.toPath(), libraryDirectory.toPath(), assetCache);
            }
            try (var accounts = context.getAssets().open("accounts.zip")) {
                DesktopFiles.unpackAccounts(accounts, work.toPath());
            } catch (java.io.FileNotFoundException ignored) { }
            DesktopFiles.linkTranslations(assetCache, work.toPath(), locale(context, work.toPath()).split("[_.@]", 2)[0]);
            Files.createDirectory(work.toPath().resolve("tmp"));
            Files.createSymbolicLink(work.toPath().resolve("etc/profiled"), work.toPath().resolve("usr/share/profiled"));
            var ofono = work.toPath().resolve("etc/ofono");
            var policies = work.toPath().resolve("usr/share/ofono");
            if (Files.isDirectory(policies)) Files.createSymbolicLink(ofono, policies);
            else Files.createDirectory(ofono);
            Files.createDirectories(work.toPath().resolve("var/lib/ofono"));
            // A new empty store database belongs to this session only, never an Android account store.
            Os.chmod(Files.createDirectory(work.toPath().resolve("store-data")).toString(), 0700);
            Os.chmod(Files.createDirectory(work.toPath().resolve("ipc")).toString(), 0700);
            Files.createDirectories(work.toPath().resolve("usr/lib64/mission-control-plugins.0"));
            var mounts = work.toPath().resolve("my-mtab");
            // Android's /proc/self/mounts exposes erofs/f2fs partitions that Sailfish misclassifies as unformatted/unreadable.
            Files.createFile(mounts);
            var symbols = Files.createDirectories(work.toPath().resolve("xkb/symbols/jolla_vndr"));
            try (var input = context.getAssets().open("sbj")) { Files.copy(input, symbols.resolve("sbj")); }
        }
        File module = new File(work, "QtQuick.2");
        Files.createDirectory(module.toPath());
        String[] baseAssets = desktop
                ? new String[]{"qmldir", "LiberationSans-Regular.ttf"}
                : new String[]{"Main.qml", "Panel.qml", "qmldir", "LiberationSans-Regular.ttf"};
        for (String asset : baseAssets) {
            try (var input = context.getAssets().open(asset)) {
                Files.copy(input, new File(asset.equals("qmldir") ? module : work, asset).toPath());
            }
        }
        for (String section : context.getAssets().list("xkb")) {
            String base = "xkb/" + section;
            File dir = new File(work, base);
            Files.createDirectories(dir.toPath());
            for (String file : context.getAssets().list(base)) {
                try (var input = context.getAssets().open(base + "/" + file)) {
                    Files.copy(input, new File(dir, file).toPath());
                }
            }
        }
        var config = new File(work, "fonts.conf");
        var fcCache = new File(work, "fontconfig-cache");
        Files.createDirectories(fcCache.toPath());
        String scriptFallbacks = "<family>WenQuanYi Zen Hei</family><family>DejaVu Sans</family><family>FontAwesome</family>"
                + "<family>Lohit Devanagari</family><family>Lohit Bengali</family><family>Lohit Punjabi</family>"
                + "<family>Lohit Gujarati</family><family>Lohit Tamil</family><family>Lohit Telugu</family>"
                + "<family>Lohit Kannada</family><family>Lohit Malayalam</family><family>Amiri</family><family>Umpush</family>"
                + "<family>Symbola</family><family>Noto Emoji</family>";
        String fontXml = "<?xml version=\"1.0\"?>\n<fontconfig>\n"
                + (desktop
                    ? "  <dir>" + new File(work, "usr/share/fonts").getPath() + "</dir>\n"
                    : "  <dir>/system/fonts</dir>\n")
                + "  <cachedir>" + fcCache.getPath() + "</cachedir>\n"
                + "  <match target=\"font\"><edit name=\"embeddedbitmap\" mode=\"assign\"><bool>false</bool></edit></match>\n"
                + "  <alias><family>Sail Sans Pro Light</family><accept>" + scriptFallbacks + "</accept><default><family>sans-serif</family></default></alias>\n"
                + "  <alias><family>Sail Sans Pro ExtraLight</family><accept>" + scriptFallbacks + "</accept><default><family>sans-serif</family></default></alias>\n"
                + "  <alias><family>Sail Sans Pro</family><prefer><family>Sail Sans Pro Light</family><family>Sail Sans Pro ExtraLight</family>" + scriptFallbacks + "</prefer></alias>\n"
                + "  <alias><family>sans-serif</family><prefer><family>Sail Sans Pro Light</family><family>Liberation Sans</family>" + scriptFallbacks + "</prefer></alias>\n"
                + "  <match target=\"pattern\"><test name=\"family\"><string>monospace</string></test><edit name=\"family\" mode=\"prepend\" binding=\"same\"><string>DejaVu Sans Mono</string></edit></match>\n"
                + "  <alias><family>DejaVu Sans Mono</family><accept><family>WenQuanYi Zen Hei Mono</family><family>WenQuanYi Zen Hei</family></accept></alias>\n"
                + "</fontconfig>\n";
        Files.write(config.toPath(), fontXml.getBytes(java.nio.charset.StandardCharsets.UTF_8));
        File integration = new File(work, "wayland-graphics-integration-server");
        Files.createDirectory(integration.toPath());
        File clientPlugin = new File(work, "wayland-graphics-integration-client");
        Files.createDirectory(clientPlugin.toPath());
        File gio = new File(work, "gio");
        Files.createDirectory(gio.toPath());
        File media = new File(work, "mediaservice");
        if (desktop) Files.createDirectory(media.toPath());
        File bearer = new File(work, "bearer");
        if (desktop) Files.createDirectory(bearer.toPath());
        File generic = new File(work, "generic");
        Files.createDirectory(generic.toPath());
        for (File file : libraryDirectory.listFiles()) {
            String name = file.getName();
            if (!name.startsWith("libsf_") || !name.endsWith(".so")) continue;
            String base = name.substring(6, name.length() - 3);
            if (base.equals("dconf")) base = "dconf-cli"; // XDG_RUNTIME_DIR/dconf is the runtime directory.
            if (base.equals("signond")) base = "signond-bin"; // XDG_RUNTIME_DIR/signond is the runtime socket directory.
            File folder = switch (base) {
                case "libqtquick2plugin.so" -> module;
                case "libsfosshm.so" -> integration;
                case "libwayland-egl.so" -> clientPlugin;
                case "libsfosdata.so" -> generic;
                case "libsfoscamera.so" -> media;
                case "libqconnmanbearer.so" -> bearer;
                case "libdconfsettings.so" -> gio;
                default -> work;
            };
            Os.symlink(file.getPath(), new File(folder, base).getPath());
        }
        if (desktop) {
            var root = work.toPath();
            if (Files.exists(root.resolve(DesktopFiles.MEECALC), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                try (var input = context.getAssets().open("meecalc.zip")) {
                    DesktopFiles.bind(root, DesktopFiles.MEECALC, "1.0.10-1.3.1.jolla\taarch64",
                            root.resolve(DesktopFiles.MEECALC), input.readAllBytes());
                }
            }
            if (Files.exists(root.resolve(DesktopFiles.SAILFISHCLUB), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                try (var input = context.getAssets().open("sailfishclub.zip")) {
                    DesktopFiles.bind(root, DesktopFiles.SAILFISHCLUB, "0.2.23-1\taarch64",
                            root.resolve(DesktopFiles.SAILFISHCLUB), input.readAllBytes());
                }
            }
            byte[] weather = null;
            try { weather = LocalRpm.assets(context.getFilesDir().toPath()); }
            catch (IOException e) { Log.w(QuickActivity.TAG, "本地 RPM 校验失败，未加载"); }
            if (weather != null) DesktopFiles.bind(root, LocalRpm.APP, "1.0.3-1\tnoarch", root.resolve("quick"), weather);
            try {
                DesktopFiles.bindLibraryPackages(root, context.getFilesDir().toPath().resolve("local-apps"));
            } catch (Exception e) {
                Log.w(QuickActivity.TAG, "加载本地运行库失败: " + e);
            }
            try {
                int loadedApps = 0;
                for (var local : LocalRpm.listInstalled(context.getFilesDir().toPath())) {
                    if (local.app.equals(LocalRpm.APP) && weather != null) continue;
                    try {
                        DesktopFiles.bindLocalApp(root, local, LocalRpm.appRoot(context.getFilesDir().toPath(), local.app));
                        loadedApps++;
                    } catch (Exception e) {
                        Log.w(QuickActivity.TAG, "加载本地软件失败 " + local.app + ": " + e);
                    }
                }
                if (loadedApps > 0) Log.i(QuickActivity.TAG, "SFOS_LOCAL_APPS_RESTORED=" + loadedApps);
            } catch (Exception e) {
                Log.w(QuickActivity.TAG, "扫描本地安装软件失败: " + e);
            }
            var xul = root.resolve(DesktopFiles.XUL);
            Files.createSymbolicLink(root.resolve("mozembed"), root.resolve("usr/lib64/mozembedlite"));
            for (String lib : new String[]{"libxul.so", "liblgpllibs.so", "libmozavcodec.so", "libmozavutil.so", "plugin-container"})
                Files.createSymbolicLink(xul.resolve(lib), root.resolve(lib));
            for (String asset : new String[]{"omni.ja", "dependentlibs.list", "platform.ini"})
                Files.createSymbolicLink(root.resolve(asset), xul.resolve(asset));
            for (String lib : new String[]{"libfreebl3", "libfreeblpriv3", "libnssdbm3", "libsoftokn3"})
                Files.createSymbolicLink(root.resolve(lib + ".chk"), root.resolve("usr/lib64/" + lib + ".chk"));
            var signonDir = Files.createDirectories(root.resolve("signon"));
            Files.createDirectories(signonDir.resolve("extensions"));
            Os.chmod(Files.createDirectories(root.resolve("signond")).toString(), 0700);
            Os.chmod(Files.createDirectories(root.resolve("signonui")).toString(), 0700);
            for (String plugin : new String[]{"liboauth2plugin.so", "libpasswordplugin.so"}) {
                if (Files.exists(root.resolve(plugin), java.nio.file.LinkOption.NOFOLLOW_LINKS))
                    symlinkReplace(signonDir.resolve(plugin), root.resolve(plugin));
            }
            if (Files.exists(root.resolve("signonpluginwrap"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                symlinkReplace(bin.resolve("signonpluginprocess"), root.resolve("signonpluginwrap"));
            }
            if (Files.exists(root.resolve("rpm"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                symlinkReplace(bin.resolve("rpm"), root.resolve("rpm"));
            }
            if (Files.exists(root.resolve("xdg-open"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                symlinkReplace(bin.resolve("xdg-open"), root.resolve("xdg-open"));
            }
            if (Files.exists(root.resolve("libmpris-qt5-qml-plugin.so"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var mprisDir = root.resolve("usr/lib64/qt5/qml/org/nemomobile/mpris");
                DesktopFiles.ensureRealDir(root, mprisDir);
                symlinkReplace(mprisDir.resolve("libmpris-qt5-qml-plugin.so"), root.resolve("libmpris-qt5-qml-plugin.so"));
            }
            if (Files.exists(root.resolve("invoker"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                symlinkReplace(bin.resolve("invoker"), root.resolve("invoker"));
            }
            if (Files.exists(root.resolve("sfos-su"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                symlinkReplace(bin.resolve("devel-su"), root.resolve("sfos-su"));
                symlinkReplace(bin.resolve("su"), root.resolve("sfos-su"));
            }
            if (Files.exists(root.resolve("sfos-cli"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                var cli = root.resolve("sfos-cli");
                String[] cliTools = {
                        "sfos-cli", "ssu", "pk", "pkcon", "zypper", "systemctl", "systemctl-user",
                        "mcetool", "timedclient-qt5", "timedclient", "dbus-send",
                        "curl", "wget", "sailfish-qml", "journalctl", "ip"
                };
                for (String tool : cliTools) {
                    var link = bin.resolve(tool);
                    Files.deleteIfExists(link);
                    Files.createSymbolicLink(link, cli);
                }
            }
            if (Files.exists(root.resolve("python3wrap"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                var pyw = root.resolve("python3wrap");
                for (String py : new String[]{"python3", "python3.11", "python"}) {
                    var link = bin.resolve(py);
                    Files.deleteIfExists(link);
                    Files.createSymbolicLink(link, pyw);
                }
            }
            if (Files.exists(root.resolve("busybox"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                var bin = Files.createDirectories(root.resolve("bin"));
                var bb = root.resolve("busybox");
                String[] applets = {
                        "busybox", "sh", "ash", "ls", "cat", "grep", "egrep", "fgrep", "sed", "find",
                        "vi", "tar", "gzip", "gunzip", "zcat", "cp", "mv", "rm", "mkdir", "rmdir",
                        "chmod", "chown", "ln", "pwd", "id", "whoami", "uname", "env", "head", "tail",
                        "wc", "du", "df", "kill", "killall", "sleep", "which", "clear", "more", "cut",
                        "sort", "uniq", "tr", "xargs", "touch", "date", "stat", "readlink", "realpath",
                        "basename", "dirname", "echo", "printf", "test", "true", "false", "md5sum",
                        "sha256sum", "ps", "top", "free", "uptime", "dmesg", "ping", "netstat",
                        "ifconfig", "ip", "hostname", "tee", "diff", "seq", "yes", "expr", "mktemp",
                        "strings", "hexdump", "od", "dd", "sync", "chroot"
                };
                for (String applet : applets) {
                    var link = bin.resolve(applet);
                    if (!Files.exists(link, java.nio.file.LinkOption.NOFOLLOW_LINKS))
                        Files.createSymbolicLink(link, bb);
                }
            }
            {
                var bin = Files.createDirectories(root.resolve("bin"));
                if (Files.exists(root.resolve("dconf-cli"), java.nio.file.LinkOption.NOFOLLOW_LINKS)) {
                    var dconfLink = bin.resolve("dconf");
                    Files.deleteIfExists(dconfLink);
                    Files.createSymbolicLink(dconfLink, root.resolve("dconf-cli"));
                }
                // Build a clean Sailfish virtual rootfs for SSH / devel-su (mapped as / by libsfosroot.so).
                var rootfs = Files.createDirectories(root.resolve("rootfs"));
                var homeBase = context.getFilesDir().toPath();
                var rootHome = Files.createDirectories(homeBase.resolve(".local/share/sailfish-native/root-home"));
                var optDir = Files.createDirectories(root.resolve("opt"));
                var varDir = Files.createDirectories(root.resolve("var"));
                Files.createDirectories(varDir.resolve("log"));
                Files.createDirectories(varDir.resolve("tmp"));
                var tmpDir = Files.createDirectories(root.resolve("tmp"));
                var etcDir = Files.createDirectories(root.resolve("etc"));
                var usrDir = Files.createDirectories(root.resolve("usr"));
                var usrBin = usrDir.resolve("bin");
                if (!Files.exists(usrBin, java.nio.file.LinkOption.NOFOLLOW_LINKS))
                    Files.createSymbolicLink(usrBin, bin);
                var usrSbin = usrDir.resolve("sbin");
                if (!Files.exists(usrSbin, java.nio.file.LinkOption.NOFOLLOW_LINKS))
                    Files.createSymbolicLink(usrSbin, bin);
                Files.write(etcDir.resolve("passwd"),
                        ("root:x:0:0:root:/root:/bin/sh\n"
                                + "defaultuser:x:100000:100000:Default User:/home/defaultuser:/bin/sh\n")
                                .getBytes(java.nio.charset.StandardCharsets.UTF_8));
                Files.write(etcDir.resolve("group"),
                        ("root:x:0:root\n"
                                + "defaultuser:x:100000:defaultuser\n")
                                .getBytes(java.nio.charset.StandardCharsets.UTF_8));
                Files.write(etcDir.resolve("hostname"),
                        "SailfishOS\n".getBytes(java.nio.charset.StandardCharsets.UTF_8));
                var vHome = Files.createDirectories(rootfs.resolve("home"));
                Files.createSymbolicLink(vHome.resolve("defaultuser"), homeBase);
                Files.createSymbolicLink(rootfs.resolve("root"), rootHome);
                Files.createSymbolicLink(rootfs.resolve("opt"), optDir);
                Files.createSymbolicLink(rootfs.resolve("bin"), bin);
                Files.createSymbolicLink(rootfs.resolve("sbin"), bin);
                Files.createSymbolicLink(rootfs.resolve("etc"), etcDir);
                Files.createSymbolicLink(rootfs.resolve("usr"), usrDir);
                Files.createSymbolicLink(rootfs.resolve("lib64"), usrDir.resolve("lib64"));
                Files.createSymbolicLink(rootfs.resolve("var"), varDir);
                Files.createSymbolicLink(rootfs.resolve("tmp"), tmpDir);
                Files.createSymbolicLink(rootfs.resolve("proc"), java.nio.file.Paths.get("/proc"));
                Files.createSymbolicLink(rootfs.resolve("dev"), java.nio.file.Paths.get("/dev"));
                Files.createSymbolicLink(rootfs.resolve("sys"), java.nio.file.Paths.get("/sys"));
                Files.createSymbolicLink(rootfs.resolve("sdcard"), java.nio.file.Paths.get("/sdcard"));
            }
            boolean daily = "org.sailfishos.nativedesktop".equals(context.getPackageName()) && !QuickActivity.deviceChecks;
            var homePath = context.getFilesDir().toPath();
            {
                // Populate usr/share/lipstick/lipstick.conf with both canonical /usr/share/applications
                // and session-scoped work/usr/share/applications keys so Lipstick's LauncherModel fallback matches.
                var lipstickDir = root.resolve("usr/share/lipstick");
                DesktopFiles.ensureRealDir(root, lipstickDir);
                var lipstickConf = lipstickDir.resolve("lipstick.conf");
                Files.deleteIfExists(lipstickConf);
                String workIniPrefix = root.toString().replaceFirst("^/+", "").replace('/', '\\');
                var conf = new StringBuilder("[LauncherOrder]\n");
                for (int i = 0; i < DEFAULT_LAUNCHER_ORDER.length; i++) {
                    String f = DEFAULT_LAUNCHER_ORDER[i];
                    conf.append("usr\\share\\applications\\").append(f).append('=').append(i).append('\n');
                    conf.append(workIniPrefix).append("\\usr\\share\\applications\\").append(f).append('=').append(i).append('\n');
                }
                conf.append("\n[SystemApplications]\nlist = ");
                String[] sysApps = {
                        "voicecall-ui.desktop", "jolla-messages.desktop", "sailfish-browser.desktop",
                        "jolla-camera.desktop", "jolla-contacts.desktop", "store-client.desktop",
                        "jolla-gallery.desktop", "jolla-settings.desktop", "jolla-clock.desktop",
                        "sailfish-tutorial.desktop"
                };
                for (int i = 0; i < sysApps.length; i++) {
                    if (i > 0) conf.append(",\\\n");
                    conf.append("/usr/share/applications/").append(sysApps[i]);
                }
                conf.append('\n');
                Files.write(lipstickConf, conf.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
            {
                // Seed official Sailfish OS launcher order into ~/.config/lipstick/applications.menu on fresh installs
                // and perform a one-time migration for upgrades from earlier alphabetical layouts, while preserving any
                // custom icon ordering or folders the user creates afterwards.
                var menuFile = homePath.resolve(".config/lipstick/applications.menu");
                var orderMarker = homePath.resolve(".local/share/sailfish-native/launcher-order-v2");
                boolean needSeed = !Files.isRegularFile(menuFile) || (daily && !Files.isRegularFile(orderMarker));
                if (needSeed) {
                    Files.createDirectories(menuFile.getParent());
                    Files.deleteIfExists(homePath.resolve(".config/nemomobile/lipstick.conf"));
                    var xml = new StringBuilder("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<Menu>\n    <Name>Applications</Name>\n");
                    for (String f : DEFAULT_LAUNCHER_ORDER) {
                        xml.append("    <Filename>").append(f).append("</Filename>\n");
                    }
                    xml.append("</Menu>\n");
                    Files.write(menuFile, xml.toString().getBytes(java.nio.charset.StandardCharsets.UTF_8));
                    if (daily) {
                        Files.createDirectories(orderMarker.getParent());
                        Files.write(orderMarker, "2\n".getBytes(java.nio.charset.StandardCharsets.US_ASCII));
                    }
                }
            }
            var rng = new java.security.SecureRandom();
            var machineFile = daily ? homePath.resolve(".local/share/sailfish-native/machine-id") : root.resolve("machine-id.txt");
            if (!Files.isRegularFile(machineFile)) {
                Files.createDirectories(machineFile.getParent());
                byte[] random = new byte[16];
                rng.nextBytes(random);
                var hex = new StringBuilder(33);
                for (byte b : random) hex.append(String.format(java.util.Locale.ROOT, "%02x", b));
                hex.append('\n');
                Files.write(machineFile, hex.toString().getBytes(java.nio.charset.StandardCharsets.US_ASCII));
                Os.chmod(machineFile.toString(), 0600);
            }
            var imeiFile = daily ? homePath.resolve(".local/share/sailfish-native/imei") : root.resolve("imei.txt");
            if (!Files.isRegularFile(imeiFile)) {
                Files.createDirectories(imeiFile.getParent());
                int[] d = new int[15];
                d[0] = 3; d[1] = 5;
                for (int i = 2; i < 14; i++) d[i] = rng.nextInt(10);
                int sum = 0;
                for (int i = 0; i < 14; i++) {
                    int v = d[i];
                    if ((i & 1) == 1) { v *= 2; if (v > 9) v -= 9; }
                    sum += v;
                }
                d[14] = (10 - (sum % 10)) % 10;
                var imei = new StringBuilder(16);
                for (int digit : d) imei.append((char) ('0' + digit));
                imei.append('\n');
                Files.write(imeiFile, imei.toString().getBytes(java.nio.charset.StandardCharsets.US_ASCII));
                Os.chmod(imeiFile.toString(), 0600);
            }
            Files.createDirectories(root.resolve("etc"));
            var locDir = Files.createDirectories(root.resolve("etc/location"));
            Files.write(locDir.resolve("location.conf"),
                    ("[location]\nenabled=true\ngps\\enabled=true\ngps\\flight_mode=false\ncustom_mode=false\n")
                            .getBytes(java.nio.charset.StandardCharsets.UTF_8));
            Files.createDirectories(root.resolve("var/lib/dbus"));
            Files.createDirectories(root.resolve("var/cache/ssu"));
            // D-Bus uses the 32-hex machine-id; SSU deviceUid reads etc/unique-id (15-digit IMEI) when etc/machine-id is absent.
            var dbusMid = root.resolve("var/lib/dbus/machine-id");
            if (!Files.exists(dbusMid, java.nio.file.LinkOption.NOFOLLOW_LINKS)) Files.createSymbolicLink(dbusMid, machineFile);
            var uniqueId = root.resolve("etc/unique-id");
            if (!Files.exists(uniqueId, java.nio.file.LinkOption.NOFOLLOW_LINKS)) Files.createSymbolicLink(uniqueId, imeiFile);
            String rawMan = android.os.Build.MANUFACTURER == null ? "Android" : android.os.Build.MANUFACTURER.trim();
            String rawModel = android.os.Build.MODEL == null ? "SailfishNative" : android.os.Build.MODEL.trim();
            String man = rawMan.replaceAll("[^A-Za-z0-9 ._+-]", "").trim();
            if (man.isEmpty()) man = "Android";
            String model = rawModel.replaceAll("[^A-Za-z0-9 ._+-]", "").trim();
            if (model.isEmpty()) model = "SailfishNative";
            String slug = model.replaceAll("[^A-Za-z0-9._-]+", "-");
            String hwRelease = "NAME=\"" + man + " " + model + "\"\n"
                    + "ID=" + slug + "\n"
                    + "MER_HA_DEVICE=" + slug + "\n"
                    + "MER_HA_VENDOR=" + man + "\n"
                    + "VERSION=\"5.2.0.22 (Sailfish Native)\"\n"
                    + "VERSION_ID=5.2.0.22\n"
                    + "PRETTY_NAME=\"" + man + " " + model + "\"\n"
                    + "HOME_URL=\"https://sailfishos.org/\"\n";
            Files.write(root.resolve("etc/hw-release"), hwRelease.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            var boardDir = Files.createDirectories(root.resolve("usr/share/ssu/board-mappings.d"));
            Files.deleteIfExists(boardDir.resolve("05-xiaomi-vince.ini"));
            Files.deleteIfExists(boardDir.resolve("05-android-host.ini"));
            Files.deleteIfExists(root.resolve("var/cache/ssu/board-mappings.ini"));
            // Map the real host Android model (kept in etc/hw-release & prettyModel) to Sailfish's recognized
            // aarch64 community model "ginkgo" so store-api.jolla.com serves the full aarch64 catalog & banners
            // matching store-repository.jolla.com/ginkgo/aarch64/, while Settings -> About still shows host hardware.
            String boardIni = "[hwrelease.device]\nginkgo=" + slug + "\n\n[ginkgo]\n"
                    + "prettyModel=" + model + "\ndeviceManufacturer=" + man + "\ndeviceDesignation=ginkgo"
                    + "\nimg-arch=aarch64\nimg-type=fs\n\n[var-ginkgo]\nvendor=" + man + "\nmaintainer=sailfish-native\n";
            if (!"ginkgo".equals(slug)) {
                boardIni += "\n[" + slug + "]\nprettyModel=" + model + "\ndeviceManufacturer=" + man
                        + "\ndeviceDesignation=ginkgo\nimg-arch=aarch64\nimg-type=fs\n";
            }
            Files.write(boardDir.resolve("99-android-host.ini"), boardIni.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            var csdDir = Files.createDirectories(root.resolve("usr/share/csd/settings.d"));
            String hwFeatures = "[features]\n"
                    + "Feature_Display=1\n"
                    + "Feature_TouchScreen=1\n"
                    + "Feature_Battery=1\n"
                    + "Feature_USBCharging=1\n"
                    + "Feature_WLAN=1\n"
                    + "Feature_Bluetooth=1\n"
                    + "Feature_GPS=1\n"
                    + "Feature_BackCamera=1\n"
                    + "Feature_FrontCamera=1\n"
                    + "Feature_Microphone1=1\n"
                    + "Feature_Loudspeaker=1\n"
                    + "Feature_AudioPlayback=1\n"
                    + "Feature_VideoPlayback=1\n"
                    + "Feature_Vibrator=1\n"
                    + "Feature_DisplayBacklight=0\n"
                    + "Feature_LightSensor=0\n"
                    + "Feature_CellularVoice=0\n"
                    + "Feature_CellularData=0\n";
            Files.write(csdDir.resolve("99-android-hw-settings.ini"), hwFeatures.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            var defaultKeys = root.resolve("usr/share/libsailfishkeyprovider/storedkeys.ini");
            if (Files.isRegularFile(defaultKeys)) {
                var keysDir = Files.createDirectories(homePath.resolve(".local/share/system/privileged/Keys"));
                Os.chmod(keysDir.toString(), 0700);
                var storedKeys = keysDir.resolve("storedkeys.ini");
                if (!Files.exists(storedKeys, java.nio.file.LinkOption.NOFOLLOW_LINKS))
                    Files.copy(defaultKeys, storedKeys);
            }
        }
        var pb = new ProcessBuilder(new File(work, "ld-linux-aarch64.so.1").getPath(),
            "--inhibit-cache", new File(work, "quick").getPath()).directory(work);
        var env = pb.environment();
        env.clear();
        for (String name : new String[]{"LD_LIBRARY_PATH", "HOME", "TMPDIR", "XDG_RUNTIME_DIR", "QT_QPA_PLATFORM_PLUGIN_PATH"})
            env.put(name, work.getPath());
        env.put("XKB_CONFIG_ROOT", new File(work, "xkb").getPath());
        env.put("FONTCONFIG_FILE", config.getPath());
        env.put("QT_QPA_PLATFORM", "offscreen");
        env.put("QML_DISABLE_DISK_CACHE", "1");
        env.put("QT_PLUGIN_PATH", work.getPath());
        env.put("QT_WAYLAND_CLIENT_BUFFER_INTEGRATION", "sfos-shm");
        if (desktop) {
            env.put("SFOS_DESKTOP", "1");
            var root = work.toPath();
            GpuConfig gpuCfg = probeGpu(context, work);
            if (gpuCfg != null) {
                var gpu = Files.createDirectory(root.resolve("gpu"));
                // Qt links versioned libraries while Gecko/EmbedLite dlopens libEGL.so or libEGL.so.1;
                // route both through libangle-wayland.so (which dlopens libangle-egl.so internally) so
                // Qt and Gecko share the exact same ANGLE Vulkan-on-Wayland EGLDisplay.
                Files.createSymbolicLink(gpu.resolve("libGLESv2.so.2"), root.resolve("libangle-gles.so"));
                Files.createSymbolicLink(gpu.resolve("libGLESv2.so"), root.resolve("libangle-gles.so"));
                Files.createSymbolicLink(gpu.resolve("libangle-egl.so"), root.resolve("libangle-egl.so"));
                Files.createSymbolicLink(gpu.resolve("libEGL.so.1"), root.resolve("libangle-wayland.so"));
                Files.createSymbolicLink(gpu.resolve("libEGL.so"), root.resolve("libangle-wayland.so"));
                Files.createSymbolicLink(gpu.resolve("libvulkan.so.1"), root.resolve("libvulkan.so.1"));
                env.put("VK_DRIVER_FILES", gpuCfg.manifest.toString());
                env.put("ANGLE_DEFAULT_PLATFORM", "vulkan");
                env.put("XDG_SESSION_TYPE", "wayland");
                // Lipstick and the outer compositor advertise wl_shm, not linux-dmabuf.
                // MAILBOX allocates 4 swapchain images with zero FIFO wait so apps never block on buffer release.
                env.put("MESA_VK_WSI_DEBUG", "panvk".equals(gpuCfg.driver) ? "sw,linear" : "sw");
                env.put("MESA_VK_WSI_PRESENT_MODE", "mailbox");
                if ("turnip".equals(gpuCfg.driver)) env.put("TU_DEBUG", "hiprio");
                env.put("SFOS_GPU_DRIVER", gpuCfg.driver);
                var shaderCache = Files.createDirectories(context.getCacheDir().toPath().resolve("mesa-shader-cache"));
                env.put("MESA_SHADER_CACHE_DIR", shaderCache.toString());
                env.put("MESA_SHADER_CACHE_MAX_SIZE", "256M");
                env.put("SFOS_GPU", "1");
            } else env.put("mesa_glthread", "true");
            // NativeTouch already coalesces moves before Wayland delivery.
            env.put("QML_NO_TOUCH_COMPRESSION", "1");
            env.put("HOME", context.getFilesDir().getPath());
            env.put("XDG_CONFIG_HOME", context.getFilesDir() + "/.config");
            env.put("XDG_DATA_HOME", context.getFilesDir() + "/.local/share");
            env.put("XDG_CACHE_HOME", context.getCacheDir().getPath());
            boolean daily = "org.sailfishos.nativedesktop".equals(context.getPackageName()) && !QuickActivity.deviceChecks;
            var homePath = context.getFilesDir().toPath();
            var accountsDir = daily ? Files.createDirectories(homePath.resolve(".config/libaccounts-glib")) : work.toPath().resolve("store-data");
            var ssoDir = daily ? Files.createDirectories(homePath.resolve(".config/signond")) : Files.createDirectories(work.toPath().resolve("signon-data"));
            Os.chmod(accountsDir.toString(), 0700);
            Os.chmod(ssoDir.toString(), 0700);
            env.put("ACCOUNTS", accountsDir.toString());
            env.put("AG_PROVIDERS", work + "/usr/share/accounts/providers");
            env.put("AG_SERVICES", work + "/usr/share/accounts/services");
            env.put("AG_SERVICE_TYPES", work + "/usr/share/accounts/service_types");
            env.put("SSO_STORAGE_PATH", ssoDir.toString());
            env.put("SSO_PLUGINS_DIR", work + "/signon");
            env.put("SSO_EXTENSIONS_DIR", work + "/signon/extensions");
            env.put("SSO_CONFIG_FILE_DIR", work + "/etc");
            env.put("SSU_SANDBOX_DIR", work.getPath());
            env.put("PATH", work + "/bin");
            env.put("PYTHONHOME", work + "/usr");
            env.put("PYTHONPATH", work + "/usr/lib64/python3.11:" + work + "/usr/lib64/python3.11/lib-dynload:"
                    + work + "/usr/lib64/python3.11/site-packages:" + work + "/usr/lib/python3.11/site-packages");
            env.put("PYTHONDONTWRITEBYTECODE", "1");
            env.put("GI_TYPELIB_PATH", work + "/usr/lib64/girepository-1.0");
            env.put("GIO_EXTRA_MODULES", gio.getPath());
            env.put("QT_LOGGING_TO_CONSOLE", "1");
            var profile = new File(work, "profile");
            String databases = "user-db:user\nfile-db:" + work + "/etc/dconf/db/vendor-variant\nfile-db:" + work
                + "/etc/dconf/db/vendor\nfile-db:" + work + "/etc/dconf/db/nemo\nfile-db:" + work + "/display.db\n";
            Files.write(profile.toPath(), databases.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            env.put("DCONF_PROFILE", profile.getPath());
            env.put("XDG_DATA_DIRS", work + "/usr/share");
            env.put("GSETTINGS_SCHEMA_DIR", work + "/usr/share/glib-2.0/schemas");
            env.put("QML2_IMPORT_PATH", work + "/usr/lib64/qt5/qml:" + work);
            env.put("QT_PLUGIN_PATH", work + ":" + work + "/usr/lib64/qt5/plugins");
            env.put("SSL_CERT_DIR", "/system/etc/security/cacerts");
            String locale = locale(context, work.toPath());
            Files.write(work.toPath().resolve("etc/locale.conf"),
                    ("LANG=" + locale + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8));
            String langBase = locale.contains(".") ? locale.substring(0, locale.indexOf('.')) : locale;
            String language = langBase.startsWith("en") ? langBase : (langBase + ":en");
            env.put("LANG", locale);
            env.put("LC_MESSAGES", locale);
            env.put("LANGUAGE", language);
            var zones = work.toPath().resolve("usr/share/zoneinfo");
            var zone = java.util.TimeZone.getDefault();
            String id = zone.getID();
            env.put("TZDIR", zones.toString());
            if (id.matches("[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*") && Files.isRegularFile(zones.resolve(id))) {
                env.put("TZ", id);
            } else {
                // POSIX TZ expresses the offset west of UTC, the inverse of Android's offset.
                int minutes = zone.getOffset(System.currentTimeMillis()) / 60000;
                env.put("TZ", String.format(java.util.Locale.ROOT, "UTC%s%d:%02d", minutes < 0 ? "+" : "-",
                        Math.abs(minutes) / 60, Math.abs(minutes) % 60));
                id = "Etc/GMT";
            }
            String defaults = "tz = \"" + id + "\", useNitz = \"False\", autoTime = \"False\", guessTz = \"False\" .\n";
            Files.write(work.toPath().resolve("timed-defaults"), defaults.getBytes(java.nio.charset.StandardCharsets.US_ASCII));
        }
        return pb;
    }

    static ByteBuffer[] mapFrames(File work, java.util.Map<String, String> env, int width, int height) throws IOException {
        int length = QuickFrame.frameBytes(width, height);
        env.put("SFOS_WIDTH", Integer.toString(width));
        env.put("SFOS_HEIGHT", Integer.toString(height));
        try (var file = new java.io.RandomAccessFile(new File(work, "frames"), "rw")) {
            file.setLength(2L * length);
            var channel = file.getChannel();
            var mode = java.nio.channels.FileChannel.MapMode.READ_ONLY;
            return new ByteBuffer[]{channel.map(mode, 0, length), channel.map(mode, length, length)};
        }
    }

    static final class DirectBuffers {
        final ByteBuffer[] appSlots;
        final ByteBuffer bg;
        final ByteBuffer header;
        final ByteBuffer atlas;
        DirectBuffers(ByteBuffer[] appSlots, ByteBuffer bg, ByteBuffer header, ByteBuffer atlas) {
            this.appSlots = appSlots;
            this.bg = bg;
            this.header = header;
            this.atlas = atlas;
        }
    }

    static DirectBuffers mapDirect(File work, java.util.Map<String, String> env, int width, int height)
            throws IOException, ErrnoException {
        long frameBytes = (long) width * height * 4L;
        int headerSize = 4096;
        int atlasMax = 512 * 1024;
        long total = frameBytes * 4L + headerSize + atlasMax;
        File directFile = new File(work, "direct");
        try (var file = new java.io.RandomAccessFile(directFile, "rw")) {
            file.setLength(total);
            Os.chmod(directFile.getPath(), 0600);
            var ch = file.getChannel();
            var mode = java.nio.channels.FileChannel.MapMode.READ_ONLY;
            ByteBuffer[] slots = new ByteBuffer[]{
                ch.map(mode, 0L, frameBytes),
                ch.map(mode, frameBytes, frameBytes),
                ch.map(mode, frameBytes * 2L, frameBytes)
            };
            ByteBuffer bg = ch.map(mode, frameBytes * 3L, frameBytes);
            ByteBuffer header = ch.map(mode, frameBytes * 4L, headerSize).order(java.nio.ByteOrder.LITTLE_ENDIAN);
            ByteBuffer atlas = ch.map(mode, frameBytes * 4L + headerSize, atlasMax);
            env.put("SFOS_DIRECT_SHM", directFile.getPath());
            return new DirectBuffers(slots, bg, header, atlas);
        }
    }

    static void clean(File work) {
        try (var paths = Files.walk(work.toPath())) {
            paths.sorted(java.util.Comparator.reverseOrder()).forEach(path -> path.toFile().delete());
        } catch (IOException e) { Log.w(QuickActivity.TAG, "临时目录未清理", e); }
    }
}
