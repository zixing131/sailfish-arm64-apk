package org.sailfishos.nativequick;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Rect;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

public final class DisplaySettingsActivity extends Activity {
    private Switch fullscreen, avoidTop, avoidBottom, blockBackGesture;
    private TextView preview;
    private AlertDialog confirmation;

    @Override protected void onCreate(Bundle state) {
        setTheme(android.R.style.Theme_DeviceDefault_DayNight);
        super.onCreate(state);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        setTitle("风味旗鱼显示设置");
        if (Build.VERSION.SDK_INT < 35) getWindow().setDecorFitsSystemWindows(false);
        var attrs = getWindow().getAttributes();
        attrs.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        getWindow().setAttributes(attrs);

        var scroll = new ScrollView(this);
        scroll.setId(android.R.id.list);
        scroll.setOnApplyWindowInsetsListener((v, insets) -> {
            var safe = insets.getInsetsIgnoringVisibility(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
            v.setPadding(safe.left, safe.top, safe.right, safe.bottom);
            updatePreview();
            return insets;
        });
        var content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int gap = dp(20);
        content.setPadding(gap, gap, gap, gap);
        scroll.addView(content);

        var title = new TextView(this);
        title.setText(getTitle());
        title.setTextSize(24);
        title.setAccessibilityHeading(true);
        title.setPadding(0, 0, 0, gap);
        content.addView(title);

        DisplayPolicy initial = state == null ? DisplayPolicy.load(this) : new DisplayPolicy(
                state.getBoolean("fullscreen", true), state.getBoolean("avoidTop", false),
                state.getBoolean("avoidBottom", false), state.getBoolean("blockBackGesture", true));
        fullscreen = addSwitch(content, "全屏显示", initial.fullscreen);
        avoidTop = addSwitch(content, "避开顶部状态栏和摄像头挖孔", initial.avoidTop);
        avoidBottom = addSwitch(content, "避开底部手势导航区", initial.avoidBottom);
        blockBackGesture = addSwitch(content, "拦截左右边缘系统返回手势（保留屏底 20%）", initial.blockBackGesture);

        var description = new TextView(this);
        description.setText("关闭「避开顶部状态栏和摄像头挖孔」时，将自动启用旗鱼原生刘海与圆角适配。关闭全屏时，顶部和底部都会预留空间。\n开启「拦截左右边缘系统返回手势」后，屏幕上方 80% 的左右边缘滑动将交给旗鱼手势，仅保留屏幕底部 20% 区域用于触发系统返回。");
        description.setPadding(0, dp(8), 0, gap);
        content.addView(description);
        preview = new TextView(this);
        preview.setTextSize(16);
        preview.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        preview.setPadding(0, 0, 0, gap);
        content.addView(preview);

        var save = new Button(this);
        save.setText("保存设置");
        save.setMinHeight(dp(48));
        save.setOnClickListener(v -> confirmSave());
        content.addView(save);

        CompoundButton.OnCheckedChangeListener changed = (button, checked) -> updatePreview();
        fullscreen.setOnCheckedChangeListener(changed);
        avoidTop.setOnCheckedChangeListener(changed);
        avoidBottom.setOnCheckedChangeListener(changed);
        blockBackGesture.setOnCheckedChangeListener(changed);
        scroll.addOnLayoutChangeListener((v, l, t, r, b, oldL, oldT, oldR, oldB) -> {
            if (r - l != oldR - oldL || b - t != oldB - oldT) updatePreview();
        });
        setContentView(scroll);
        updatePreview();
        if (state != null && state.getBoolean("confirming")) confirmSave();
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private Switch addSwitch(LinearLayout parent, String label, boolean checked) {
        var toggle = new Switch(this);
        toggle.setText(label);
        toggle.setTextSize(16);
        toggle.setSingleLine(false);
        toggle.setMinHeight(dp(56));
        toggle.setSwitchPadding(dp(12));
        toggle.setChecked(checked);
        parent.addView(toggle);
        return toggle;
    }

    private DisplayPolicy selection() {
        return new DisplayPolicy(fullscreen.isChecked(), avoidTop.isChecked(),
                avoidBottom.isChecked(), blockBackGesture.isChecked());
    }

    private void updatePreview() {
        DisplayPolicy policy = selection();
        avoidTop.setEnabled(policy.fullscreen);
        avoidBottom.setEnabled(policy.fullscreen);
        Rect area = policy.viewport(getWindowManager().getCurrentWindowMetrics());
        String size = "渲染尺寸预览：" + area.width() + " × " + area.height() + " 像素";
        if (!size.contentEquals(preview.getText())) preview.setText(size);
    }

    private void confirmSave() {
        DisplayPolicy current = DisplayPolicy.load(this);
        DisplayPolicy next = selection();
        if (next.fullscreen == current.fullscreen && next.visibleBars() == current.visibleBars()) {
            boolean saved = next.save(this);
            Toast.makeText(this, saved ? "设置已保存，返回旗鱼即刻生效。" : "保存失败，请重试。",
                    Toast.LENGTH_SHORT).show();
            if (saved) finish();
            return;
        }
        confirmation = new AlertDialog.Builder(this)
                .setTitle("保存显示设置？")
                .setMessage("保存设置后，下次进入旗鱼时将重新启动旗鱼会话。请先保存工作。当前会话不会立即关闭。")
                .setNegativeButton("取消", null)
                .setPositiveButton("确认保存", (dialog, which) -> {
                    boolean saved = next.save(this);
                    Toast.makeText(this, saved ? "设置已保存，下次进入旗鱼时生效。" : "保存失败，请重试。",
                            Toast.LENGTH_LONG).show();
                    if (saved) finish();
                }).show();
    }

    @Override protected void onSaveInstanceState(Bundle state) {
        super.onSaveInstanceState(state);
        state.putBoolean("fullscreen", fullscreen.isChecked());
        state.putBoolean("avoidTop", avoidTop.isChecked());
        state.putBoolean("avoidBottom", avoidBottom.isChecked());
        state.putBoolean("blockBackGesture", blockBackGesture.isChecked());
        state.putBoolean("confirming", confirmation != null && confirmation.isShowing());
    }

    @Override protected void onDestroy() {
        if (confirmation != null) confirmation.dismiss();
        super.onDestroy();
    }
}
