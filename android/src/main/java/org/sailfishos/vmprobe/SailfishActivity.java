package org.sailfishos.vmprobe;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Bundle;
import android.os.IBinder;
import android.view.MotionEvent;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.IOException;

public final class SailfishActivity extends Activity implements ServiceConnection {
    private static final String TAG = "SailfishVm";
    private static final int SELECT_IMAGE = 1;
    private File image;
    private Button importButton, bootButton, stopButton, probeButton;
    private GuestScreen screen;
    private android.widget.CheckBox virgl;
    private TextView log;
    private ScrollView logView;
    private VmService service;
    private boolean importing;
    private TouchSlots fingers = new TouchSlots();

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        image = new File(getFilesDir(), "sailfish");
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        layout.setOnApplyWindowInsetsListener((view, insets) -> {
            var bars = insets.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            // 把客体左右边缘移到 Android 返回手势区内侧，保留 Sailfish 的边缘拖动。
            var gesture = insets.getInsets(WindowInsets.Type.systemGestures());
            view.setPadding(Math.max(bars.left, gesture.left), bars.top,
                Math.max(bars.right, gesture.right), bars.bottom);
            return insets;
        });
        var controls = new LinearLayout(this);
        layout.addView(controls);
        importButton = button(controls, "导入镜像", () -> startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT)
            .addCategory(Intent.CATEGORY_OPENABLE).setType("application/zip"), SELECT_IMAGE));
        bootButton = button(controls, "启动", () -> {
            if (android.os.Build.VERSION.SDK_INT >= 33 && checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != 0
                    && !getPreferences(MODE_PRIVATE).getBoolean("notificationAsked", false)) {
                getPreferences(MODE_PRIVATE).edit().putBoolean("notificationAsked", true).apply();
                requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, 1);
            }
            setBusy(true, false);
            startForegroundService(new Intent(this, VmService.class).putExtra("virgl", virgl != null && virgl.isChecked()));
        });
        stopButton = button(controls, "关机", () -> service.requestPoweroff());
        probeButton = button(controls, "探针", () -> startActivity(new Intent(this, ProbeActivity.class)));
        if (new File(getApplicationInfo().nativeLibraryDir, "libqemu_virgl.so").isFile()) {
            virgl = new android.widget.CheckBox(this);
            virgl.setText("VirGL 硬件加速（实验性）");
            virgl.setChecked(true);
            layout.addView(virgl);
        }
        screen = new GuestScreen(this);
        screen.setOnTouchListener((v, event) -> touch(event));
        layout.addView(screen, new LinearLayout.LayoutParams(-1, 0, 5));
        logView = new ScrollView(this);
        log = new TextView(this);
        log.setTextIsSelectable(true);
        logView.addView(log);
        layout.addView(logView, new LinearLayout.LayoutParams(-1, 0, 1));
        setContentView(layout);
        setBusy(true, false);
    }

    private Button button(LinearLayout row, String label, Runnable action) {
        Button button = new Button(this);
        button.setText(label);
        button.setOnClickListener(view -> action.run());
        row.addView(button, new LinearLayout.LayoutParams(0, -2, 1));
        return button;
    }

    private void setBusy(boolean busy, boolean running) {
        if (isDestroyed()) return;
        importButton.setEnabled(!busy && !image.exists());
        bootButton.setEnabled(!busy && image.isDirectory());
        probeButton.setEnabled(!busy);
        if (virgl != null) virgl.setEnabled(!busy);
        stopButton.setEnabled(running);
        if (running) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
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
    }
    @Override public void onServiceDisconnected(ComponentName name) {
        service = null;
        setBusy(true, false);
    }
    void update(VmService vm, String text) {
        if (importing) return;
        setBusy(vm.running, vm.running && !vm.stopping);
        if (virgl != null && vm.running) virgl.setChecked(vm.virgl);
        // VirGL 的 GLES 回读从底行开始，普通 Display1 帧从顶行开始。
        screen.bottomUp = vm.virgl;
        if (screen.display != vm.display) {
            screen.display = vm.display;
            vm.display.attach(screen);
        }
        if (!text.isEmpty()) {
            log.setText(text);
            logView.post(() -> logView.scrollTo(0, log.getHeight()));
        }
    }
    private void print(String message) {
        runOnUiThread(() -> log.append(message + "\n"));
    }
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
