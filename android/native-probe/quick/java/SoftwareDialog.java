package org.sailfishos.nativequick;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.net.Uri;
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
    private static final String INFO = "支持直接安装本地 Sailfish ARM64 (aarch64) 原生软件与纯 QML (noarch) 的 .rpm 安装包（gzip / zstd / xz）。\n"
            + "安装或卸载后，退出并重新打开桌面即可生效。";
    private static WeakReference<QuickActivity> picker = new WeakReference<>(null);

    private SoftwareDialog() {}

    private static boolean unlocked(QuickActivity a) {
        return "org.sailfishos.nativedesktop".equals(a.getPackageName()) && !QuickActivity.deviceChecks
                && !a.isFinishing() && !a.isDestroyed() && QuickRuntime.keyguard(a) == 1;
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
                        if (a.videoForeground() && unlocked(a)) notice(a, "无法读取本地软件列表：" + e.getMessage());
                    });
                }
            }, "LocalRpmStatus").start();
        });
    }

    private static void showManager(QuickActivity a, List<LocalRpm.PackageInfo> installed) {
        var builder = new AlertDialog.Builder(a).setTitle("本地软件 (" + installed.size() + ")");
        if (installed.isEmpty()) {
            builder.setMessage(INFO + "\n\n当前未安装本地 RPM 软件。");
        } else {
            String[] labels = new String[installed.size()];
            for (int i = 0; i < installed.size(); i++) {
                var p = installed.get(i);
                labels[i] = p.displayName + " (" + p.version + " · " + p.arch + ") — 点击卸载";
            }
            builder.setItems(labels, (d, which) -> confirmRemove(a, installed.get(which)));
        }
        builder.setPositiveButton("安装本地 RPM", (d, which) -> pick(a, (AlertDialog) d))
               .setNegativeButton("关闭", null)
               .show();
    }

    private static void notice(QuickActivity a, String message) {
        new AlertDialog.Builder(a).setTitle("本地软件").setMessage(message).setPositiveButton("知道了", null).show();
    }

    private static void pick(QuickActivity a, AlertDialog dialog) {
        if (!dialog.getWindow().getDecorView().hasWindowFocus() || !unlocked(a)) return;
        picker = new WeakReference<>(a);
        try {
            a.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).addCategory(Intent.CATEGORY_OPENABLE)
                    .setType("*/*").addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION), PICK_RPM);
        } catch (ActivityNotFoundException | SecurityException e) {
            picker.clear();
            notice(a, "无法打开系统文件选择器。");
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
            else notice(a, "请选择一个系统文件选择器提供的本地 RPM 文件。");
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

    private static void confirmInstall(QuickActivity a, Uri uri) {
        var dialog = new AlertDialog.Builder(a).setTitle("安装本地 RPM？")
                .setMessage(INFO + "\n确认后将解析并校验 ARM64/noarch 架构，同名应用将更新。")
                .setNegativeButton("取消", null).setPositiveButton("确认安装", null).show();
        var button = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        button.setOnClickListener(v -> {
            if (!v.hasWindowFocus() || !unlocked(a)) return;
            button.setEnabled(false);
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setEnabled(false);
            dialog.setCancelable(false);
            dialog.setMessage("正在解压并安装 RPM…");
            var active = new AtomicBoolean(true);
            v.getViewTreeObserver().addOnWindowFocusChangeListener(focused -> {
                if (!focused) active.set(false);
            });
            new Thread(() -> {
                String msg;
                try {
                    var home = a.getFilesDir().toPath();
                    if (!active.get() || !unlocked(a)) throw new IOException("已取消");
                    try (var input = a.getContentResolver().openInputStream(uri)) {
                        if (input == null || !active.get() || !unlocked(a)) throw new IOException("无法读取所选文件");
                        var info = LocalRpm.installRpm(home, new FilterInputStream(input) {
                            private int checked(int n) throws IOException {
                                if (!active.get() || (n < 0 && !unlocked(a))) throw new IOException("安装已中断");
                                return n;
                            }
                            @Override public int read() throws IOException { return checked(super.read()); }
                            @Override public int read(byte[] b, int off, int len) throws IOException {
                                return checked(super.read(b, off, len));
                            }
                        }, LocalRpm.nativeDecompressor(a));
                        String kind = info.mode.equals("elf") ? "ARM64 原生程序" : "QML 应用";
                        msg = "已安装 " + info.displayName + " " + info.version + "（" + kind + "）。\n请退出并重新打开桌面。";
                    }
                } catch (IOException | RuntimeException e) {
                    msg = "安装失败：" + (e.getMessage() == null ? e.getClass().getSimpleName() : e.getMessage());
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

    private static void confirmRemove(QuickActivity a, LocalRpm.PackageInfo info) {
        var dialog = new AlertDialog.Builder(a).setTitle("卸载 " + info.displayName + "？")
                .setMessage("包名：" + info.pkg + "\n版本：" + info.version + " (" + info.arch + ")\n卸载将保留应用的用户数据。")
                .setNegativeButton("取消", null).setPositiveButton("确认卸载", null).show();
        var button = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        button.setOnClickListener(v -> {
            if (!v.hasWindowFocus() || !unlocked(a)) return;
            button.setEnabled(false);
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setEnabled(false);
            dialog.setCancelable(false);
            dialog.setMessage("正在卸载 " + info.displayName + "…");
            new Thread(() -> {
                String msg;
                try {
                    boolean ok = LocalRpm.removeApp(a.getFilesDir().toPath(), info.app);
                    msg = ok ? "已卸载 " + info.displayName + "。请退出并重新打开桌面。" : "未找到可卸载的安装目录。";
                } catch (IOException | RuntimeException e) {
                    msg = "卸载失败：" + e.getMessage();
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
