package org.sailfishos.nativequick;

import android.content.Context;
import android.graphics.Rect;
import android.view.WindowInsets;
import android.view.WindowMetrics;

/** System bars and the pixel area used by both the preview and the native session. */
final class DisplayPolicy {
    final boolean fullscreen, avoidTop, avoidBottom, blockBackGesture;

    DisplayPolicy(boolean fullscreen, boolean avoidTop, boolean avoidBottom) {
        this(fullscreen, avoidTop, avoidBottom, true);
    }

    DisplayPolicy(boolean fullscreen, boolean avoidTop, boolean avoidBottom, boolean blockBackGesture) {
        this.fullscreen = fullscreen;
        this.avoidTop = avoidTop;
        this.avoidBottom = avoidBottom;
        this.blockBackGesture = blockBackGesture;
    }

    static DisplayPolicy load(Context context) {
        var prefs = context.getSharedPreferences("display", Context.MODE_PRIVATE);
        return new DisplayPolicy(prefs.getBoolean("fullscreen", true), prefs.getBoolean("avoidTop", false),
                prefs.getBoolean("avoidBottom", false), prefs.getBoolean("blockBackGesture", true));
    }

    boolean save(Context context) {
        return context.getSharedPreferences("display", Context.MODE_PRIVATE).edit()
                .putBoolean("fullscreen", fullscreen).putBoolean("avoidTop", avoidTop)
                .putBoolean("avoidBottom", avoidBottom)
                .putBoolean("blockBackGesture", blockBackGesture).commit();
    }

    boolean reserveTop() { return !fullscreen || avoidTop; }
    boolean reserveBottom() { return !fullscreen || avoidBottom; }

    int visibleBars() {
        return (reserveTop() ? WindowInsets.Type.statusBars() : 0)
                | (reserveBottom() ? WindowInsets.Type.navigationBars() : 0);
    }

    Rect viewport(WindowMetrics metrics) {
        var window = metrics.getBounds();
        var insets = metrics.getWindowInsets();
        var safe = insets.getInsetsIgnoringVisibility(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
        var gestures = insets.getInsetsIgnoringVisibility(WindowInsets.Type.mandatorySystemGestures());
        return new Rect(fullscreen ? 0 : safe.left, reserveTop() ? safe.top : 0,
                window.width() - (fullscreen ? 0 : safe.right),
                window.height() - (reserveBottom() ? Math.max(safe.bottom, gestures.bottom) : 0));
    }
}
