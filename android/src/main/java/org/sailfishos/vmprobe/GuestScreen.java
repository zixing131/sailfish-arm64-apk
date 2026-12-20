package org.sailfishos.vmprobe;

import android.content.Context;
import android.graphics.RectF;
import android.hardware.HardwareBuffer;
import android.opengl.GLSurfaceView;
import android.util.Log;
import java.nio.ByteBuffer;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;
import static android.opengl.GLES30.*;

final class GuestScreen extends GLSurfaceView implements GLSurfaceView.Renderer {
    volatile GuestDisplay display;
    volatile RectF bounds = new RectF();
    volatile boolean bottomUp;
    private int textureWidth, textureHeight, swap, origin, vw, vh;
    private int fallbackTexture;
    private final int[] textures = new int[GpuFrames.SLOTS];
    private final HardwareBuffer[] imported = new HardwareBuffer[GpuFrames.SLOTS];
    private boolean hardwareShown;
    private final java.util.concurrent.atomic.AtomicBoolean pending = new java.util.concurrent.atomic.AtomicBoolean();
    private final Runnable render = () -> { pending.set(false); requestRender(); };

    void frameAvailable() {
        // ScanoutMap 和紧随其后的 UpdateMap 可能属于同一帧。
        if (pending.compareAndSet(false, true)) postOnAnimation(render);
    }

    GuestScreen(Context context) {
        super(context);
        setEGLContextClientVersion(3);
        setRenderer(this);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
        setContentDescription("Sailfish 客体画面");
    }

    private static int shader(int type, String source) {
        int id = glCreateShader(type);
        glShaderSource(id, source);
        glCompileShader(id);
        int[] status = new int[1];
        glGetShaderiv(id, GL_COMPILE_STATUS, status, 0);
        if (status[0] == 0) throw new IllegalStateException(glGetShaderInfoLog(id));
        return id;
    }

    @Override public void onSurfaceCreated(GL10 gl, EGLConfig config) {
        Log.i("SailfishVm", "GLES: " + glGetString(GL_RENDERER));
        int program = glCreateProgram();
        glAttachShader(program, shader(GL_VERTEX_SHADER, """
            #version 300 es
            uniform bool bottomUp;
            out vec2 uv;
            void main() {
                vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
                uv = bottomUp ? p : vec2(p.x, 1.0 - p.y);
                gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
            }
            """));
        glAttachShader(program, shader(GL_FRAGMENT_SHADER, """
            #version 300 es
            precision mediump float;
            uniform sampler2D frame;
            uniform bool swapRB;
            in vec2 uv;
            out vec4 color;
            void main() {
                vec3 c = texture(frame, uv).rgb;
                color = vec4(swapRB ? c.bgr : c, 1.0);
            }
            """));
        glLinkProgram(program);
        int[] id = new int[1];
        glGetProgramiv(program, GL_LINK_STATUS, id, 0);
        if (id[0] == 0) throw new IllegalStateException(glGetProgramInfoLog(program));
        glUseProgram(program);
        swap = glGetUniformLocation(program, "swapRB");
        origin = glGetUniformLocation(program, "bottomUp");
        glGenTextures(1, id, 0);
        fallbackTexture = id[0];
        configure(fallbackTexture);
        glGenTextures(textures.length, textures, 0);
        java.util.Arrays.fill(imported, null);
        hardwareShown = false;
        textureWidth = 0;
    }

    @Override public void onSurfaceChanged(GL10 gl, int w, int h) { vw = w; vh = h; textureWidth = 0; }
    @Override public void onDrawFrame(GL10 gl) {
        glClear(GL_COLOR_BUFFER_BIT);
        GuestDisplay current = display;
        if (current != null) current.draw(this);
    }

    private static void configure(int texture) {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    private void viewport(int w, int h) {
        if (textureWidth == w && textureHeight == h) return;
        textureWidth = w; textureHeight = h;
        float scale = Math.min((float)vw / w, (float)vh / h);
        int dx = Math.round(w * scale), dy = Math.round(h * scale);
        int x = (vw - dx) / 2, y = (vh - dy) / 2;
        glViewport(x, y, dx, dy);
        bounds = new RectF(x, vh - y - dy, x + dx, vh - y);
    }

    boolean sample(int slot, HardwareBuffer buffer) {
        if (imported[slot] != buffer) {
            configure(textures[slot]);
            if (!GpuFrames.bind(buffer)) return false;
            imported[slot] = buffer;
        } else glBindTexture(GL_TEXTURE_2D, textures[slot]);
        viewport(buffer.getWidth(), buffer.getHeight());
        draw(false);
        // The producer must not overwrite the slot while GLES still samples it.
        glFinish();
        if (glGetError() != GL_NO_ERROR) {
            textureWidth = 0; // Reallocate the fallback texture even if scanout dimensions match.
            return false;
        }
        if (!hardwareShown) Log.i("SailfishVm", "SFOS_AHB_DISPLAYED=" + textureWidth + "x" + textureHeight);
        hardwareShown = true;
        return true;
    }

    void blit(ByteBuffer pixels, int w, int h, int stride, boolean bgra, FrameDamage damage) {
        glBindTexture(GL_TEXTURE_2D, fallbackTexture);
        if (hardwareShown || textureWidth != w || textureHeight != h) {
            hardwareShown = false;
            viewport(w, h);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, null);
            damage.reset(w, h);
        }
        if (damage.right != 0) {
            glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
            pixels.position(damage.top * stride + damage.left * 4);
            try {
                glTexSubImage2D(GL_TEXTURE_2D, 0, damage.left, damage.top,
                    damage.right - damage.left, damage.bottom - damage.top, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            } finally {
                pixels.rewind();
            }
        }
        draw(bgra);
    }

    private void draw(boolean bgra) {
        glUniform1i(swap, bgra ? 1 : 0);
        glUniform1i(origin, bottomUp ? 1 : 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
}
