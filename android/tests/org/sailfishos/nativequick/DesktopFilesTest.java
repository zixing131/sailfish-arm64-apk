package org.sailfishos.nativequick;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

public final class DesktopFilesTest {
    private static ByteArrayInputStream bundle(String extra, String value) throws IOException {
        var bytes = new ByteArrayOutputStream();
        try (var z = new ZipOutputStream(bytes)) {
            z.putNextEntry(new ZipEntry(extra));
            z.write(value.getBytes(StandardCharsets.UTF_8));
            for (var name : new String[]{"jolla-startupwizard/main.qml", "jolla-settings/settings.qml",
                    "lipstick-jolla-home-qt5/main.qml", "lipstick-jolla-home-qt5/compositor.qml"}) {
                z.putNextEntry(new ZipEntry("usr/share/" + name));
                String body = name.endsWith("compositor.qml") ? "FileWatcher { fileName: \"/run/systemd/boot-status/init-done\" }" : "Item {}";
                if (name.equals("jolla-settings/settings.qml")) body = "import \"./pages\"\n" + body;
                z.write(("import QtQuick 2.0\n" + body).getBytes(StandardCharsets.UTF_8));
            }
        }
        return new ByteArrayInputStream(bytes.toByteArray());
    }

    public static void main(String[] args) throws IOException {
        var base = Files.createTempDirectory("sfos-desktop-test");
        try {
            var root = Files.createDirectory(base.resolve("test folder"));
            DesktopFiles.unpack(bundle("etc/dconf/db/vendor", "test"), root, base);
            var compositor = root.resolve("usr/share/lipstick-jolla-home-qt5/compositor.qml");
            assert Files.readString(compositor).contains(root.resolve("init-done").toString());
            assert !Files.exists(root.resolve("init-done"));
            var settings = root.resolve("usr/share/jolla-settings/settings.qml");
            assert Files.readString(settings).contains(settings.getParent().resolve("pages").toUri().toASCIIString());
            var file = root.resolve("usr/share/jolla-startupwizard/main.qml");
            assert Files.readString(file).startsWith("import \"" + file.getParent().toUri().toASCIIString() + "\"\nimport QtQuick");
            var clock = Files.createDirectory(base.resolve("clock"));
            String page = "usr/share/jolla-clock/pages/main/Timer.qml";
            DesktopFiles.unpack(bundle(page, "import \"../../common/DateUtils.js\" as DateUtils\nItem {}"), clock, base);
            assert Files.readString(clock.resolve(page)).contains(clock.resolve("usr/share/jolla-clock/common/DateUtils.js").toUri().toASCIIString() + "\" as DateUtils");
            try {
                DesktopFiles.unpack(bundle(page, "import \"../../../other\""), Files.createTempDirectory(base, "bad"), base);
                throw new AssertionError("cross-application import");
            } catch (IOException expected) { }
            var components = Files.createDirectory(base.resolve("components"));
            String gallery = "usr/share/silicacomponentgallery-qt5/componentgallery.qml";
            DesktopFiles.unpack(bundle(gallery, "import \"pages\"\nItem {}"), components, base);
            assert Files.readString(components.resolve(gallery)).contains(components.resolve(gallery).getParent().resolve("pages").toUri().toASCIIString());
            try {
                DesktopFiles.unpack(bundle(gallery, "import \"../jolla-settings\""), Files.createTempDirectory(base, "bad"), base);
                throw new AssertionError("component cross-application import");
            } catch (IOException expected) { }
            var keyboard = Files.createDirectory(base.resolve("keyboard"));
            String plugin = "usr/lib64/maliit/plugins/jolla-keyboard.qml";
            DesktopFiles.unpack(bundle(plugin, "Item {}"), keyboard, base);
            assert Files.readString(keyboard.resolve(plugin)).equals("Item {}");
            var layout = Files.createDirectory(base.resolve("layout"));
            String row = "usr/share/maliit/plugins/com/jolla/SpacebarRowDeadKey.qml";
            DesktopFiles.unpack(bundle(row, "import \"..\"\nItem {}"), layout, base);
            assert Files.readString(layout.resolve(row)).contains(layout.resolve("usr/share/maliit/plugins/com").toUri().toASCIIString());
            try {
                DesktopFiles.unpack(bundle(row, "import \"../..\""), Files.createTempDirectory(base, "bad"), base);
                throw new AssertionError("keyboard import outside its tree");
            } catch (IOException expected) { }
            var browser = Files.createDirectory(base.resolve("browser"));
            String web = "usr/share/sailfish-browser/browser.qml";
            DesktopFiles.unpack(bundle(web, "import \"shared\"\nItem {}"), browser, base);
            assert Files.readString(browser.resolve(web)).contains(browser.resolve(web).getParent().resolve("shared").toUri().toASCIIString());
            for (String data : new String[]{DesktopFiles.XUL + "omni.ja", "usr/lib64/mozembedlite/chrome/test.manifest", "usr/lib64/libsoftokn3.chk"}) {
                var target = Files.createTempDirectory(base, "webdata");
                DesktopFiles.unpack(bundle(data, "ok"), target, base);
                assert Files.readString(target.resolve(data)).equals("ok");
            }
            for (String path : new String[]{"usr/share/../../../escape", "/absolute", "usr/lib64/qt5/qml/a.so",
                    DesktopFiles.XUL + "other", "usr/lib64/other.chk", "usr/lib64/mozembedlite/../bad",
                    "usr/lib64/maliit/plugins/untrusted.qml"}) {
                try {
                    DesktopFiles.unpack(bundle(path, "../outside"), Files.createTempDirectory(base, "bad"), base);
                    throw new AssertionError(path);
                } catch (IOException expected) { }
            }
            assert !Files.exists(base.resolve("escape"));
            var addonRoot = Files.createTempDirectory(base, "addon");
            Files.createDirectories(addonRoot.resolve("usr/share/sailfish-native"));
            Files.writeString(addonRoot.resolve("usr/share/sailfish-native/applications.tsv"), "jolla-clock\tjolla-clock\t1.0\taarch64\n");
            var addonBin = Files.writeString(base.resolve("fake-meecalc"), "elf");
            var addonZip = new ByteArrayOutputStream();
            try (var z = new ZipOutputStream(addonZip)) {
                z.putNextEntry(new ZipEntry("usr/share/applications/harbour-meecalc.desktop"));
                z.write("[Desktop Entry]\nExec=harbour-meecalc\n".getBytes(StandardCharsets.UTF_8));
                z.putNextEntry(new ZipEntry("usr/share/icons/hicolor/172x172/apps/harbour-meecalc.png"));
                z.write("png172".getBytes(StandardCharsets.UTF_8));
                z.putNextEntry(new ZipEntry("usr/share/harbour-meecalc/qml/main.qml"));
                z.write("import \"harbour\"\nItem {}".getBytes(StandardCharsets.UTF_8));
            }
            if (java.io.File.separatorChar == '/') {
                DesktopFiles.bind(addonRoot, DesktopFiles.MEECALC, "1.0.10-1.3.1.jolla\taarch64", addonBin, addonZip.toByteArray());
                assert Files.isSymbolicLink(addonRoot.resolve("usr/share/themes/sailfish-default/silica/z2.0/icons/harbour-meecalc.png"));
                assert Files.isSymbolicLink(addonRoot.resolve("harbour-meecalc"));
                assert Files.readString(addonRoot.resolve("usr/share/sailfish-native/applications.tsv"))
                        .contains("harbour-meecalc\tharbour-meecalc\t1.0.10-1.3.1.jolla\taarch64\n");
            }
            var acctRoot = Files.createTempDirectory(base, "accounts");
            Files.createDirectories(acctRoot.resolve("usr/share/accounts/providers"));
            Files.writeString(acctRoot.resolve("usr/share/accounts/providers/jolla.provider"), "<tag>user-group:old</tag>");
            var acctZip = new ByteArrayOutputStream();
            try (var z = new ZipOutputStream(acctZip)) {
                z.putNextEntry(new ZipEntry("usr/share/accounts/providers/jolla.provider"));
                z.write("<provider id=\"jolla\"><tags><tag>user-group:account-jolla</tag><tag>keep</tag></tags></provider>".getBytes(StandardCharsets.UTF_8));
                z.putNextEntry(new ZipEntry("usr/share/accounts/ui/jolla.qml"));
                z.write("import \"sub\"\nItem {}".getBytes(StandardCharsets.UTF_8));
                z.putNextEntry(new ZipEntry("etc/os-release"));
                z.write("VERSION_ID=5.2.0.22\n".getBytes(StandardCharsets.UTF_8));
                z.putNextEntry(new ZipEntry("etc/signond.conf"));
                z.write("[General]\n".getBytes(StandardCharsets.UTF_8));
                z.putNextEntry(new ZipEntry("usr/share/libsailfishkeyprovider/storedkeys.ini"));
                z.write("[jolla]\n".getBytes(StandardCharsets.UTF_8));
            }
            DesktopFiles.unpackAccounts(new ByteArrayInputStream(acctZip.toByteArray()), acctRoot);
            String jollaXml = Files.readString(acctRoot.resolve("usr/share/accounts/providers/jolla.provider"));
            assert !jollaXml.contains("user-group:") && jollaXml.contains("<tag>keep</tag>");
            assert Files.readString(acctRoot.resolve("usr/share/accounts/ui/jolla.qml"))
                    .contains(acctRoot.resolve("usr/share/accounts/ui/sub").toUri().toASCIIString());
            assert Files.readString(acctRoot.resolve("etc/os-release")).contains("5.2.0.22");
            var badAcct = new ByteArrayOutputStream();
            try (var z = new ZipOutputStream(badAcct)) {
                z.putNextEntry(new ZipEntry("usr/bin/untrusted"));
                z.write("bad".getBytes(StandardCharsets.UTF_8));
            }
            try {
                DesktopFiles.unpackAccounts(new ByteArrayInputStream(badAcct.toByteArray()), Files.createTempDirectory(base, "badacct"));
                throw new AssertionError("disallowed accounts entry");
            } catch (IOException expected) { }
        } finally {
            try (var tree = Files.walk(base)) {
                for (var p : tree.sorted(java.util.Comparator.reverseOrder()).toList()) Files.delete(p);
            }
        }
    }
}
