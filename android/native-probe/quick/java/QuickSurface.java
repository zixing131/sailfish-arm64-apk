package org.sailfishos.nativequick;

import android.content.Context;
import android.graphics.RectF;
import android.opengl.GLSurfaceView;
import android.util.Log;
import java.util.Arrays;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;
import static android.opengl.GLES30.*;

final class QuickSurface extends GLSurfaceView implements GLSurfaceView.Renderer {
    static final int WIDTH = 360, HEIGHT = 720;
    volatile RectF bounds = new RectF();
    private final int[] current = new int[QuickFrame.MAX_WORDS];
    private int size, box, rgba, radius;
    private final long[] intervals = new long[600];
    private long last, draws;
    private int count;

    QuickSurface(Context context) {
        super(context);
        setEGLContextClientVersion(3);
        setRenderer(this);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
        setContentDescription("Qt Quick 图形测试，拖动青色圆环，观察黄色圆点移动");
    }

    void publish(QuickFrame frame) {
        synchronized (current) {
            size = frame.size;
            System.arraycopy(frame.words, 0, current, 0, size);
        }
        requestRender();
    }

    private static int shader(int type, String source) {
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
            out vec2 p;
            void main() {
                vec2 unit = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
                p = (unit - 0.5) * box.zw;
                vec2 pos = (box.xy + unit * box.zw) / vec2(360., 720.);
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
            out vec4 color;
            void main() {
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
        glUseProgram(program);
        glClearColor(0.024f, 0.11f, 0.17f, 1);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        last = 0;
        Log.i(QuickActivity.TAG, "GPU=" + glGetString(GL_RENDERER));
    }

    @Override public void onSurfaceChanged(GL10 gl, int w, int h) {
        float scale = Math.min((float)w / WIDTH, (float)h / HEIGHT);
        int dx = Math.round(WIDTH * scale), dy = Math.round(HEIGHT * scale);
        int x = (w - dx) / 2, y = (h - dy) / 2;
        glViewport(x, y, dx, dy);
        bounds = new RectF(x, h - y - dy, x + dx, h - y);
    }

    @Override public void onDrawFrame(GL10 gl) {
        glClear(GL_COLOR_BUFFER_BIT);
        synchronized (current) {
            if (size == 0) return;
            for (int i = 0; i < size; i += 6) {
                int c = current[i+4];
                glUniform4f(box, current[i], current[i+1], current[i+2], current[i+3]);
                glUniform3f(rgba, ((c >>> 16) & 255)/255f, ((c >>> 8) & 255)/255f, (c & 255)/255f);
                glUniform1f(radius, current[i+5]);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
        }
        long now = System.nanoTime();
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
