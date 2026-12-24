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
    private static final boolean NATIVE_OK;
    static {
        boolean ok = false;
        try {
            System.loadLibrary("sfosdisplay");
            ok = true;
        } catch (Throwable t) {
            Log.w(QuickActivity.TAG, "libsfosdisplay unavailable, using Java fallback: " + t);
        }
        NATIVE_OK = ok;
    }

    private static native void nativeBoostThread();
    private static native long nativeAllocPool(int width, int height, String socketPath);
    private static native int[] nativeBindTextures(long poolHandle);
    private static native void nativeUnbindTextures(long poolHandle);
    private static native void nativeDestroyPool(long poolHandle);
    private static native void nativeFastCopy(ByteBuffer dst, int dstOff, ByteBuffer src, int srcOff, int bytes);
    private static native int nativeCreateWakeSocket(String path);
    private static native int nativeWaitWake(int fd);
    private static native void nativeCloseFd(int fd);

    static long allocAhbPool(int width, int height, String socketPath) {
        return NATIVE_OK ? nativeAllocPool(width, height, socketPath) : 0L;
    }
    static void destroyAhbPool(long poolHandle) {
        if (NATIVE_OK && poolHandle != 0L) nativeDestroyPool(poolHandle);
    }
    static int createWakeSocket(String path) {
        return NATIVE_OK ? nativeCreateWakeSocket(path) : -1;
    }
    static int waitWake(int fd) {
        return (NATIVE_OK && fd >= 0) ? nativeWaitWake(fd) : -1;
    }
    static void closeFd(int fd) {
        if (NATIVE_OK && fd >= 0) nativeCloseFd(fd);
    }

    final int canvasWidth, canvasHeight;
    volatile RectF bounds = new RectF();
    private final int[] current = new int[QuickFrame.MAX_WORDS];
    private int size, box, rgba, radius, raster, uvRect;
    private final ByteBuffer layer = ByteBuffer.allocateDirect(QuickFrame.LAYER_WIDTH * QuickFrame.LAYER_HEIGHT * 4);
    private boolean visible, upload, desktopAhb;
    private int desktopSlot;
    private ByteBuffer desktop;
    private volatile QuickRuntime.DirectBuffers directBuffers;
    private volatile long ahbPoolHandle;
    private long boundAhbPool;
    private final int[] ahbDirectTex = new int[3];
    private final int[] ahbDesktopTex = new int[2];
    private boolean directPending;
    private int panelTex, bgTex, appTex, fpsAtlasTex;
    private boolean bgTexReady, appTexReady;
    private int lastBgSeq = -1, lastAppSeq = -1, lastFpsAtlasSeq = -1, lastLayerOrder = -1;
    private int lastFpsAtlasW, lastFpsAtlasH, lastFpsCellW;
    private final int[] pbos = new int[4];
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

    void setDirectBuffers(QuickRuntime.DirectBuffers buffers) {
        directBuffers = buffers;
    }

    void setAhbPool(long poolHandle) {
        ahbPoolHandle = poolHandle;
    }

    void releaseAhbPool(long poolHandle) {
        if (poolHandle == 0L) return;
        ahbPoolHandle = 0L;
        var latch = new java.util.concurrent.CountDownLatch(1);
        queueEvent(() -> {
            try {
                if (NATIVE_OK && boundAhbPool == poolHandle) {
                    nativeUnbindTextures(boundAhbPool);
                    Arrays.fill(ahbDirectTex, 0);
                    Arrays.fill(ahbDesktopTex, 0);
                    boundAhbPool = 0L;
                }
            } finally {
                latch.countDown();
            }
        });
        try { latch.await(300, java.util.concurrent.TimeUnit.MILLISECONDS); }
        catch (InterruptedException ignored) { Thread.currentThread().interrupt(); }
        destroyAhbPool(poolHandle);
    }

    private void ensureAhbTextures() {
        long handle = ahbPoolHandle;
        if (!NATIVE_OK || handle == boundAhbPool) return;
        if (boundAhbPool != 0L) {
            nativeUnbindTextures(boundAhbPool);
            Arrays.fill(ahbDirectTex, 0);
            Arrays.fill(ahbDesktopTex, 0);
            boundAhbPool = 0L;
        }
        if (handle != 0L) {
            int[] ids = nativeBindTextures(handle);
            if (ids != null && ids.length >= 5) {
                ahbDirectTex[0] = ids[0];
                ahbDirectTex[1] = ids[1];
                ahbDirectTex[2] = ids[2];
                ahbDesktopTex[0] = ids[3];
                ahbDesktopTex[1] = ids[4];
                boundAhbPool = handle;
                Log.i(QuickActivity.TAG, "SFOS_AHB_TEXTURES=bound direct="
                        + ids[0] + "," + ids[1] + "," + ids[2] + " desktop=" + ids[3] + "," + ids[4]);
            }
        }
    }

    void setTargetRefreshHz(float hz) {
        if (hz >= 60f) targetRefreshHz = hz;
    }

    /** Boost immediately on touch/scroll/fling, then release back to OS dynamic VRR when truly idle. */
    void onTouchActivity(boolean active) {
        touchActive = active;
        long now = SystemClock.uptimeMillis();
        if (active) {
            boostUntilMs = now + 3500L;
            removeCallbacks(releaseHighRateTask);
            if (!highRateApplied) applySurfaceFrameRate(true);
        } else {
            boostUntilMs = Math.max(boostUntilMs, now + 3500L);
            removeCallbacks(releaseHighRateTask);
            postDelayed(releaseHighRateTask, 3550L);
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

    private void noteFrameBurst() {
        long now = SystemClock.uptimeMillis();
        if (frameBurstStartMs == 0 || now - frameBurstStartMs > 300L) {
            frameBurstStartMs = now;
            frameBurstCount = 1;
        } else {
            frameBurstCount++;
            if (frameBurstCount == 3) {
                long targetUntil = now + 3500L;
                boostUntilMs = Math.max(boostUntilMs, targetUntil);
                if (!highRateApplied) {
                    post(() -> {
                        if (!highRateApplied) applySurfaceFrameRate(true);
                        removeCallbacks(releaseHighRateTask);
                        postDelayed(releaseHighRateTask, 3550L);
                    });
                }
            }
        }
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

    void publishDirect() {
        noteFrameBurst();
        synchronized (current) {
            directPending = true;
        }
        requestRender();
    }

    void publishDesktop(ByteBuffer pixels, int message) {
        noteFrameBurst();
        // The writer only reuses the previous slot after this lock is released and we send the next request.
        synchronized (current) {
            directPending = false;
            if (trace != null) queued = System.nanoTime();
            desktop = pixels;
            desktopAhb = QuickFrame.isAhb(message);
            desktopSlot = message & 1;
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

    private static void setupTexParams(int tex) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    @Override public void onSurfaceCreated(GL10 gl, EGLConfig config) {
        if (NATIVE_OK) nativeBoostThread();
        // Context recreated: old EGLImage texture IDs belong to the dead context.
        boundAhbPool = 0L;
        Arrays.fill(ahbDirectTex, 0);
        Arrays.fill(ahbDesktopTex, 0);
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
            uniform vec4 rgba;
            uniform float radius;
            uniform int raster;
            uniform vec4 uvRect;
            uniform sampler2D panel;
            out vec4 color;
            void main() {
                if (raster != 0) {
                    vec2 uv = p / box.zw + 0.5;
                    if (raster == 3) uv = uvRect.xy + uv * uvRect.zw;
                    vec4 sampleColor = texture(panel, uv);
                    color = raster == 2 ? sampleColor.bgra : sampleColor;
                    return;
                }
                if (radius <= 0.0) {
                    color = rgba;
                    return;
                }
                vec2 delta = abs(p) - box.zw * 0.5 + radius;
                float edge = length(max(delta, 0.)) + min(max(delta.x,delta.y),0.) - radius;
                color = vec4(rgba.rgb, rgba.a * clamp(0.5 - edge / max(fwidth(edge), 0.001), 0., 1.));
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
        rgba = glGetUniformLocation(program, "rgba");
        radius = glGetUniformLocation(program, "radius");
        raster = glGetUniformLocation(program, "raster");
        uvRect = glGetUniformLocation(program, "uvRect");
        glUseProgram(program);
        glUniform2f(glGetUniformLocation(program, "canvas"), canvasWidth, canvasHeight);
        glUniform4f(uvRect, 0f, 0f, 1f, 1f);
        glPixelStorei(GL_UNPACK_ALIGNMENT, (canvasWidth & 1) == 0 ? 4 : 2);
        int[] textures = new int[4];
        glGenTextures(4, textures, 0);
        panelTex = textures[0];
        bgTex = textures[1];
        appTex = textures[2];
        fpsAtlasTex = textures[3];
        for (int t : textures) setupTexParams(t);
        glBindTexture(GL_TEXTURE_2D, panelTex);
        glGenBuffers(4, pbos, 0);
        pboIndex = pboCapacity = 0;
        textureHeight = 0;
        bgTexReady = appTexReady = false;
        lastBgSeq = lastAppSeq = lastFpsAtlasSeq = lastLayerOrder = -1;
        lastFpsAtlasW = lastFpsAtlasH = lastFpsCellW = 0;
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

    private void drawSolidRect(float x0, float y0, float w, float h, float r, float g, float b, float a) {
        glUniform1i(raster, 0);
        glUniform1f(radius, 0f);
        glUniform4f(rgba, r, g, b, a);
        glUniform4f(box, x0, y0, w, h);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    private void uploadPartialViaPbo(ByteBuffer srcBuf, int targetTex, int topSkip, int botSkip) {
        int stride = canvasWidth * 4;
        int fullBytes = stride * canvasHeight;
        int first = Math.max(0, Math.min(topSkip, canvasHeight - 1));
        int rows = canvasHeight - first - Math.max(0, botSkip);
        if (rows <= 0 || rows > canvasHeight) {
            first = 0;
            rows = canvasHeight;
        }
        int offset = first * stride;
        int bytes = rows * stride;
        glBindTexture(GL_TEXTURE_2D, targetTex);
        if (pbos[0] != 0) {
            if (pboCapacity < fullBytes) {
                for (int b = 0; b < 4; ++b) {
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbos[b]);
                    glBufferData(GL_PIXEL_UNPACK_BUFFER, fullBytes, null, GL_STREAM_DRAW);
                }
                pboCapacity = fullBytes;
            }
            int pbo = pbos[pboIndex];
            pboIndex = (pboIndex + 1) & 3;
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
            var mapped = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, bytes,
                    GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
            if (mapped instanceof ByteBuffer) {
                if (NATIVE_OK) {
                    nativeFastCopy((ByteBuffer) mapped, 0, srcBuf, offset, bytes);
                } else {
                    var dup = srcBuf.duplicate();
                    dup.position(offset).limit(offset + bytes);
                    ((ByteBuffer) mapped).put(dup);
                }
                glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
                glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, canvasWidth, rows, GL_RGBA, GL_UNSIGNED_BYTE, null);
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                return;
            }
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
        var dup = srcBuf.duplicate();
        dup.position(offset).limit(offset + bytes);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, canvasWidth, rows, GL_RGBA, GL_UNSIGNED_BYTE, dup);
    }

    private void drawDirectFrame(QuickRuntime.DirectBuffers db) {
        ensureAhbTextures();
        ByteBuffer hdr = db.header;
        int appSeq = hdr.getInt(4);
        int appSlot = hdr.getInt(8);
        int bgSeq = hdr.getInt(12);
        int fpsMode = hdr.getInt(24);
        int fpsValue = hdr.getInt(28);
        int fpsLastDtUs = hdr.getInt(32);
        int fpsCornerX = hdr.getInt(36);
        int fpsAtlasSeq = hdr.getInt(40);
        int fpsAtlasW = hdr.getInt(44);
        int fpsAtlasH = hdr.getInt(48);
        int fpsCellW = hdr.getInt(52);
        int fpsHistPos = hdr.getInt(56);
        boolean appAhb = hdr.getInt(540) == 1 && appSlot >= 0 && appSlot < 3 && ahbDirectTex[appSlot] != 0;
        int layerOrder = hdr.getInt(552);

        if (bgSeq != lastBgSeq || layerOrder != lastLayerOrder) {
            if (!bgTexReady) {
                glBindTexture(GL_TEXTURE_2D, bgTex);
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, canvasWidth, canvasHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, null);
                bgTexReady = true;
                uploadPartialViaPbo(db.bg, bgTex, 0, 0);
            } else {
                boolean partialOk = layerOrder == 1 && lastLayerOrder == 1 && bgSeq == lastBgSeq + 1;
                int bgTop = partialOk ? hdr.getInt(556) : 0;
                int bgBot = partialOk ? hdr.getInt(560) : 0;
                uploadPartialViaPbo(db.bg, bgTex, bgTop, bgBot);
            }
            lastBgSeq = bgSeq;
            lastLayerOrder = layerOrder;
        }
        int activeAppTex = 0;
        if (appAhb) {
            // Zero-copy path: Lipstick already wrote directly into the AHardwareBuffer DMA-BUF!
            activeAppTex = ahbDirectTex[appSlot];
            lastAppSeq = appSeq;
        } else {
            if (appSeq != lastAppSeq && appSlot >= 0 && appSlot < 3) {
                if (!appTexReady) {
                    glBindTexture(GL_TEXTURE_2D, appTex);
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, canvasWidth, canvasHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, null);
                    appTexReady = true;
                    uploadPartialViaPbo(db.appSlots[appSlot], appTex, 0, 0);
                } else {
                    uploadPartialViaPbo(db.appSlots[appSlot], appTex, hdr.getInt(544), hdr.getInt(548));
                }
                lastAppSeq = appSeq;
            }
            if (appTexReady) activeAppTex = appTex;
        }

        if (layerOrder == 1) {
            // 2-layer stacked fullscreen app (e.g. Sailfish Browser: opaque WebView + transparent Chrome overlay).
            if (activeAppTex != 0) {
                glDisable(GL_BLEND);
                glBindTexture(GL_TEXTURE_2D, activeAppTex);
                glUniform1i(raster, 2);
                glUniform4f(box, 0f, 0f, canvasWidth, canvasHeight);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            if (bgTexReady) {
                glEnable(GL_BLEND);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glBindTexture(GL_TEXTURE_2D, bgTex);
                glUniform1i(raster, 2);
                glUniform4f(box, 0f, 0f, canvasWidth, canvasHeight);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
        } else {
            // Layer 0: Static Sailfish ApplicationBackground (opaque RGBA).
            glDisable(GL_BLEND);
            glBindTexture(GL_TEXTURE_2D, bgTex);
            glUniform1i(raster, 1);
            glUniform4f(box, 0f, 0f, canvasWidth, canvasHeight);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

            // Layer 1: Active fullscreen Sailfish app (BGRA premultiplied alpha).
            if (activeAppTex != 0) {
                glEnable(GL_BLEND);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glBindTexture(GL_TEXTURE_2D, activeAppTex);
                glUniform1i(raster, 2);
                glUniform4f(box, 0f, 0f, canvasWidth, canvasHeight);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
        }

        // Layer 2: Exact 3-digit Sailfish FramerateOverlay when Developer Mode Framerate Display is on.
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        if (fpsMode != 0) {
            if (fpsAtlasSeq != lastFpsAtlasSeq && fpsAtlasW > 0 && fpsAtlasH > 0
                    && fpsAtlasW * fpsAtlasH * 4 <= db.atlas.capacity()) {
                glBindTexture(GL_TEXTURE_2D, fpsAtlasTex);
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
                var aDup = db.atlas.duplicate();
                aDup.position(0).limit(fpsAtlasW * fpsAtlasH * 4);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fpsAtlasW, fpsAtlasH, 0, GL_RGBA, GL_UNSIGNED_BYTE, aDup);
                lastFpsAtlasSeq = fpsAtlasSeq;
                lastFpsAtlasW = fpsAtlasW;
                lastFpsAtlasH = fpsAtlasH;
                lastFpsCellW = fpsCellW;
            }
            if (lastFpsAtlasW > 0 && lastFpsAtlasH > 0 && lastFpsCellW > 0) {
                float barH = fpsMode == 2 ? Math.max(48, canvasWidth / 18) : Math.max(10, canvasWidth / 110);
                int kHistSize = 120;
                if (fpsMode == 1) {
                    float r = 0.0f, g = 0.92f, b = 0.0f;
                    if (fpsLastDtUs > 0 && fpsValue > 1) {
                        float dtMs = fpsLastDtUs / 1000.0f;
                        if (dtMs > 30.0f) { r = 0.95f; g = 0.15f; b = 0.10f; }
                        else if (dtMs > 17.5f) { r = 0.92f; g = 0.72f; b = 0.05f; }
                    }
                    drawSolidRect(0f, 0f, canvasWidth, barH, r, g, b, 0.95f);
                    float sweepX = ((fpsHistPos % kHistSize) / (float) kHistSize) * canvasWidth;
                    drawSolidRect(sweepX, 0f, Math.max(6f, canvasWidth / 120f), barH, 1f, 1f, 1f, 0.95f);
                } else {
                    drawSolidRect(0f, 0f, canvasWidth, barH, 0f, 0f, 0f, 0.58f);
                    float colW = canvasWidth / (float) kHistSize;
                    for (int i = 0; i < kHistSize; ++i) {
                        float dt = hdr.getInt(60 + i * 4) / 10.0f;
                        float norm = Math.max(0.08f, Math.min(1.0f, dt / 25.0f));
                        float h = norm * (barH - 2f);
                        float r = 0.08f, g = 0.92f, b = 0.25f;
                        if (dt > 17.5f) { r = 0.95f; g = 0.18f; b = 0.18f; }
                        else if (dt > 10.0f) { r = 0.95f; g = 0.78f; b = 0.12f; }
                        drawSolidRect(i * colW, 0f, Math.max(1.5f, colW - 1f), h, r, g, b, 0.92f);
                    }
                    drawSolidRect((fpsHistPos % kHistSize) * colW, 0f, Math.max(3f, colW), barH, 1f, 1f, 1f, 0.9f);
                }
                String digits = Integer.toString(Math.max(1, Math.min(999, fpsValue)));
                int len = digits.length();
                float padX = 5f;
                float boxW = len * lastFpsCellW + padX * 2f;
                float boxH = lastFpsAtlasH;
                float rightInset = Math.max(24, fpsCornerX);
                float boxX0 = canvasWidth - rightInset - boxW;
                float boxY0 = barH + 4f;
                drawSolidRect(boxX0, boxY0, boxW, boxH, 0f, 0f, 0f, 0.88f);

                glBindTexture(GL_TEXTURE_2D, fpsAtlasTex);
                glUniform1i(raster, 3);
                for (int i = 0; i < len; ++i) {
                    int d = digits.charAt(i) - '0';
                    if (d < 0 || d > 9) continue;
                    glUniform4f(uvRect, d * 0.1f, 0f, 0.1f, 1f);
                    glUniform4f(box, boxX0 + padX + i * lastFpsCellW, boxY0, lastFpsCellW, lastFpsAtlasH);
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                }
            }
        }
        glUniform1i(raster, 0);
        glBindTexture(GL_TEXTURE_2D, panelTex);
    }

    private void recordDrawStats(long now) {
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

    @Override public void onDrawFrame(GL10 gl) {
        QuickRuntime.DirectBuffers db = directBuffers;
        boolean useDirect = false;
        if (db != null) {
            synchronized (current) {
                if (directPending && db.header.getInt(0) == 1) useDirect = true;
                else if (db.header.getInt(0) == 0) directPending = false;
            }
        }
        if (useDirect) {
            drawDirectFrame(db);
            recordDrawStats(System.nanoTime());
            return;
        }

        ensureAhbTextures();
        glClear(GL_COLOR_BUFFER_BIT);
        long published = 0, sample = 0, submit = 0;
        int snapshotFormat = -1;
        if (measured != null) measured.join();
        boolean drawQuad = false, pboUpload = false, isDesktopQuad = false;
        int quadH = 0, quadPacking = 0, uSkipTop = 0, uRows = 0, uFormat = 0, uType = 0, drawTex = panelTex;
        long uBegin = 0;
        glBindTexture(GL_TEXTURE_2D, panelTex);
        synchronized (current) {
            if (size == 0 && desktop == null) return;
            for (int i = 0; i < size; i += 6) {
                int c = current[i+4];
                glUniform4f(box, current[i], current[i+1], current[i+2], current[i+3]);
                glUniform4f(rgba, ((c >>> 16) & 255)/255f, ((c >>> 8) & 255)/255f, (c & 255)/255f, 1f);
                glUniform1f(radius, current[i+5]);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            if (visible) {
                drawQuad = true;
                isDesktopQuad = desktop != null;
                quadH = isDesktopQuad ? canvasHeight : QuickFrame.LAYER_HEIGHT;
                quadPacking = packing;
                if (isDesktopQuad && desktopAhb && trace == null && desktopSlot >= 0 && desktopSlot < 2
                        && ahbDesktopTex[desktopSlot] != 0) {
                    // Zero-copy desktop frame: quick already wrote dirty rows into AHardwareBuffer DMA-BUF!
                    drawTex = ahbDesktopTex[desktopSlot];
                    upload = false;
                } else if (upload) {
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
                            for (int b = 0; b < 4; ++b) {
                                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbos[b]);
                                glBufferData(GL_PIXEL_UNPACK_BUFFER, fullBytes, null, GL_STREAM_DRAW);
                            }
                            pboCapacity = fullBytes;
                        }
                        int pbo = pbos[pboIndex];
                        pboIndex = (pboIndex + 1) & 3;
                        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
                        // Omit GL_MAP_INVALIDATE_BUFFER_BIT on the 4-PBO ring to avoid per-frame Adreno
                        // driver buffer orphaning and kernel page faults during 120 FPS uploads.
                        var mapped = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, uploadBytes,
                                GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
                        if (mapped instanceof ByteBuffer) {
                            if (NATIVE_OK) {
                                nativeFastCopy((ByteBuffer) mapped, 0, desktop, byteOffset, uploadBytes);
                            } else {
                                var src = desktop.duplicate();
                                src.position(byteOffset).limit(byteOffset + uploadBytes);
                                ((ByteBuffer) mapped).put(src);
                            }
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
            glBindTexture(GL_TEXTURE_2D, drawTex);
            glUniform1i(raster, quadPacking == 1 ? 2 : 1);
            glUniform4f(box, 0, isDesktopQuad ? 0 : 628, canvasWidth, quadH);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glUniform1i(raster, 0);
            if (drawTex != panelTex) glBindTexture(GL_TEXTURE_2D, panelTex);
        }
        long now = System.nanoTime();
        if (trace != null) measureDraw(now, snapshotFormat, published, sample, submit);
        recordDrawStats(now);
    }
}
