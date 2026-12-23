package org.sailfishos.nativequick;

import android.content.Context;
import android.graphics.RectF;
import android.opengl.GLSurfaceView;
import android.os.SystemClock;
import android.util.Log;
import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.concurrent.CompletableFuture;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;
import static android.opengl.GLES30.*;

final class QuickSurface extends GLSurfaceView implements GLSurfaceView.Renderer {
    final int canvasWidth, canvasHeight;
    volatile RectF bounds = new RectF();
    private final int[] current = new int[QuickFrame.MAX_WORDS];
    private int size, box, rgba, radius, raster;
    private final ByteBuffer layer = ByteBuffer.allocateDirect(QuickFrame.LAYER_WIDTH * QuickFrame.LAYER_HEIGHT * 4);
    private boolean visible, upload;
    private ByteBuffer desktop;
    private final int[] pbos = new int[3];
    private int pboIndex, pboCapacity;
    private volatile float targetRefreshHz = 120f;
    private volatile boolean touchActive, highRateApplied;
    private volatile long boostUntilMs;
    private long frameBurstStartMs;
    private int frameBurstCount;
    private final Runnable releaseHighRateTask = this::checkReleaseRefreshRate;
    private int textureHeight, packing, uploadType, skipTop, skipBottom;
    private final long[] intervals = new long[600];
    private long last, draws, queued;
    private int count;

    private final QuickFrame.Trace trace;
    private final ByteBuffer snapshot;
    private CompletableFuture<Void> measured;
    volatile boolean measureUploads;

    QuickSurface(Context context, int width, int height, boolean measure) {
        super(context);
        canvasWidth = width;
        canvasHeight = height;
        trace = measure ? new QuickFrame.Trace() : null;
        snapshot = measure ? ByteBuffer.allocateDirect(QuickFrame.frameBytes(width, height)) : null;
        setEGLContextClientVersion(3);
        // Final composition is a 2-D pass. Keep its program and texture on a short pause when possible.
        setEGLConfigChooser(8, 8, 8, 0, 0, 0);
        setPreserveEGLContextOnPause(true);
        setRenderer(this);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
        setContentDescription(width == 360 && height == 720 ? "Qt Quick 图形测试，拖动青色圆环，观察黄色圆点移动" : "Sailfish 桌面");
    }

    void setTargetRefreshHz(float hz) {
        if (hz >= 60f) targetRefreshHz = hz;
    }

    /** Boost immediately on touch/scroll/fling, then release back to OS dynamic VRR when idle. */
    void onTouchActivity(boolean active) {
        touchActive = active;
        long now = SystemClock.uptimeMillis();
        if (active) {
            boostUntilMs = now + 2000L;
            removeCallbacks(releaseHighRateTask);
            if (!highRateApplied) applySurfaceFrameRate(true);
        } else {
            boostUntilMs = Math.max(boostUntilMs, now + 2000L);
            removeCallbacks(releaseHighRateTask);
            postDelayed(releaseHighRateTask, 2050L);
        }
    }

    private void checkReleaseRefreshRate() {
        if (touchActive) return;
        long rem = boostUntilMs - SystemClock.uptimeMillis();
        if (rem > 20L) {
            postDelayed(releaseHighRateTask, rem + 20L);
            return;
        }
        applySurfaceFrameRate(false);
    }

    private void applySurfaceFrameRate(boolean highRate) {
        if (android.os.Build.VERSION.SDK_INT < 30) return;
        var holder = getHolder();
        if (holder == null) return;
        var surface = holder.getSurface();
        if (surface == null || !surface.isValid()) return;
        try {
            if (highRate) {
                if (android.os.Build.VERSION.SDK_INT >= 31) {
                    surface.setFrameRate(targetRefreshHz, android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                            android.view.Surface.CHANGE_FRAME_RATE_ALWAYS);
                } else {
                    surface.setFrameRate(targetRefreshHz, android.view.Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
                }
            } else {
                if (android.os.Build.VERSION.SDK_INT >= 31) {
                    surface.setFrameRate(0f, android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT,
                            android.view.Surface.CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
                } else {
                    surface.setFrameRate(0f, android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
                }
            }
            highRateApplied = highRate;
        } catch (Throwable ignored) { }
    }

    @Override public void surfaceCreated(android.view.SurfaceHolder holder) {
        super.surfaceCreated(holder);
        highRateApplied = false;
        // Brief boost during startup/resume animations, then seamlessly settle to dynamic VRR.
        boostUntilMs = SystemClock.uptimeMillis() + 2000L;
        applySurfaceFrameRate(true);
        removeCallbacks(releaseHighRateTask);
        postDelayed(releaseHighRateTask, 2050L);
    }

    @Override public void surfaceChanged(android.view.SurfaceHolder holder, int format, int w, int h) {
        super.surfaceChanged(holder, format, w, h);
        applySurfaceFrameRate(highRateApplied);
    }

    void publish(QuickFrame frame) {
        synchronized (current) {
            if (frame.layerBytes >= 0) {
                visible = frame.layerBytes != 0;
                upload = visible;
                if (visible) layer.clear().put(frame.layer).flip();
            }
            size = frame.size;
            System.arraycopy(frame.words, 0, current, 0, size);
        }
        requestRender();
    }

    void publishDesktop(ByteBuffer pixels, int message) {
        // Keep high refresh active during sustained fling deceleration / smooth animations (>= 32 FPS),
        // without waking 120 Hz on slow idle ticks (clock, cursor blink, 24-30 FPS camera preview).
        long now = SystemClock.uptimeMillis();
        if (frameBurstStartMs == 0 || now - frameBurstStartMs > 250L) {
            frameBurstStartMs = now;
            frameBurstCount = 1;
        } else {
            frameBurstCount++;
            if (frameBurstCount == 8) {
                long targetUntil = now + 1200L;
                post(() -> {
                    boostUntilMs = Math.max(boostUntilMs, targetUntil);
                    if (!highRateApplied) applySurfaceFrameRate(true);
                    removeCallbacks(releaseHighRateTask);
                    postDelayed(releaseHighRateTask, 1250L);
                });
            }
        }
        // The writer only reuses the previous slot after this lock is released and we send the next request.
        synchronized (current) {
            if (trace != null) queued = System.nanoTime();
            desktop = pixels;
            // The newest slot is complete, but the GPU may still lack several intervening changes.
            int top = QuickFrame.skipTop(message), bottom = QuickFrame.skipBottom(message);
            skipTop = upload ? Math.min(skipTop, top) : top;
            skipBottom = upload ? Math.min(skipBottom, bottom) : bottom;
            packing = QuickFrame.format(message);
            visible = upload = true;
        }
        requestRender();
    }

    static int shader(int type, String source) {
        int id = glCreateShader(type);
        glShaderSource(id, source);
        glCompileShader(id);
        int[] ok = new int[1];
        glGetShaderiv(id, GL_COMPILE_STATUS, ok, 0);
        if (ok[0] == 0) throw new IllegalStateException(glGetShaderInfoLog(id));
        return id;
    }

    @Override public void onSurfaceCreated(GL10 gl, EGLConfig config) {
        int program = glCreateProgram();
        int vertex = shader(GL_VERTEX_SHADER, """
            #version 300 es
            uniform vec4 box;
            uniform vec2 canvas;
            out vec2 p;
            void main() {
                vec2 unit = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
                p = (unit - 0.5) * box.zw;
                vec2 pos = (box.xy + unit * box.zw) / canvas;
                gl_Position = vec4(pos.x * 2. - 1., 1. - pos.y * 2., 0., 1.);
            }
            """);
        int fragment = shader(GL_FRAGMENT_SHADER, """
            #version 300 es
            precision highp float;
            in vec2 p;
            uniform vec4 box;
            uniform vec3 rgb;
            uniform float radius;
            uniform int raster;
            uniform sampler2D panel;
            out vec4 color;
            void main() {
                if (raster != 0) {
                    vec4 sampleColor = texture(panel, p / box.zw + 0.5);
                    color = raster == 2 ? sampleColor.bgra : sampleColor;
                    return;
                }
                vec2 delta = abs(p) - box.zw * 0.5 + radius;
                float edge = length(max(delta, 0.)) + min(max(delta.x,delta.y),0.) - radius;
                color = vec4(rgb, clamp(0.5 - edge / max(fwidth(edge), 0.001), 0., 1.));
            }
            """);
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
        glLinkProgram(program);
        glDeleteShader(vertex);
        glDeleteShader(fragment);
        int[] ok = new int[1];
        glGetProgramiv(program, GL_LINK_STATUS, ok, 0);
        if (ok[0] == 0) throw new IllegalStateException(glGetProgramInfoLog(program));
        box = glGetUniformLocation(program, "box");
        rgba = glGetUniformLocation(program, "rgb");
        radius = glGetUniformLocation(program, "radius");
        raster = glGetUniformLocation(program, "raster");
        glUseProgram(program);
        glUniform2f(glGetUniformLocation(program, "canvas"), canvasWidth, canvasHeight);
        glPixelStorei(GL_UNPACK_ALIGNMENT, (canvasWidth & 1) == 0 ? 4 : 2);
        int[] texture = new int[1];
        glGenTextures(1, texture, 0);
        glBindTexture(GL_TEXTURE_2D, texture[0]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenBuffers(3, pbos, 0);
        pboIndex = pboCapacity = 0;
        textureHeight = 0;
        synchronized (current) { upload = visible; }
        glClearColor(0.024f, 0.11f, 0.17f, 1);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        last = 0;
        Log.i(QuickActivity.TAG, "GPU=" + glGetString(GL_RENDERER));
    }

    @Override public void onSurfaceChanged(GL10 gl, int w, int h) {
        float scale = Math.min((float)w / canvasWidth, (float)h / canvasHeight);
        int dx = Math.round(canvasWidth * scale), dy = Math.round(canvasHeight * scale);
        int x = (w - dx) / 2, y = (h - dy) / 2;
        glViewport(x, y, dx, dy);
        bounds = new RectF(x, h - y - dy, x + dx, h - y);
        Log.i(QuickActivity.TAG, "SFOS_VIEWPORT=" + dx + "x" + dy + " surface=" + w + "x" + h);
        // Reserve the middle 200dp for Sailfish's edge swipes, leaving Android Back elsewhere.
        int half = Math.round(100 * getResources().getDisplayMetrics().density);
        int edge = Math.round(32 * getResources().getDisplayMetrics().density);
        int top = Math.max(0, h / 2 - half), bottom = Math.min(h, h / 2 + half);
        post(() -> setSystemGestureExclusionRects(Arrays.asList(
            new android.graphics.Rect(0, top, edge, bottom), new android.graphics.Rect(w - edge, top, w, bottom))));
    }

    // One immutable test snapshot at a time. Keep GL submission timestamps and hash every upload in order.
    private void measureDraw(long now, int format, long published, long sample, long submit) {
        measured = CompletableFuture.runAsync(() -> {
            if (format >= 0) trace.sample(snapshot, format, canvasWidth, canvasHeight, sample);
            else trace.damage = "";
            Log.i(QuickActivity.TAG, "SFOS_DRAW=" + now + " content=" + trace.full
                    + " body=" + trace.body + " center=" + trace.center + trace.damage
                    + " queued=" + published + " sample=" + sample + " submit=" + submit);
        });
    }

    @Override public void onDrawFrame(GL10 gl) {
        glClear(GL_COLOR_BUFFER_BIT);
        long published = 0, sample = 0, submit = 0;
        int snapshotFormat = -1;
        if (measured != null) measured.join();
        boolean drawQuad = false, pboUpload = false, isDesktopQuad = false;
        int quadH = 0, quadPacking = 0, uSkipTop = 0, uRows = 0, uFormat = 0, uType = 0;
        long uBegin = 0;
        synchronized (current) {
            if (size == 0 && desktop == null) return;
            for (int i = 0; i < size; i += 6) {
                int c = current[i+4];
                glUniform4f(box, current[i], current[i+1], current[i+2], current[i+3]);
                glUniform3f(rgba, ((c >>> 16) & 255)/255f, ((c >>> 8) & 255)/255f, (c & 255)/255f);
                glUniform1f(radius, current[i+5]);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            if (visible) {
                drawQuad = true;
                isDesktopQuad = desktop != null;
                quadH = isDesktopQuad ? canvasHeight : QuickFrame.LAYER_HEIGHT;
                quadPacking = packing;
                if (upload) {
                    boolean rgb565 = packing == 2;
                    int format = rgb565 ? GL_RGB : GL_RGBA;
                    int type = rgb565 ? GL_UNSIGNED_SHORT_5_6_5 : GL_UNSIGNED_BYTE;
                    if (textureHeight != quadH || uploadType != type) {
                        glTexImage2D(GL_TEXTURE_2D, 0, rgb565 ? GL_RGB565 : GL_RGBA8, canvasWidth, quadH, 0, format, type, null);
                        textureHeight = quadH;
                        uploadType = type;
                        skipTop = skipBottom = 0;
                        Log.i(QuickActivity.TAG, "SFOS_WAYLAND_UPLOAD format=" + packing + " size=" + canvasWidth + "x" + quadH
                                + " bytes=" + canvasWidth * quadH * (rgb565 ? 2 : 4));
                    }
                    if (trace != null && desktop != null) {
                        published = queued;
                        sample = System.nanoTime();
                        snapshotFormat = packing;
                        snapshot.clear().put(desktop.duplicate().limit(canvasWidth * quadH * (rgb565 ? 2 : 4))).flip();
                        submit = System.nanoTime();
                    }
                    long begin = measureUploads ? System.nanoTime() : 0;
                    int rows = quadH - skipTop - skipBottom;
                    if (desktop != null && rows > 0 && pbos[0] != 0) {
                        int stride = canvasWidth * (rgb565 ? 2 : 4);
                        int fullBytes = canvasWidth * quadH * (rgb565 ? 2 : 4);
                        int uploadBytes = rows * stride;
                        int byteOffset = skipTop * stride;
                        if (pboCapacity < fullBytes) {
                            for (int b = 0; b < 3; ++b) {
                                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbos[b]);
                                glBufferData(GL_PIXEL_UNPACK_BUFFER, fullBytes, null, GL_STREAM_DRAW);
                            }
                            pboCapacity = fullBytes;
                        }
                        int pbo = pbos[pboIndex];
                        pboIndex = (pboIndex + 1) % 3;
                        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
                        var mapped = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, uploadBytes,
                                GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
                        if (mapped instanceof ByteBuffer) {
                            var src = desktop.duplicate();
                            src.position(byteOffset).limit(byteOffset + uploadBytes);
                            ((ByteBuffer) mapped).put(src);
                            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
                            // Release the shared frame slot lock before submitting glTexSubImage2D & draw.
                            pboUpload = true;
                            uSkipTop = skipTop;
                            uRows = rows;
                            uFormat = format;
                            uType = type;
                            uBegin = begin;
                        } else {
                            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                            glPixelStorei(GL_UNPACK_SKIP_ROWS, skipTop);
                            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, skipTop, canvasWidth, rows, format, type, desktop);
                            if (begin != 0) Log.i(QuickActivity.TAG, "SFOS_UPLOAD_NS=" + (System.nanoTime() - begin) + " rows=" + rows);
                        }
                    } else {
                        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                        glPixelStorei(GL_UNPACK_SKIP_ROWS, skipTop);
                        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, skipTop, canvasWidth, rows, format, type, desktop == null ? layer : desktop);
                        if (begin != 0) Log.i(QuickActivity.TAG, "SFOS_UPLOAD_NS=" + (System.nanoTime() - begin) + " rows=" + rows);
                    }
                    upload = false;
                }
            }
        }
        if (pboUpload) {
            glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, uSkipTop, canvasWidth, uRows, uFormat, uType, null);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            if (uBegin != 0) Log.i(QuickActivity.TAG, "SFOS_UPLOAD_NS=" + (System.nanoTime() - uBegin) + " rows=" + uRows);
        }
        if (drawQuad) {
            glUniform1i(raster, quadPacking == 1 ? 2 : 1);
            glUniform4f(box, 0, isDesktopQuad ? 0 : 628, canvasWidth, quadH);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glUniform1i(raster, 0);
        }
        long now = System.nanoTime();
        if (trace != null) measureDraw(now, snapshotFormat, published, sample, submit);
        if (last != 0) intervals[count++] = now - last;
        last = now;
        draws++;
        if (draws == 1 || count == intervals.length) {
            Arrays.sort(intervals, 0, count);
            Log.i(QuickActivity.TAG, "draws=" + draws + " p95_ms=" + (count == 0 ? 0 : intervals[569] / 1e6)
                + " glError=" + glGetError());
            count = 0;
        }
    }
}
