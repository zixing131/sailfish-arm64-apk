/* Called with the private Mesa libraries before enabling VirGL for Lipstick. */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    return s;
}

int main(void)
{
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) return 1;
    struct gbm_device *gbm = gbm_create_device(fd);
    if (!gbm) return 2;
    EGLDisplay d = eglGetDisplay((EGLNativeDisplayType)gbm);
    EGLConfig cfg;
    EGLint count;
    const EGLint attrs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                             EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE };
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    if (!eglInitialize(d, NULL, NULL) || !eglChooseConfig(d, attrs, &cfg, 1, &count) || count != 1) return 3;
    EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) return 4;
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    if (!renderer) return 5;
    printf("SAILFISH_GL_RENDERER=%s\n", renderer);
    if (!strstr(renderer, "virgl") || strstr(renderer, "llvmpipe") || strstr(renderer, "softpipe")) return 6;

    GLuint fbo, rb, p = glCreateProgram();
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, 8, 8);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return 7;
    glAttachShader(p, shader(GL_VERTEX_SHADER, "attribute vec2 pos; void main(){gl_Position=vec4(pos,0.,1.);}"));
    glAttachShader(p, shader(GL_FRAGMENT_SHADER, "void main(){gl_FragColor=vec4(0.,1.,0.,1.);}"));
    glBindAttribLocation(p, 0, "pos");
    glLinkProgram(p);
    glUseProgram(p);
    const GLfloat vertices[] = {-1,-1, 1,-1, 0,1};
    glViewport(0, 0, 8, 8);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    GLubyte rgba[8 * 8 * 4];
    glReadPixels(0, 0, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (glGetError() || rgba[(4 * 8 + 4) * 4 + 1] != 255 || rgba[7 * 8 * 4] != 255) return 8;
    puts("SAILFISH_VIRGL_TRIANGLE=passed");
    eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(d, ctx);
    eglTerminate(d);
    gbm_device_destroy(gbm);
    close(fd);
    return 0;
}
