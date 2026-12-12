/* One private SOCK_SEQPACKET connection per VM. Only buffer handles, slot
 * indices and releases cross it; pixels never pass through userspace RAM. */
#include <android/hardware_buffer_jni.h>
#include <android/hardware_buffer.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SLOT_COUNT 3
#define NEW_HANDLE 16

typedef struct {
    AHardwareBuffer *buffer;
    GLuint texture, framebuffer;
    unsigned width, height;
    bool busy;
} Slot;

static bool bind_buffer(AHardwareBuffer *buffer)
{
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC client = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)
        eglGetProcAddress("eglGetNativeClientBufferANDROID");
    PFNEGLCREATEIMAGEKHRPROC create = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
        eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!client || !create || !destroy || !target) return false;
    EGLDisplay display = eglGetCurrentDisplay();
    const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR image = create(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client(buffer), attrs);
    if (image == EGL_NO_IMAGE_KHR) return false;
    target(GL_TEXTURE_2D, image);
    destroy(display, image);
    return glGetError() == GL_NO_ERROR;
}

static void release_slot(Slot *s)
{
    glDeleteFramebuffers(1, &s->framebuffer);
    glDeleteTextures(1, &s->texture);
    if (s->buffer) AHardwareBuffer_release(s->buffer);
    *s = (Slot){0};
}

static bool allocate_slot(Slot *s, unsigned w, unsigned h, int fd, unsigned char index)
{
    release_slot(s);
    AHardwareBuffer_Desc desc = {
        .width = w, .height = h, .layers = 1,
        .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
        .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT,
    };
    if (AHardwareBuffer_allocate(&desc, &s->buffer)) return false;
    glGenTextures(1, &s->texture);
    glBindTexture(GL_TEXTURE_2D, s->texture);
    if (!bind_buffer(s->buffer)) return false;
    glGenFramebuffers(1, &s->framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s->framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->texture, 0);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return false;
    s->width = w;
    s->height = h;
    unsigned char header = NEW_HANDLE | index;
    return send(fd, &header, 1, MSG_NOSIGNAL) == 1 &&
           AHardwareBuffer_sendHandleToUnixSocket(s->buffer, fd) == 0;
}

static int listen_local(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = "gpu.sock"};
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) || listen(fd, 1)) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Runs on QEMU's GL thread with the VirGL texture bound for reading. */
bool sfos_present(unsigned x, unsigned y, unsigned w, unsigned h, bool top)
{
    static int server = -1, fd = -1;
    static Slot slots[SLOT_COUNT];
    static bool disabled, reported;
    if (disabled) return false;
    if (fd < 0) {
        if (server < 0) server = listen_local();
        if (server < 0) goto failed;
        fd = accept4(server, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0) return false;
        close(server);
        server = -1;
        struct timeval limit = {.tv_usec = 200000};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    }
    for (;;) {
        unsigned char released;
        ssize_t n = recv(fd, &released, 1, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n < 0 && errno == EINTR) continue;
        if (n != 1 || released >= SLOT_COUNT || !slots[released].busy) goto failed;
        slots[released].busy = false;
    }
    unsigned char i = 0;
    while (i < SLOT_COUNT && slots[i].busy) i++;
    if (i == SLOT_COUNT) return true; /* Drop instead of stalling the guest. */
    Slot *s = &slots[i];
    if ((s->width != w || s->height != h) && !allocate_slot(s, w, h, fd, i)) goto failed;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s->framebuffer);
    glBlitFramebuffer(x, y, x + w, y + h, 0, top ? 0 : h, w, top ? h : 0,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFinish(); /* Never publish an unfinished render target to the other context. */
    if (glGetError() != GL_NO_ERROR || send(fd, &i, 1, MSG_NOSIGNAL) != 1) goto failed;
    s->busy = true;
    if (!reported) {
        fprintf(stderr, "SFOS_AHB_PUBLISHED=%ux%u\n", w, h);
        reported = true;
    }
    return true;
failed:
    fprintf(stderr, "SFOS_AHB_FALLBACK: using Display1 readback\n");
    if (fd >= 0) close(fd);
    if (server >= 0) close(server);
    for (unsigned j = 0; j < SLOT_COUNT; j++) release_slot(&slots[j]);
    disabled = true;
    return false;
}

JNIEXPORT jobject JNICALL Java_org_sailfishos_vmprobe_GpuFrames_receive(
        JNIEnv *env, jclass type, jint socket_fd)
{
    AHardwareBuffer *buffer = NULL;
    if (AHardwareBuffer_recvHandleFromUnixSocket(socket_fd, &buffer)) return NULL;
    jobject result = AHardwareBuffer_toHardwareBuffer(env, buffer);
    AHardwareBuffer_release(buffer);
    return result;
}

JNIEXPORT jboolean JNICALL Java_org_sailfishos_vmprobe_GpuFrames_bind(
        JNIEnv *env, jclass type, jobject obj)
{
    AHardwareBuffer *buffer = AHardwareBuffer_fromHardwareBuffer(env, obj);
    return buffer && bind_buffer(buffer);
}
