package org.sailfishos.nativequick;

/** Map Qt's already unmirrored, unrotated viewfinder coordinates into a Camera2 sensor crop. */
final class FocusRegion {
    private FocusRegion() {}

    static int[] map(int left, int top, int width, int height, int previewWidth, int previewHeight, int x, int y) {
        if (left < 0 || top < 0 || width < 1 || height < 1 || width > Integer.MAX_VALUE - left
                || height > Integer.MAX_VALUE - top || previewWidth < 1 || previewHeight < 1
                || x < 0 || x > 65535 || y < 0 || y > 65535) throw new IllegalArgumentException("Invalid focus geometry");
        double scale = Math.min((double)width / previewWidth, (double)height / previewHeight);
        int w = Math.max(1, (int)Math.round(previewWidth * scale));
        int h = Math.max(1, (int)Math.round(previewHeight * scale));
        int side = Math.max(1, Math.min(w, h) / 6);
        int dx = Math.min(w - side, Math.max(0, (int)Math.round((w - 1) * (x / 65535.0)) - side / 2));
        int dy = Math.min(h - side, Math.max(0, (int)Math.round((h - 1) * (y / 65535.0)) - side / 2));
        return new int[]{left + (width - w) / 2 + dx, top + (height - h) / 2 + dy, side};
    }
}
