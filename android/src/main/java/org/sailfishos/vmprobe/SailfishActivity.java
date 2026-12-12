package org.sailfishos.vmprobe;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Bundle;
import android.os.IBinder;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.IOException;

public final class SailfishActivity extends Activity implements ServiceConnection {
    private static final String TAG = "SailfishVm";
    private static final int SELECT_IMAGE = 1;
    private File image;
    private Button importButton, bootButton, stopButton, probeButton, hideButton;
    private GuestScreen screen;
    private CheckBox virgl;
    private LinearLayout panel;
    private TextView log, status;
    private ScrollView logView;
    private VmService service;
    private boolean importing, bundled, autoStart = true;
    private TouchSlots fingers = new TouchSlots();

    @SuppressWarnings("deprecation") // Android 11–14 需要显式请求边到边布局。
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        image = new File(getFilesDir(), "sailfish");
        try (var asset = getAssets().openFd("sailfish.zip")) { bundled = asset.getLength() > 0; }
        catch (java.io.FileNotFoundException ignored) { /* Separate-image build. */ }
        catch (IOException e) { android.util.Log.w(TAG, "无法检查内置镜像", e); }
        if (android.os.Build.VERSION.SDK_INT < 35) getWindow().setDecorFitsSystemWindows(false);
        var attrs = getWindow().getAttributes();
        attrs.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        getWindow().setAttributes(attrs);
        var layout = new FrameLayout(this);
        layout.setBackgroundColor(0xff000000);
        screen = new GuestScreen(this);
        screen.setOnTouchListener((v, event) -> touch(event));
        layout.addView(screen, new FrameLayout.LayoutParams(-1, -1));
        status = new TextView(this);
        status.setGravity(Gravity.CENTER);
        status.setTextColor(0xffdaf8fc);
        status.setBackgroundColor(0xc012222c);
        status.setPadding(dp(18), dp(14), dp(18), dp(14));
        status.setOnClickListener(v -> togglePanel());
        status.setVisibility(View.GONE);
        var banner = new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        banner.bottomMargin = dp(56);
        layout.addView(status, banner);

        panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setBackgroundColor(0xf012222c);
        panel.setClickable(true);
        panel.setVisibility(View.GONE);
        panel.setOnApplyWindowInsetsListener((v, insets) -> {
            var safe = insets.getInsetsIgnoringVisibility(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(dp(10) + safe.left, dp(10), dp(10) + safe.right, dp(10) + safe.bottom);
            return insets;
        });
        var controls = new LinearLayout(this);
        panel.addView(controls);
        importButton = button(controls, "导入镜像", () -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE).setType("application/zip"), SELECT_IMAGE));
        bootButton = button(controls, "启动", this::startVm);
        stopButton = button(controls, "关机", () -> service.requestPoweroff());
        probeButton = button(controls, "探针", () -> startActivity(new Intent(this, ProbeActivity.class)));
        hideButton = button(controls, "收起", this::togglePanel);
        if (new File(getApplicationInfo().nativeLibraryDir, "libqemu_virgl.so").isFile()) {
            virgl = new CheckBox(this);
            virgl.setText("VirGL 硬件加速");
            virgl.setTextColor(0xffdaf8fc);
            virgl.setChecked(getPreferences(MODE_PRIVATE).getBoolean("gpu", true));
            panel.addView(virgl);
        }
        logView = new ScrollView(this);
        log = new TextView(this);
        log.setTextColor(0xffc7d4df);
        log.setTextIsSelectable(true);
        logView.addView(log);
        panel.addView(logView, new LinearLayout.LayoutParams(-1, dp(148)));
        layout.addView(panel, new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM));
        setContentView(layout);
        setBusy(true, false);
        if (android.os.Build.VERSION.SDK_INT >= 33)
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(android.window.OnBackInvokedDispatcher.PRIORITY_DEFAULT, this::togglePanel);
    }

    private int dp(int n) { return Math.round(n * getResources().getDisplayMetrics().density); }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (!focused) return;
        var bars = getWindow().getInsetsController();
        bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        bars.hide(WindowInsets.Type.systemBars());
    }

    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() { togglePanel(); }

    private void togglePanel() {
        if (service == null || !service.running) {
            if (!importing) finish();
            return;
        }
        panel.setVisibility(panel.getVisibility() == View.VISIBLE ? View.GONE : View.VISIBLE);
        if (panel.getVisibility() == View.VISIBLE) panel.requestApplyInsets();
        service.refresh();
    }

    private void startVm() {
        boolean gpu = virgl != null && virgl.isChecked();
        if (virgl != null) getPreferences(MODE_PRIVATE).edit().putBoolean("gpu", gpu).apply();
        var bounds = getWindowManager().getCurrentWindowMetrics().getBounds();
        int height = Math.round(540f * bounds.height() / bounds.width() / 4) * 4;
        setBusy(true, false);
        panel.setVisibility(View.GONE);
        startForegroundService(new Intent(this, VmService.class).putExtra("virgl", gpu)
            .putExtra("height", Math.max(720, Math.min(1440, height))));
    }

    private Button button(LinearLayout row, String label, Runnable action) {
        Button button = new Button(this);
        button.setText(label);
        button.setOnClickListener(view -> action.run());
        row.addView(button, new LinearLayout.LayoutParams(0, -2, 1));
        return button;
    }

    private void setBusy(boolean busy, boolean canStop) {
        if (isDestroyed()) return;
        importButton.setVisibility(!bundled && !image.exists() ? View.VISIBLE : View.GONE);
        importButton.setEnabled(!busy);
        bootButton.setEnabled(!busy && (bundled || image.isDirectory()));
        probeButton.setEnabled(!busy);
        if (virgl != null) virgl.setEnabled(!busy);
        stopButton.setEnabled(canStop);
        hideButton.setVisibility(busy && !importing ? View.VISIBLE : View.GONE);
        if (busy && !importing) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != SELECT_IMAGE || result != RESULT_OK || data == null || data.getData() == null) return;
        importing = true;
        setBusy(true, false);
        print("正在检验并导入镜像…");
        new Thread(() -> {
            try (var stream = getContentResolver().openInputStream(data.getData())) {
                if (stream == null) throw new IOException("无法读取镜像文件");
                SailfishImage.importZip(stream, image);
                print("镜像已导入，磁盘更改保存在此应用中。卸载应用会清除数据。");
            } catch (IOException e) {
                print("导入失败：" + e.getMessage());
            } finally {
                runOnUiThread(() -> { importing = false; setBusy(service == null, false); });
            }
        }, TAG + "Import").start();
    }

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        if (!Intent.ACTION_MAIN.equals(intent.getAction()) || importing) return;
        if (service == null) autoStart = true;
        else if (!service.running && (bundled || image.isDirectory())) startVm();
    }

    @Override protected void onStart() {
        super.onStart();
        screen.onResume();
        bindService(new Intent(this, VmService.class), this, BIND_AUTO_CREATE);
    }
    @Override protected void onStop() {
        if (service != null) service.unbindScreen(this);
        service = null;
        unbindService(this);
        fingers = new TouchSlots();
        screen.display = null;
        screen.onPause();
        setBusy(true, false);
        super.onStop();
    }
    @Override public void onServiceConnected(ComponentName name, IBinder binder) {
        service = ((VmService.LocalBinder)binder).service();
        service.bindScreen(this);
        if (autoStart && !service.running && !importing && (bundled || image.isDirectory())) startVm();
        autoStart = false;
    }
    @Override public void onServiceDisconnected(ComponentName name) {
        service = null;
        setBusy(true, false);
    }
    void update(VmService vm, String text) {
        if (importing) return;
        setBusy(vm.running, vm.running && !vm.stopping && !vm.preparing);
        if (virgl != null && vm.running) virgl.setChecked(vm.virgl);
        screen.bottomUp = vm.virgl;
        if (screen.display != vm.display) {
            screen.display = vm.display;
            vm.display.attach(screen);
        }
        if (!vm.running) panel.setVisibility(View.VISIBLE);
        boolean menu = panel.getVisibility() == View.VISIBLE;
        if (menu && !text.isEmpty()) {
            log.setText(text);
            logView.post(() -> logView.scrollTo(0, log.getHeight()));
        }
        boolean show = !menu && vm.running && (!vm.ready || vm.stopping);
        status.setVisibility(show ? View.VISIBLE : View.GONE);
        if (show) status.setText(vm.stopping ? "正在关机并同步磁盘…" : vm.preparing
            ? "首次启动，正在校验并展开内置镜像…" : "正在启动 Sailfish OS · 返回键打开控制面板");
    }
    private void print(String message) { runOnUiThread(() -> log.append(message + "\n")); }
    private boolean touch(MotionEvent event) {
        var rect = screen.bounds;
        if (service == null || !service.running || rect.isEmpty()) return false;
        int action = event.getActionMasked(), index = event.getActionIndex();
        if (action == MotionEvent.ACTION_CANCEL) fingers = new TouchSlots();
        else {
            if (action == MotionEvent.ACTION_DOWN) {
                if (!rect.contains(event.getX(), event.getY())) return false;
                fingers = new TouchSlots();
            }
            for (int i = 0; i < event.getPointerCount(); i++) {
                boolean down = i == index && (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN);
                fingers.set(event.getPointerId(i), (event.getX(i) - rect.left) / rect.width(),
                    (event.getY(i) - rect.top) / rect.height(), down);
            }
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP) fingers.release(event.getPointerId(index));
        }
        service.touch(new TouchSlots(fingers), action == MotionEvent.ACTION_MOVE);
        return true;
    }
}
