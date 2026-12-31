package org.sailfishos.nativequick;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.os.Build;
import android.os.Bundle;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

public final class DisplaySettingsActivity extends Activity {
    private static final int MIN_PCT = 20;
    private static final int MAX_PCT = 100;
    private static final int STEP_PCT = 5;

    private Switch fullscreen, avoidTop, avoidBottom, blockBackGesture;
    private SeekBar gestureBar;
    private TextView gestureLabel, preview;
    private GesturePreviewView gesturePreview;
    private AlertDialog confirmation;
    private int gesturePercent = 80;

    private static final class GesturePreviewView extends View {
        private final Paint frameBg = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint frameStroke = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint interceptPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint reservePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint labelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint subLabelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF phoneRect = new RectF();
        private boolean enabled = true;
        private int percent = 80;
        private float aspect = 9f / 19.5f;
        private java.util.function.IntConsumer onDragPercent;

        GesturePreviewView(Context context) {
            super(context);
            float d = context.getResources().getDisplayMetrics().density;
            frameBg.setColor(0xFF14212B);
            frameBg.setStyle(Paint.Style.FILL);
            frameStroke.setColor(0xFF4A6572);
            frameStroke.setStyle(Paint.Style.STROKE);
            frameStroke.setStrokeWidth(2f * d);
            interceptPaint.setColor(0xFF00B4D8);
            interceptPaint.setStyle(Paint.Style.FILL);
            reservePaint.setColor(0x99FFB703);
            reservePaint.setStyle(Paint.Style.FILL);
            labelPaint.setColor(Color.WHITE);
            labelPaint.setTextAlign(Paint.Align.CENTER);
            labelPaint.setTextSize(12f * d);
            labelPaint.setFakeBoldText(true);
            subLabelPaint.setColor(0xCCFFFFFF);
            subLabelPaint.setTextAlign(Paint.Align.CENTER);
            subLabelPaint.setTextSize(10.5f * d);
        }

        void setAspect(int w, int h) {
            if (w > 0 && h > 0) {
                aspect = Math.max(0.48f, Math.min(0.65f, (float) w / (float) h));
                invalidate();
            }
        }

        void setState(boolean enabled, int percent) {
            this.enabled = enabled;
            this.percent = Math.max(MIN_PCT, Math.min(MAX_PCT, percent));
            invalidate();
        }

        void setOnDragPercent(java.util.function.IntConsumer listener) {
            this.onDragPercent = listener;
        }

        @Override public boolean onTouchEvent(MotionEvent e) {
            if (!enabled || onDragPercent == null || phoneRect.isEmpty()) return super.onTouchEvent(e);
            int action = e.getActionMasked();
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE) {
                getParent().requestDisallowInterceptTouchEvent(true);
                float cy = phoneRect.centerY();
                float halfH = phoneRect.height() / 2f;
                float dy = Math.abs(e.getY() - cy);
                int pct = Math.round((dy / halfH) * 100f);
                pct = Math.max(MIN_PCT, Math.min(MAX_PCT, ((pct + STEP_PCT / 2) / STEP_PCT) * STEP_PCT));
                if (pct != percent) {
                    percent = pct;
                    onDragPercent.accept(pct);
                    invalidate();
                }
                return true;
            }
            return super.onTouchEvent(e);
        }

        @Override protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            float d = getResources().getDisplayMetrics().density;
            float pad = 10f * d;
            float availH = Math.max(1f, getHeight() - pad * 2f);
            float availW = Math.max(1f, getWidth() - pad * 2f);
            float ph = availH;
            float pw = ph * aspect;
            if (pw > availW) {
                pw = availW;
                ph = pw / aspect;
            }
            float left = (getWidth() - pw) / 2f;
            float top = (getHeight() - ph) / 2f;
            phoneRect.set(left, top, left + pw, top + ph);
            float corner = 18f * d;
            canvas.drawRoundRect(phoneRect, corner, corner, frameBg);

            float band = Math.max(6f * d, Math.min(pw, ph) * 0.065f);
            float marginFrac = (100 - percent) / 200f;
            float yStart = top + ph * marginFrac;
            float yEnd = top + ph * (1f - marginFrac);
            float xStart = left + pw * marginFrac;
            float xEnd = left + pw * (1f - marginFrac);

            if (enabled) {
                // Top/bottom are Android mandatory system gesture zones (cannot be overridden by non-root apps)
                canvas.drawRect(left + corner * 0.4f, top, left + pw - corner * 0.4f, top + band * 0.85f, reservePaint);
                canvas.drawRect(left + corner * 0.4f, top + ph - band * 0.85f, left + pw - corner * 0.4f, top + ph, reservePaint);
                // Left/right reserved corner bands (Android back gesture zones)
                if (marginFrac > 0.001f) {
                    canvas.drawRect(left, top + corner * 0.4f, left + band, yStart, reservePaint);
                    canvas.drawRect(left, yEnd, left + band, top + ph - corner * 0.4f, reservePaint);
                    canvas.drawRect(left + pw - band, top + corner * 0.4f, left + pw, yStart, reservePaint);
                    canvas.drawRect(left + pw - band, yEnd, left + pw, top + ph - corner * 0.4f, reservePaint);
                }
                // Intercepted middle N% bands on left & right edges (Sailfish gesture zones)
                canvas.drawRect(left, yStart, left + band, yEnd, interceptPaint);
                canvas.drawRect(left + pw - band, yStart, left + pw, yEnd, interceptPaint);

                int sideEach = (100 - percent) / 2;
                canvas.drawText(Tr.s("左右中间 ", "Middle ") + percent + "%", phoneRect.centerX(), phoneRect.centerY() - 8f * d, labelPaint);
                canvas.drawText(Tr.s("拦截侧滑返回手势", "Back gesture blocked"), phoneRect.centerX(), phoneRect.centerY() + 12f * d, subLabelPaint);
                canvas.drawText(sideEach > 0 ? (Tr.s("上下各留 ", "Top and bottom keep ") + sideEach + "%") : Tr.s("左右全高拦截", "Full height blocked"),
                        phoneRect.centerX(), phoneRect.centerY() + 30f * d, subLabelPaint);
            } else {
                canvas.drawText(Tr.s("已关闭侧滑拦截", "Blocking is off"), phoneRect.centerX(), phoneRect.centerY(), labelPaint);
                canvas.drawText(Tr.s("左右边缘均使用系统返回", "Both edges use Android back"), phoneRect.centerX(), phoneRect.centerY() + 20f * d, subLabelPaint);
            }
            canvas.drawRoundRect(phoneRect, corner, corner, frameStroke);
        }
    }

    @Override protected void onCreate(Bundle state) {
        setTheme(android.R.style.Theme_DeviceDefault_DayNight);
        super.onCreate(state);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        setTitle(Tr.s("凤尾鱼显示设置", "Sailfish Native display settings"));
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
        int gap = dp(18);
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
                state.getBoolean("avoidBottom", false), state.getBoolean("blockBackGesture", true),
                state.getInt("gestureInterceptPercent", 80));
        gesturePercent = initial.gestureInterceptPercent;

        fullscreen = addSwitch(content, Tr.s("全屏显示", "Full screen"), initial.fullscreen);
        avoidTop = addSwitch(content, Tr.s("避开顶部状态栏和摄像头挖孔", "Avoid the status bar and camera cutout"), initial.avoidTop);
        avoidBottom = addSwitch(content, Tr.s("避开底部手势导航区", "Avoid the bottom navigation area"), initial.avoidBottom);
        blockBackGesture = addSwitch(content, Tr.s("拦截左右边缘中间区域系统返回手势", "Block Android back in the middle of the side edges"), initial.blockBackGesture);

        gestureLabel = new TextView(this);
        gestureLabel.setTextSize(15);
        gestureLabel.setPadding(0, dp(8), 0, dp(4));
        content.addView(gestureLabel);

        gestureBar = new SeekBar(this);
        gestureBar.setMax((MAX_PCT - MIN_PCT) / STEP_PCT);
        gestureBar.setProgress((gesturePercent - MIN_PCT) / STEP_PCT);
        gestureBar.setPadding(dp(8), dp(6), dp(8), dp(10));
        gestureBar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                gesturePercent = MIN_PCT + progress * STEP_PCT;
                updatePreview();
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        content.addView(gestureBar);

        gesturePreview = new GesturePreviewView(this);
        gesturePreview.setOnDragPercent(pct -> {
            gesturePercent = pct;
            gestureBar.setProgress((pct - MIN_PCT) / STEP_PCT);
            updatePreview();
        });
        var previewParams = new LinearLayout.LayoutParams(-1, dp(220));
        previewParams.gravity = Gravity.CENTER_HORIZONTAL;
        previewParams.topMargin = dp(4);
        previewParams.bottomMargin = dp(8);
        content.addView(gesturePreview, previewParams);

        var legend = new TextView(this);
        legend.setText(Tr.s("■ 青色：旗鱼侧滑手势拦截区（可拖动滑块或上下拖动图示调节）   ■ 琥珀色：安卓系统手势区\n注：顶部下拉通知栏与底部导航条属于安卓系统强制保留手势（mandatorySystemGestures），非 Root 应用无法彻底拦截。\n关闭「避开顶部状态栏和摄像头挖孔」时，将自动启用旗鱼原生刘海与圆角适配。", "■ Cyan: side swipes go to Sailfish (drag the slider or the picture to adjust)   ■ Amber: Android gestures\nNote: Android always keeps the notification pull-down and the bottom navigation bar. An app without root cannot block them.\nWhen the cutout option is off, Sailfish adapts to the cutout and rounded corners itself."));
        legend.setTextSize(13);
        legend.setPadding(0, dp(4), 0, dp(12));
        content.addView(legend);

        preview = new TextView(this);
        preview.setTextSize(16);
        preview.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        preview.setPadding(0, 0, 0, gap);
        content.addView(preview);

        var save = new Button(this);
        save.setText(Tr.s("保存设置", "Save"));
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
        toggle.setMinHeight(dp(52));
        toggle.setSwitchPadding(dp(12));
        toggle.setChecked(checked);
        parent.addView(toggle);
        return toggle;
    }

    private DisplayPolicy selection() {
        return new DisplayPolicy(fullscreen.isChecked(), avoidTop.isChecked(),
                avoidBottom.isChecked(), blockBackGesture.isChecked(), gesturePercent);
    }

    private void updatePreview() {
        DisplayPolicy policy = selection();
        avoidTop.setEnabled(policy.fullscreen);
        avoidBottom.setEnabled(policy.fullscreen);
        gestureBar.setEnabled(policy.blockBackGesture);
        int side = (100 - policy.gestureInterceptPercent) / 2;
        String labelText = policy.blockBackGesture
                ? (Tr.s("左右拦截比例：中间 ", "Side edges blocked: middle ") + policy.gestureInterceptPercent + Tr.s("%（上下两端各留 ", "% (top and bottom keep ") + side + Tr.s("% 系统返回）", "% for Android back)"))
                : Tr.s("左右拦截比例：已关闭（左右边缘均使用安卓系统返回）", "Side edges blocked: off (both edges use Android back)");
        if (!labelText.contentEquals(gestureLabel.getText())) gestureLabel.setText(labelText);
        Rect area = policy.viewport(getWindowManager().getCurrentWindowMetrics());
        var bounds = getWindowManager().getCurrentWindowMetrics().getBounds();
        gesturePreview.setAspect(bounds.width(), bounds.height());
        gesturePreview.setState(policy.blockBackGesture, policy.gestureInterceptPercent);
        String size = Tr.s("渲染尺寸预览：", "Render size: ") + area.width() + " × " + area.height() + Tr.s(" 像素", " pixels");
        if (!size.contentEquals(preview.getText())) preview.setText(size);
    }

    private void confirmSave() {
        DisplayPolicy current = DisplayPolicy.load(this);
        DisplayPolicy next = selection();
        if (next.fullscreen == current.fullscreen && next.visibleBars() == current.visibleBars()) {
            boolean saved = next.save(this);
            Toast.makeText(this, saved ? Tr.s("手势设置已保存，返回旗鱼即刻生效。", "Gesture settings saved. They apply when you return to Sailfish.") : Tr.s("保存失败，请重试。", "Could not save. Try again."),
                    Toast.LENGTH_SHORT).show();
            if (saved) finish();
            return;
        }
        confirmation = new AlertDialog.Builder(this)
                .setTitle(Tr.s("保存显示设置？", "Save display settings?"))
                .setMessage(Tr.s("保存设置后，下次进入旗鱼时将重新启动旗鱼会话。请先保存工作。当前会话不会立即关闭。", "Sailfish will restart the next time you open it, so save your work first. The current session is not closed right away."))
                .setNegativeButton(Tr.s("取消", "Cancel"), null)
                .setPositiveButton(Tr.s("确认保存", "Save"), (dialog, which) -> {
                    boolean saved = next.save(this);
                    Toast.makeText(this, saved ? Tr.s("设置已保存，下次进入旗鱼时生效。", "Settings saved. They apply the next time you open Sailfish.") : Tr.s("保存失败，请重试。", "Could not save. Try again."),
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
        state.putInt("gestureInterceptPercent", gesturePercent);
        state.putBoolean("confirming", confirmation != null && confirmation.isShowing());
    }

    @Override protected void onDestroy() {
        if (confirmation != null) confirmation.dismiss();
        super.onDestroy();
    }
}
