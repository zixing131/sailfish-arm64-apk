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
import java.util.concurrent.atomic.AtomicBoolean;

final class SoftwareDialog {
    private static final int PICK_RPM = 0x5250;
    private static final String INFO = "仅支持已批准的 JollaWetter 1.0.3-1.noarch.rpm。\n"
            + "天气应用会联网获取天气，不读取定位。\n退出并重新打开桌面后生效。卸载保留应用数据。";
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
                    boolean installed = LocalRpm.installed(a.getFilesDir().toPath());
                    a.runOnUiThread(() -> {
                        if (!a.videoForeground() || !unlocked(a)) return;
                        if (installed) confirm(a, null);
                        else new AlertDialog.Builder(a).setTitle("本地软件 · JollaWetter 未安装")
                                .setMessage(INFO + "\n选择文件后需手动确认安装。校验失败不会替换原包。")
                                .setPositiveButton("选择 RPM 文件", (d, which) -> pick(a, (AlertDialog) d))
                                .setNegativeButton("取消", null).show();
                    });
                } catch (IOException | SecurityException e) {
                    a.runOnUiThread(() -> {
                        if (a.videoForeground() && unlocked(a)) notice(a, "无法验证本地软件，原文件未改动。");
                    });
                }
            }, "LocalRpmStatus").start();
        });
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
        // Android can deliver the picker result before onResume and window focus.
        var decor = a.getWindow().getDecorView();
        Runnable prompt = () -> {
            if (!a.videoForeground() || !unlocked(a)) return;
            if (valid) confirm(a, uri);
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

    private static void confirm(QuickActivity a, Uri uri) {
        boolean install = uri != null;
        String action = install ? "安装" : "卸载";
        var dialog = new AlertDialog.Builder(a).setTitle(install ? "安装 JollaWetter？" : "本地软件 · JollaWetter 已安装")
                .setMessage(INFO + (install ? "\n确认后才会读取并校验所选文件，不覆盖已有安装。" : "\n仅移除已批准的 RPM 文件。"))
                .setNegativeButton("取消", null).setPositiveButton("确认" + action, null).show();
        var button = dialog.getButton(AlertDialog.BUTTON_POSITIVE);
        button.setOnClickListener(v -> {
            // The dialog, not the activity, owns window focus while confirming.
            if (!v.hasWindowFocus() || !unlocked(a)) return;
            button.setEnabled(false);
            dialog.getButton(AlertDialog.BUTTON_NEGATIVE).setEnabled(false);
            dialog.setCancelable(false);
            dialog.setMessage("正在" + action + " JollaWetter…");
            var active = new AtomicBoolean(true);
            v.getViewTreeObserver().addOnWindowFocusChangeListener(focused -> {
                if (!focused) active.set(false);
            });
            new Thread(() -> {
                boolean changed = change(a, uri, active);
                a.runOnUiThread(() -> {
                    boolean visible = active.get() && v.hasWindowFocus() && unlocked(a);
                    dialog.dismiss();
                    if (visible) notice(a, changed ? "已" + action + " JollaWetter。请退出并重新打开桌面。"
                            : action + "失败，未覆盖原包。请检查文件和批准版本。");
                });
            }, "LocalRpmChange").start();
        });
    }

    private static boolean change(QuickActivity a, Uri uri, AtomicBoolean active) {
        boolean installed = false;
        try {
            var home = a.getFilesDir().toPath();
            if (!active.get() || !unlocked(a)) return false;
            if (uri == null) return LocalRpm.remove(home);
            try (var input = a.getContentResolver().openInputStream(uri)) {
                if (input == null || !active.get() || !unlocked(a)) return false;
                // A document provider can block until after the screen locks, even on the final EOF read.
                LocalRpm.install(home, new FilterInputStream(input) {
                    private int checked(int n) throws IOException {
                        if (!active.get() || (n < 0 && !unlocked(a))) throw new IOException();
                        return n;
                    }
                    @Override public int read() throws IOException { return checked(super.read()); }
                    @Override public int read(byte[] b, int off, int len) throws IOException {
                        return checked(super.read(b, off, len));
                    }
                });
                installed = true;
            }
            return true;
        } catch (IOException | RuntimeException e) {
            return installed; // Closing the provider after publication cannot undo installation.
        }
    }
}
