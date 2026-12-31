package org.sailfishos.nativequick;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;
import android.view.ViewTreeObserver;

import java.io.FilterInputStream;
import java.io.IOException;
import java.lang.ref.WeakReference;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;

final class SoftwareDialog {
    private static final int PICK_RPM = 0x5250;
    private static final String INFO = Tr.s("支持直接安装本地 Sailfish ARM64 (aarch64) 原生软件、纯 QML (noarch) 应用与系统组件 .rpm 安装包（gzip / zstd / xz）。\n", "Installs local Sailfish .rpm packages: ARM64 (aarch64) apps, QML (noarch) apps and system components (gzip / zstd / xz).\n")
            + Tr.s("桌面运行中安装会自动解析并下载 RPM 依赖（Requires）且即时生效；离线安装则会在首次启动时自动补齐依赖。", "While Sailfish is running, dependencies are downloaded and the app is ready at once. Otherwise they are added the next time it starts.");
    private static WeakReference<QuickActivity> picker = new WeakReference<>(null);

    private SoftwareDialog() {}

    private static boolean unlocked(QuickActivity a) {
        return "org.sailfishos.nativedesktop".equals(a.getPackageName()) && !QuickActivity.deviceChecks
                && !a.isFinishing() && !a.isDestroyed();
    }

    static void show(QuickActivity a) {
        a.runOnUiThread(() -> {
            if (!a.videoForeground() || !unlocked(a) || picker.get() == a) return;
            new Thread(() -> {
                try {
                    Path home = a.getFilesDir().toPath();
                    var list = new ArrayList<>(LocalRpm.listInstalled(home));
                    if (LocalRpm.installed(home) && list.stream().noneMatch(p -> p.app.equals(LocalRpm.APP))) {
                        list.add(new LocalRpm.PackageInfo(LocalRpm.APP, LocalRpm.APP, "1.0.3-1", "noarch",
                                "qml", "usr/share/" + LocalRpm.APP + "/qml/" + LocalRpm.APP + ".qml", "JollaWetter", LocalRpm.APP));
                    }
                    a.runOnUiThread(() -> {
                        if (!a.videoForeground() || !unlocked(a)) return;
                        showManager(a, list);
                    });
                } catch (IOException | SecurityException e) {
                    a.runOnUiThread(() -> {
                        if (a.videoForeground() && unlocked(a)) notice(a, Tr.s("无法读取本地软件列表：", "Could not read the list of local software: ") + e.getMessage());
                    });
                }
            }, "LocalRpmStatus").start();
        });
    }

    private static void showManager(QuickActivity a, List<LocalRpm.PackageInfo> installed) {
        var builder = new AlertDialog.Builder(a).setTitle(Tr.s("本地软件 (", "Local software (") + installed.size() + ")");
        if (installed.isEmpty()) {
            builder.setMessage(INFO + Tr.s("\n\n当前未安装本地 RPM 软件。", "\n\nNo local RPM software is installed."));
        } else {
            String[] labels = new String[installed.size()];
            for (int i = 0; i < installed.size(); i++) {
                var p = installed.get(i);
                labels[i] = p.displayName + " (" + p.version + " · " + p.arch + Tr.s(") — 点击卸载", ") — tap to uninstall");
            }
            builder.setItems(labels, (d, which) -> confirmRemove(a, installed.get(which)));
        }
        builder.setPositiveButton(Tr.s("安装本地 RPM", "Install local RPM"), (d, which) -> pick(a, (AlertDialog) d))
               .setNegativeButton(Tr.s("关闭", "Close"), null)
               .show();
    }

    private static void notice(QuickActivity a, String message) {
        new AlertDialog.Builder(a).setTitle(Tr.s("本地软件", "Local software")).setMessage(message).setPositiveButton(Tr.s("知道了", "OK"), null).show();
    }

    private static void pick(QuickActivity a, AlertDialog dialog) {
        if (!dialog.getWindow().getDecorView().hasWindowFocus() || !unlocked(a)) return;
        picker = new WeakReference<>(a);
        try {
            a.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("*/*").addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION), PICK_RPM);
        } catch (ActivityNotFoundException | SecurityException e) {
            picker.clear();
            notice(a, Tr.s("无法打开系统文件选择器。", "Could not open the file picker."));
        }
    }

    static boolean result(QuickActivity a, int request, int result, Intent data) {
        if (request != PICK_RPM) return false;
        if (picker.get() != a) return true;
        picker.clear();
        if (result != Activity.RESULT_OK || data == null || !unlocked(a)) return true;
        Uri uri = data.getData();
        boolean valid = uri != null && "content".equals(uri.getScheme()) && uri.getAuthority() != null
                && !uri.getAuthority().isEmpty() && data.getClipData() == null;
        var decor = a.getWindow().getDecorView();
        Runnable prompt = () -> {
            if (!a.videoForeground() || !unlocked(a)) return;
            if (valid) confirmInstall(a, uri);
            else notice(a, Tr.s("请选择一个系统文件选择器提供的本地 RPM 文件。", "Choose a local RPM file from the file picker."));
        };
        if (decor.hasWindowFocus()) decor.post(prompt);
        else decor.getViewTreeObserver().addOnWindowFocusChangeListener(new ViewTreeObserver.OnWindowFocusChangeListener() {
            @Override public void onWindowFocusChanged(boolean focused) {
                if (!focused) return;
                decor.getViewTreeObserver().removeOnWindowFocusChangeListener(this);
                decor.post(prompt);
            }
        });
        return true;
    }

    private static String[] queryFileInfo(QuickActivity a, Uri uri) {
        String name = uri.getLastPathSegment();
        long size = -1;
        try (Cursor c = a.getContentResolver().query(uri,
                new String[]{OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE}, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int ni = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (ni >= 0 && !c.isNull(ni)) name = c.getString(ni);
                int si = c.getColumnIndex(OpenableColumns.SIZE);
                if (si >= 0 && !c.isNull(si)) size = c.getLong(si);
            }
        } catch (RuntimeException ignored) {}
        if (name == null || name.isEmpty()) name = Tr.s("未知文件", "unknown file");
        String sizeText = size < 0 ? ""
                : size >= 1024L * 1024 ? String.format(java.util.Locale.ROOT, "%.1f MB", size / (1024.0 * 1024.0))
                : size >= 1024L ? String.format(java.util.Locale.ROOT, "%.1f KB", size / 1024.0)
                : (size + " B");
        return new String[]{name, sizeText};
    }

    private static void confirmInstall(QuickActivity a, Uri uri) {
        String[] fi = queryFileInfo(a, uri);
        final String displayName = fi[0];
        String fileLine = Tr.s("已选文件：", "Selected file: ") + displayName + (fi[1].isEmpty() ? "" : Tr.s("（", " (") + fi[1] + Tr.s("）", ")")) + "\n\n";
        var dialog = new AlertDialog.Builder(a).setTitle(Tr.s("安装本地 RPM？", "Install local RPM?"))
                .setMessage(fileLine + INFO + Tr.s("\n确认后将解析并校验 ARM64/noarch 架构，同名应用将更新。", "\nThe package is checked for ARM64 or noarch first. An app with the same name is updated."))
                .setNegativeButton(Tr.s("取消", "Cancel"), null).setPositiveButton(Tr.s("确认安装", "Install"), null).show();
        var button = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        button.setOnClickListener(v -> {
            if (!v.hasWindowFocus() || !unlocked(a)) return;
            button.setEnabled(false);
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setEnabled(false);
            dialog.setCancelable(false);
            dialog.setMessage(Tr.s("正在解析 RPM 与自动安装依赖…", "Reading the RPM and installing dependencies…"));
            var active = new AtomicBoolean(true);
            v.getViewTreeObserver().addOnWindowFocusChangeListener(focused -> {
                if (!focused) active.set(false);
            });
            new Thread(() -> {
                String msg;
                try {
                    var home = a.getFilesDir().toPath();
                    if (!active.get() || !unlocked(a)) throw new IOException(Tr.s("已取消", "Cancelled"));
                    try (var input = a.getContentResolver().openInputStream(uri)) {
                        if (input == null || !active.get() || !unlocked(a)) throw new IOException(Tr.s("无法读取所选文件", "Could not read the selected file"));
                        var checkedIn = new FilterInputStream(input) {
                            private int checked(int n) throws IOException {
                                if (!active.get() || (n < 0 && !unlocked(a))) throw new IOException(Tr.s("安装已中断", "Installation was interrupted"));
                                return n;
                            }
                            @Override public int read() throws IOException { return checked(super.read()); }
                            @Override public int read(byte[] b, int off, int len) throws IOException {
                                return checked(super.read(b, off, len));
                            }
                        };
                        java.io.File work = a.sessionWork;
                        Process child = a.child;
                        boolean live = work != null && child != null && child.isAlive()
                                && new java.io.File(work, "sfos-cli").exists()
                                && new java.io.File(work, "device-bus").exists();
                        if (live) {
                            msg = installLiveViaPackageKit(a, work, checkedIn, displayName);
                        } else {
                            var info = LocalRpm.installRpm(home, checkedIn, LocalRpm.nativeDecompressor(a));
                            String kind = info.mode.equals("elf") ? Tr.s("ARM64 原生程序", "ARM64 app")
                                    : info.mode.equals("lib") ? Tr.s("系统组件/运行库", "system component or library") : Tr.s("QML 应用", "QML app");
                            msg = Tr.s("已安装 ", "Installed ") + info.displayName + " " + info.version + Tr.s("（", " (") + kind
                                    + Tr.s("）。\n请重新打开桌面，首次启动将自动补齐所需依赖。", ").\nOpen Sailfish again. Missing dependencies are added at first start.");
                        }
                    }
                } catch (IOException | RuntimeException e) {
                    msg = Tr.s("安装失败：", "Installation failed: ") + (e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage());
                }
                final String finalMsg = msg;
                a.runOnUiThread(() -> {
                    boolean visible = active.get() && v.hasWindowFocus() && unlocked(a);
                    dialog.dismiss();
                    if (visible) notice(a, finalMsg);
                });
            }, "LocalRpmInstall").start();
        });
    }

    private static String installLiveViaPackageKit(QuickActivity a, java.io.File work, java.io.InputStream in,
                                                   String displayName)
            throws IOException {
        java.io.File tmpDir = new java.io.File(work, "tmp");
        if (!tmpDir.isDirectory() && !tmpDir.mkdirs()) throw new IOException(Tr.s("无法创建临时目录", "Could not create a temporary folder"));
        java.io.File tmpRpm = new java.io.File(tmpDir, "pick-" + java.util.UUID.randomUUID().toString().substring(0, 8) + ".rpm");
        try {
            byte[] buf = new byte[65536];
            long total = 0;
            byte[] head = new byte[4];
            int headLen = 0;
            boolean magicChecked = false;
            try (var out = new java.io.FileOutputStream(tmpRpm)) {
                for (int n; (n = in.read(buf)) != -1; ) {
                    if (headLen < 4) {
                        int take = Math.min(4 - headLen, n);
                        System.arraycopy(buf, 0, head, headLen, take);
                        headLen += take;
                    }
                    if (!magicChecked && headLen == 4) {
                        magicChecked = true;
                        int m0 = head[0] & 0xff, m1 = head[1] & 0xff, m2 = head[2] & 0xff, m3 = head[3] & 0xff;
                        if (m0 != 0xed || m1 != 0xab || m2 != 0xee || m3 != 0xdb) {
                            String kind = (m0 == 0x50 && m1 == 0x4b && m2 == 0x03 && m3 == 0x04)
                                    ? Tr.s("检测到 ZIP 压缩包而非 RPM", "this is a ZIP file, not an RPM")
                                    : String.format(java.util.Locale.ROOT, Tr.s("文件头 0x%02x%02x%02x%02x 非 RPM 魔数", "file header 0x%02x%02x%02x%02x is not an RPM"), m0, m1, m2, m3);
                            throw new IOException(Tr.s("所选文件不是有效的 RPM 安装包（", "The selected file is not a valid RPM (") + kind + Tr.s("）：", "): ") + displayName);
                        }
                    }
                    total += n;
                    if (total > 2048L * 1024 * 1024) throw new IOException(Tr.s("RPM 文件超过 2 GB 限制", "The RPM is over the 2 GB limit"));
                    out.write(buf, 0, n);
                }
            }
            if (headLen < 4) throw new IOException(Tr.s("所选文件过小，不是有效的 RPM 安装包：", "The selected file is too small to be an RPM: ") + displayName);
            android.util.Log.i(QuickActivity.TAG, String.format(java.util.Locale.ROOT,
                    "SFOS_LOCAL_RPM_PICK bytes=%d head=%02x%02x%02x%02x name=%s file=%s",
                    total, head[0] & 0xff, head[1] & 0xff, head[2] & 0xff, head[3] & 0xff, displayName, tmpRpm.getName()));
            var pb = new ProcessBuilder(
                    new java.io.File(work, "ld-linux-aarch64.so.1").getPath(),
                    "--inhibit-cache",
                    new java.io.File(work, "sfos-cli").getPath(),
                    "pkcon", "install-local", tmpRpm.getPath()
            ).directory(work).redirectErrorStream(true);
            var env = pb.environment();
            env.clear();
            env.put("LD_LIBRARY_PATH", work.getPath());
            env.put("HOME", a.getFilesDir().getPath());
            env.put("SFOS_REAL_HOME", a.getFilesDir().getPath());
            env.put("XDG_RUNTIME_DIR", work.getPath());
            env.put("SFOS_RUNTIME", work.getPath());
            env.put("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=" + new java.io.File(work, "device-bus").getPath());
            env.put("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + new java.io.File(work, "user-bus").getPath());
            Process p = pb.start();
            var sb = new StringBuilder();
            try (var reader = new java.io.BufferedReader(new java.io.InputStreamReader(p.getInputStream(),
                    java.nio.charset.StandardCharsets.UTF_8))) {
                for (String ln; (ln = reader.readLine()) != null; ) {
                    if (sb.length() < 4096) sb.append(ln).append('\n');
                }
            }
            int code;
            try {
                if (!p.waitFor(600, java.util.concurrent.TimeUnit.SECONDS)) {
                    p.destroyForcibly();
                    throw new IOException(Tr.s("安装依赖超时，请检查网络连接后重试", "Installing dependencies timed out. Check your connection and try again"));
                }
                code = p.exitValue();
            } catch (InterruptedException e) {
                p.destroyForcibly();
                Thread.currentThread().interrupt();
                throw new IOException(Tr.s("安装被中断", "Installation was interrupted"));
            }
            if (code != 0) {
                String err = sb.toString().trim();
                throw new IOException(err.isEmpty() ? (Tr.s("PackageKit 安装失败 (code=", "PackageKit installation failed (code=") + code + ")") : err);
            }
            return Tr.s("已热安装完成，并自动解析下载所需 RPM 依赖！\n无需重启桌面即可直接打开使用。", "Installed, including its dependencies.\nYou can open it now without restarting.");
        } finally {
            tmpRpm.delete();
        }
    }

    private static void confirmRemove(QuickActivity a, LocalRpm.PackageInfo info) {
        var dialog = new AlertDialog.Builder(a).setTitle(Tr.s("卸载 ", "Uninstall ") + info.displayName + Tr.s("？", "?"))
                .setMessage(Tr.s("包名：", "Package: ") + info.pkg + Tr.s("\n版本：", "\nVersion: ") + info.version + " (" + info.arch + Tr.s(")\n卸载将保留应用的用户数据。", ")\nThe app's user data is kept."))
                .setNegativeButton(Tr.s("取消", "Cancel"), null).setPositiveButton(Tr.s("确认卸载", "Uninstall"), null).show();
        var button = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        button.setOnClickListener(v -> {
            if (!v.hasWindowFocus() || !unlocked(a)) return;
            button.setEnabled(false);
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setEnabled(false);
            dialog.setCancelable(false);
            dialog.setMessage(Tr.s("正在卸载 ", "Uninstalling ") + info.displayName + "…");
            new Thread(() -> {
                String msg;
                try {
                    boolean ok = LocalRpm.removeApp(a.getFilesDir().toPath(), info.app);
                    msg = ok ? Tr.s("已卸载 ", "Uninstalled ") + info.displayName + Tr.s("。请退出并重新打开桌面。", ". Close and open Sailfish again.") : Tr.s("未找到可卸载的安装目录。", "No installed folder was found.");
                } catch (IOException | RuntimeException e) {
                    msg = Tr.s("卸载失败：", "Uninstall failed: ") + e.getMessage();
                }
                final String finalMsg = msg;
                a.runOnUiThread(() -> {
                    dialog.dismiss();
                    if (a.videoForeground() && unlocked(a)) notice(a, finalMsg);
                });
            }, "LocalRpmRemove").start();
        });
    }
}
