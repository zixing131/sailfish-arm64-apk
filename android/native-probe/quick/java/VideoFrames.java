package org.sailfishos.nativequick;

import android.graphics.SurfaceTexture;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.view.Surface;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.concurrent.Semaphore;
import java.util.concurrent.TimeUnit;
import static android.opengl.EGL14.*;
import static android.opengl.GLES11Ext.GL_TEXTURE_EXTERNAL_OES;
import static android.opengl.GLES30.*;

/** Scale the decoder's native surface to the Qt viewport before reading it back, using a separate GL thread. */
final class VideoFrames implements AutoCloseable {
    private final Semaphore ready = new Semaphore(0);
    private final float[] matrix = new float[16];
    private final EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    private EGLContext context = EGL_NO_CONTEXT;
    private EGLSurface buffer = EGL_NO_SURFACE;
    private SurfaceTexture texture;
    private Surface surface;
    private final int transform;
    final int width, height;
    private final ByteBuffer pixels;
    final byte[] bgra;

    VideoFrames(boolean portrait) throws IOException {
        width = portrait ? 360 : 640;
        height = portrait ? 640 : 360;
        bgra = new byte[width * height * 4];
        pixels = ByteBuffer.allocateDirect(bgra.length);
        if (!eglInitialize(display, null, 0, null, 0)) throw new IOException("EGL initialization");
        try {
            var configs = new EGLConfig[1];
            int[] attrs = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
            if (!eglChooseConfig(display, attrs, 0, configs, 0, 1, new int[1], 0) || configs[0] == null)
                throw new IOException("No RGBA pbuffer");
            context = eglCreateContext(display, configs[0], EGL_NO_CONTEXT, new int[]{EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE}, 0);
            buffer = eglCreatePbufferSurface(display, configs[0], new int[]{EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE}, 0);
            if (context == EGL_NO_CONTEXT || buffer == EGL_NO_SURFACE || !eglMakeCurrent(display, buffer, buffer, context))
                throw new IOException("No decoder GL context");
            int program = glCreateProgram();
            int vertex = QuickSurface.shader(GL_VERTEX_SHADER, """
                #version 300 es
                uniform mat4 transform;
                out vec2 uv;
                void main() {
                    vec2 p = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
                    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
                    uv = (transform * vec4(p.x, 1.0 - p.y, 0.0, 1.0)).xy;
                }
                """);
            int fragment = QuickSurface.shader(GL_FRAGMENT_SHADER, """
                #version 300 es
                #extension GL_OES_EGL_image_external_essl3 : require
                precision highp float;
                uniform samplerExternalOES movie;
                in vec2 uv;
                out vec4 color;
                void main() { color = texture(movie, uv).bgra; }
                """);
            glAttachShader(program, vertex);
            glAttachShader(program, fragment);
            glLinkProgram(program);
            glDeleteShader(vertex);
            glDeleteShader(fragment);
            int[] id = new int[1];
            glGetProgramiv(program, GL_LINK_STATUS, id, 0);
            if (id[0] == 0) throw new IOException(glGetProgramInfoLog(program));
            glUseProgram(program);
            transform = glGetUniformLocation(program, "transform");
            glGenTextures(1, id, 0);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, id[0]);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            texture = new SurfaceTexture(id[0]);
            texture.setOnFrameAvailableListener(t -> { if (ready.availablePermits() == 0) ready.release(); });
            surface = new Surface(texture);
        } catch (IOException | RuntimeException e) {
            close();
            throw e;
        }
    }

    Surface surface() { return surface; }

    boolean read() throws InterruptedException, IOException {
        if (!ready.tryAcquire(100, TimeUnit.MILLISECONDS)) return false;
        texture.updateTexImage();
        texture.getTransformMatrix(matrix);
        glUniformMatrix4fv(transform, 1, false, matrix, 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        pixels.clear();
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        if (glGetError() != GL_NO_ERROR) throw new IOException("Video frame readback");
        pixels.rewind().get(bgra);
        return true;
    }

    @Override public void close() {
        if (surface != null) surface.release();
        if (texture != null) texture.release();
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (buffer != EGL_NO_SURFACE) eglDestroySurface(display, buffer);
        if (context != EGL_NO_CONTEXT) eglDestroyContext(display, context);
        eglTerminate(display);
        eglReleaseThread();
    }
}
