package org.sailfishos.nativeprobe;

import android.app.Activity;
import android.os.Bundle;
import android.os.SystemClock;
import android.system.Os;
import android.util.Log;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;

public final class NativeActivity extends Activity {
    private TextView output;
    private Button start;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        var layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setFitsSystemWindows(true);
        start = new Button(this);
        start.setText("运行 Sailfish 5.2 ARM64 原生测试");
        start.setOnClickListener(v -> {
            start.setEnabled(false);
            output.setText("正在启动独立进程…\n");
            new Thread(this::probe, "SailfishNative").start();
        });
        layout.addView(start);
        output = new TextView(this);
        output.setTextIsSelectable(true);
        output.setPadding(32, 20, 32, 20);
        var scroll = new ScrollView(this);
        scroll.addView(output);
        layout.addView(scroll);
        setContentView(layout);
        if (state == null) start.performClick();
    }

    private static String run(ProcessBuilder command, String stage, StringBuilder stages) throws Exception {
        long before = SystemClock.elapsedRealtime();
        Process child = command.start();
        try {
            if (!child.waitFor(20, TimeUnit.SECONDS)) throw new java.io.IOException(stage + " 超时");
            String text = new String(Files.readAllBytes(command.redirectOutput().file().toPath()),
                java.nio.charset.StandardCharsets.UTF_8);
            if (child.exitValue() != 0) {
                String signal = child.exitValue() == 159 ? " (可能为 SIGSYS)" : "";
                stages.append(stage).append(" exit=").append(child.exitValue()).append(signal).append('\n').append(text);
                return null;
            }
            stages.append(stage).append(" OK ").append(SystemClock.elapsedRealtime() - before).append(" ms\n");
            return text;
        } finally {
            if (child.isAlive()) child.destroyForcibly();
        }
    }

    private void probe() {
        String result;
        File work = null;
        var stages = new StringBuilder();
        try {
            var app = getApplicationInfo();
            var lib = new File(app.nativeLibraryDir);
            work = Files.createTempDirectory(getCacheDir().toPath(), "native-").toFile();
            // Android extracts lib*.so only. Restore the Sailfish SONAMEs as links, not writable copies.
            for (File file : lib.listFiles()) {
                String name = file.getName();
                if (name.startsWith("libsf_") && name.endsWith(".so")) {
                    Os.symlink(file.getPath(), new File(work, name.substring(6, name.length() - 3)).getPath());
                }
            }
            var log = new File(work, "result.txt");
            var command = new ProcessBuilder().directory(work).redirectErrorStream(true).redirectOutput(log);
            String loader = new File(work, "ld-linux-aarch64.so.1").getPath();
            String python = new File(work, "python3.11").getPath();
            var env = command.environment();
            env.clear();
            env.put("HOME", work.getPath());
            env.put("PYTHONHOME", work.getPath());
            env.put("PYTHONPATH", work + ":" + app.sourceDir + "/stdlib");
            env.put("LD_LIBRARY_PATH", work.getPath());
            stages.append("Android uid=").append(app.uid).append("\n");
            String version = run(command.command(loader, "--version"), "glibc", stages);
            if (version == null) throw new java.io.IOException("动态加载器无法启动");
            stages.append(version.split("\n", 2)[0]).append('\n');
            boolean verified = run(command.command(loader, "--verify", python), "Python ELF", stages) != null;
            boolean pythonReady = run(command.command(loader, "--inhibit-cache", "--list", python),
                "Python 依赖", stages) != null;
            boolean qtReady = run(command.command(loader, "--inhibit-cache", "--list",
                new File(work, "libQt5Qml.so.5").getPath()), "Qt QML 依赖", stages) != null;
            if (!verified || !pythonReady || !qtReady) {
                result = stages + "FAIL · 依赖检查未通过，未执行性能测试";
            } else {
                String text = run(command.command(loader, "--inhibit-cache", python, "-B", "-S", "-P", "-u",
                    "-m", "sfos_check", Integer.toString(app.uid), lib.getPath()), "原生自检", stages);
                result = stages.toString() + (text == null ? "FAIL" : text + (text.contains("SFOS_NATIVE_OK") ? "PASS" : "FAIL"));
            }
        } catch (Exception e) {
            result = stages + "FAIL " + e.getMessage();
        } finally {
            if (work != null) {
                var files = work.listFiles();
                if (files != null) for (var file : files) file.delete();
                work.delete();
            }
        }
        Log.i("SailfishNative", result);
        String report = result;
        runOnUiThread(() -> { output.setText(report); start.setEnabled(true); });
    }
}
