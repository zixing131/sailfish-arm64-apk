// Android Bionic JNI helper for zero-copy AHardwareBuffer + EGLImage display textures,
// low-latency binary AF_UNIX wakeup, GLThread scheduling boost, and native memcpy fallback.
// Compiled for Android ARM64 without NDK (links only Bionic libc.so + libdl.so; dlopens
// libnativewindow.so, libEGL.so, libGLESv2.so at runtime).

#include "direct-shm.h"
#include <jni.h>
#include <stdint.h>
#include <stddef.h>

// Bionic libc/libdl prototypes (avoid musl header ABI mismatches for structs/errno).
extern void *dlopen(const char *filename, int flag);
extern void *dlsym(void *handle, const char *symbol);
extern void *calloc(size_t nmemb, size_t size);
extern void free(void *ptr);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *s, int c, size_t n);
extern size_t strlen(const char *s);
extern int open(const char *path, int flags, ...);
extern int close(int fd);
extern long lseek(int fd, long offset, int whence);
extern int unlink(const char *path);
extern int chmod(const char *path, uint32_t mode);
extern int ioctl(int fd, unsigned long req, ...);
extern void *mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
extern int munmap(void *addr, size_t len);
extern int socket(int domain, int type, int protocol);
extern int bind(int sockfd, const void *addr, uint32_t addrlen);
extern int listen(int sockfd, int backlog);
extern int accept(int sockfd, void *addr, uint32_t *addrlen);
extern int shutdown(int sockfd, int how);
extern long sendmsg(int sockfd, const void *msg, int flags);
extern long recv(int sockfd, void *buf, size_t len, int flags);
extern int setpriority(int which, uint32_t who, int prio);
extern int *__errno(void);

typedef long bionic_pthread_t;
extern int pthread_create(bionic_pthread_t *thread, const void *attr, void *(*start_routine)(void *), void *arg);
extern int pthread_join(bionic_pthread_t thread, void **retval);

// Stable Linux AArch64 kernel UAPI constants & layouts.
#define SFOS_RTLD_NOW       2
#define SFOS_AF_UNIX        1
#define SFOS_SOCK_STREAM    1
#define SFOS_SOCK_DGRAM     2
#define SFOS_SOCK_CLOEXEC   02000000
#define SFOS_SOL_SOCKET     1
#define SFOS_SCM_RIGHTS     1
#define SFOS_SHUT_RDWR      2
#define SFOS_MSG_NOSIGNAL   0x4000
#define SFOS_MSG_DONTWAIT   0x40
#define SFOS_PROT_READ      1
#define SFOS_PROT_WRITE     2
#define SFOS_MAP_SHARED     1
#define SFOS_MAP_FAILED     ((void *)-1)
#define SFOS_PRIO_PROCESS   0
#define SFOS_EINTR          4
#define SFOS_SEEK_END       2

struct sfos_sockaddr_un {
    uint16_t sun_family;
    char sun_path[108];
};

struct sfos_iovec {
    void *iov_base;
    size_t iov_len;
};

struct sfos_msghdr {
    void *msg_name;
    uint32_t msg_namelen;
    uint32_t _pad0;
    struct sfos_iovec *msg_iov;
    size_t msg_iovlen;
    void *msg_control;
    size_t msg_controllen;
    int msg_flags;
    int _pad1;
};

struct sfos_cmsghdr {
    size_t cmsg_len;
    int cmsg_level;
    int cmsg_type;
};

// Android NDK AHardwareBuffer & EGL/GLES constants (API 26+).
typedef struct AHardwareBuffer AHardwareBuffer;
typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t format;
    uint64_t usage;
    uint32_t stride;
    uint32_t rfu0;
    uint64_t rfu1;
} AHBDesc;

typedef struct {
    int version;
    int numFds;
    int numInts;
    int data[];
} NativeHandle;

#define AHB_FORMAT_R8G8B8A8_UNORM     1u
#define AHB_USAGE_CPU_WRITE_OFTEN     0x30ULL
#define AHB_USAGE_GPU_SAMPLED_IMAGE   0x100ULL

typedef void *EGLDisplay;
typedef void *EGLContext;
typedef void *EGLImageKHR;
typedef void *EGLClientBuffer;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int GLuint;
typedef unsigned int GLenum;
typedef int GLsizei;
typedef int GLint;

#define EGL_NO_DISPLAY                ((EGLDisplay)0)
#define EGL_NO_CONTEXT                ((EGLContext)0)
#define EGL_NO_IMAGE_KHR              ((EGLImageKHR)0)
#define EGL_NONE                      0x3038
#define EGL_IMAGE_PRESERVED_KHR       0x30D2
#define EGL_TRUE                      1
#define EGL_NATIVE_BUFFER_ANDROID     0x3140
#define GL_TEXTURE_2D                 0x0DE1
#define GL_TEXTURE_MIN_FILTER         0x2801
#define GL_TEXTURE_MAG_FILTER         0x2800
#define GL_TEXTURE_WRAP_S             0x2802
#define GL_TEXTURE_WRAP_T             0x2803
#define GL_LINEAR                     0x2601
#define GL_CLAMP_TO_EDGE              0x812F

typedef int (*PFN_AHB_allocate)(const AHBDesc *, AHardwareBuffer **);
typedef void (*PFN_AHB_describe)(const AHardwareBuffer *, AHBDesc *);
typedef const NativeHandle *(*PFN_AHB_getNativeHandle)(const AHardwareBuffer *);
typedef void (*PFN_AHB_release)(AHardwareBuffer *);

typedef EGLDisplay (*PFN_eglGetCurrentDisplay)(void);
typedef void *(*PFN_eglGetProcAddress)(const char *);
typedef EGLClientBuffer (*PFN_eglGetNativeClientBufferANDROID)(const AHardwareBuffer *);
typedef EGLImageKHR (*PFN_eglCreateImageKHR)(EGLDisplay, EGLContext, unsigned int, EGLClientBuffer, const EGLint *);
typedef EGLBoolean (*PFN_eglDestroyImageKHR)(EGLDisplay, EGLImageKHR);
typedef void (*PFN_glEGLImageTargetTexture2DOES)(GLenum, void *);
typedef void (*PFN_glGenTextures)(GLsizei, GLuint *);
typedef void (*PFN_glDeleteTextures)(GLsizei, const GLuint *);
typedef void (*PFN_glBindTexture)(GLenum, GLuint);
typedef void (*PFN_glTexParameteri)(GLenum, GLenum, GLint);

typedef struct {
    uint32_t width;
    uint32_t height;
    AHardwareBuffer *bufs[SFOS_AHB_TOTAL_SLOTS];
    int fds[SFOS_AHB_TOTAL_SLOTS];
    struct AhbWireInfo info;
    PFN_AHB_release ahbRelease;

    // EGL / GL textures bound on GLThread
    EGLDisplay boundDpy;
    EGLImageKHR images[SFOS_AHB_TOTAL_SLOTS];
    GLuint texIds[SFOS_AHB_TOTAL_SLOTS];
    int texturesBound;
    PFN_eglDestroyImageKHR destroyImage;
    PFN_glDeleteTextures deleteTextures;

    // AF_UNIX server serving SCM_RIGHTS fds to quick + lipstick
    int listenFd;
    char sockPath[108];
    volatile int stop;
    int threadStarted;
    bionic_pthread_t serverThread;
} AhbPool;

static int send_fds_to_client(int clientFd, const struct AhbWireInfo *info, const int *fds, int nfds) {
    struct sfos_iovec iov = { .iov_base = (void *)info, .iov_len = sizeof(*info) };
    union {
        char buf[64];
        struct sfos_cmsghdr align;
    } ctrl;
    memset(ctrl.buf, 0, sizeof(ctrl.buf));
    const size_t dataLen = (size_t)nfds * sizeof(int);
    const size_t cmsgLen = sizeof(struct sfos_cmsghdr) + dataLen;
    const size_t cmsgSpace = (cmsgLen + 7u) & ~7u;
    struct sfos_cmsghdr *cm = (struct sfos_cmsghdr *)ctrl.buf;
    cm->cmsg_len = cmsgLen;
    cm->cmsg_level = SFOS_SOL_SOCKET;
    cm->cmsg_type = SFOS_SCM_RIGHTS;
    memcpy(ctrl.buf + sizeof(struct sfos_cmsghdr), fds, dataLen);

    struct sfos_msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = cmsgSpace;
    long sent;
    do {
        sent = sendmsg(clientFd, &msg, SFOS_MSG_NOSIGNAL);
    } while (sent < 0 && *__errno() == SFOS_EINTR);
    return sent == (long)sizeof(*info) ? 0 : -1;
}

static void *ahb_server_main(void *arg) {
    AhbPool *pool = (AhbPool *)arg;
    while (!pool->stop) {
        int cfd = accept(pool->listenFd, NULL, NULL);
        if (cfd < 0) {
            if (*__errno() == SFOS_EINTR) continue;
            break;
        }
        send_fds_to_client(cfd, &pool->info, pool->fds, SFOS_AHB_TOTAL_SLOTS);
        close(cfd);
    }
    return NULL;
}

static void free_pool_buffers(AhbPool *pool) {
    for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) {
        if (pool->bufs[i] && pool->ahbRelease) {
            pool->ahbRelease(pool->bufs[i]);
            pool->bufs[i] = NULL;
        }
        pool->fds[i] = -1;
    }
}

JNIEXPORT void JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeBoostThread(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    setpriority(SFOS_PRIO_PROCESS, 0, -4);
}

JNIEXPORT jlong JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeAllocPool(
        JNIEnv *env, jclass cls, jint width, jint height, jstring jSockPath) {
    (void)cls;
    if (width < 240 || height < 240 || width > 8192 || height > 8192 || !jSockPath) return 0;

    void *nw = dlopen("libnativewindow.so", SFOS_RTLD_NOW);
    if (!nw) return 0;
    PFN_AHB_allocate pAlloc = (PFN_AHB_allocate)dlsym(nw, "AHardwareBuffer_allocate");
    PFN_AHB_describe pDesc = (PFN_AHB_describe)dlsym(nw, "AHardwareBuffer_describe");
    PFN_AHB_getNativeHandle pGetHandle = (PFN_AHB_getNativeHandle)dlsym(nw, "AHardwareBuffer_getNativeHandle");
    PFN_AHB_release pRelease = (PFN_AHB_release)dlsym(nw, "AHardwareBuffer_release");
    if (!pAlloc || !pDesc || !pGetHandle || !pRelease) return 0;

    const char *pathUtf = (*env)->GetStringUTFChars(env, jSockPath, NULL);
    if (!pathUtf) return 0;
    size_t pathLen = strlen(pathUtf);
    if (pathLen == 0 || pathLen >= sizeof(((struct sfos_sockaddr_un *)0)->sun_path)) {
        (*env)->ReleaseStringUTFChars(env, jSockPath, pathUtf);
        return 0;
    }

    AhbPool *pool = (AhbPool *)calloc(1, sizeof(AhbPool));
    if (!pool) {
        (*env)->ReleaseStringUTFChars(env, jSockPath, pathUtf);
        return 0;
    }
    pool->width = (uint32_t)width;
    pool->height = (uint32_t)height;
    pool->ahbRelease = pRelease;
    pool->listenFd = -1;
    memcpy(pool->sockPath, pathUtf, pathLen + 1);
    (*env)->ReleaseStringUTFChars(env, jSockPath, pathUtf);

    for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) pool->fds[i] = -1;

    AHBDesc req;
    memset(&req, 0, sizeof(req));
    req.width = (uint32_t)width;
    req.height = (uint32_t)height;
    req.layers = 1;
    req.format = AHB_FORMAT_R8G8B8A8_UNORM;
    req.usage = AHB_USAGE_CPU_WRITE_OFTEN | AHB_USAGE_GPU_SAMPLED_IMAGE;

    uint32_t commonStride = 0;
    uint32_t commonBytes = 0;
    int pixelFdIdx = -1;
    for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) {
        AHardwareBuffer *buf = NULL;
        if (pAlloc(&req, &buf) != 0 || !buf) {
            free_pool_buffers(pool);
            free(pool);
            return 0;
        }
        pool->bufs[i] = buf;
        AHBDesc out;
        memset(&out, 0, sizeof(out));
        pDesc(buf, &out);
        const NativeHandle *nh = pGetHandle(buf);
        if (!nh || nh->numFds < 1 || out.stride < (uint32_t)width) {
            free_pool_buffers(pool);
            free(pool);
            return 0;
        }
        const uint64_t bytes64 = (uint64_t)out.stride * (uint64_t)height * 4ULL;
        if (bytes64 == 0 || bytes64 > 128ULL * 1024ULL * 1024ULL) {
            free_pool_buffers(pool);
            free(pool);
            return 0;
        }
        if (i == 0) {
            commonStride = out.stride;
            commonBytes = (uint32_t)bytes64;
            // Scan all handle fds: Qualcomm puts the pixel dma-buf at data[0], while MediaTek
            // gralloc puts a non-mmapable fd at data[0] and the pixel dma-buf at data[1].
            for (int f = 0; f < nh->numFds; ++f) {
                int cand = nh->data[f];
                if (cand < 0) continue;
                long fsz = lseek(cand, 0, SFOS_SEEK_END);
                if (fsz >= 0 && (uint64_t)fsz < bytes64) continue;
                void *testMap = mmap(NULL, (size_t)commonBytes, SFOS_PROT_READ | SFOS_PROT_WRITE,
                                     SFOS_MAP_SHARED, cand, 0);
                if (testMap == SFOS_MAP_FAILED) continue;
                struct sfos_dma_buf_sync s = { SFOS_DMA_BUF_SYNC_START | SFOS_DMA_BUF_SYNC_WRITE };
                int syncOk = (ioctl(cand, SFOS_DMA_BUF_IOCTL_SYNC, &s) == 0);
                if (syncOk) {
                    memset(testMap, 0, 4096);
                    s.flags = SFOS_DMA_BUF_SYNC_END | SFOS_DMA_BUF_SYNC_WRITE;
                    syncOk = (ioctl(cand, SFOS_DMA_BUF_IOCTL_SYNC, &s) == 0);
                }
                munmap(testMap, (size_t)commonBytes);
                if (syncOk) {
                    pixelFdIdx = f;
                    break;
                }
            }
            if (pixelFdIdx < 0) {
                free_pool_buffers(pool);
                free(pool);
                return 0;
            }
        } else if (out.stride != commonStride || nh->numFds <= pixelFdIdx || nh->data[pixelFdIdx] < 0) {
            free_pool_buffers(pool);
            free(pool);
            return 0;
        }
        pool->fds[i] = nh->data[pixelFdIdx];
    }

    pool->info.magic = SFOS_AHB_MAGIC;
    pool->info.width = (uint32_t)width;
    pool->info.height = (uint32_t)height;
    pool->info.directStridePx = commonStride;
    pool->info.directBytes = commonBytes;
    pool->info.desktopStridePx = commonStride;
    pool->info.desktopBytes = commonBytes;
    pool->info.flags = 3u;

    int lfd = socket(SFOS_AF_UNIX, SFOS_SOCK_STREAM | SFOS_SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        free_pool_buffers(pool);
        free(pool);
        return 0;
    }
    unlink(pool->sockPath);
    struct sfos_sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = SFOS_AF_UNIX;
    memcpy(addr.sun_path, pool->sockPath, pathLen + 1);
    if (bind(lfd, &addr, (uint32_t)(sizeof(addr.sun_family) + pathLen + 1)) != 0
            || chmod(pool->sockPath, 0600) != 0
            || listen(lfd, 8) != 0) {
        close(lfd);
        unlink(pool->sockPath);
        free_pool_buffers(pool);
        free(pool);
        return 0;
    }
    pool->listenFd = lfd;
    if (pthread_create(&pool->serverThread, NULL, ahb_server_main, pool) != 0) {
        close(lfd);
        unlink(pool->sockPath);
        free_pool_buffers(pool);
        free(pool);
        return 0;
    }
    pool->threadStarted = 1;
    return (jlong)(uintptr_t)pool;
}

static void unbind_textures_internal(AhbPool *pool) {
    if (!pool || !pool->texturesBound) return;
    if (pool->deleteTextures) {
        pool->deleteTextures(SFOS_AHB_TOTAL_SLOTS, pool->texIds);
    }
    if (pool->destroyImage && pool->boundDpy != EGL_NO_DISPLAY) {
        for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) {
            if (pool->images[i] != EGL_NO_IMAGE_KHR) {
                pool->destroyImage(pool->boundDpy, pool->images[i]);
                pool->images[i] = EGL_NO_IMAGE_KHR;
            }
        }
    }
    memset(pool->texIds, 0, sizeof(pool->texIds));
    pool->boundDpy = EGL_NO_DISPLAY;
    pool->texturesBound = 0;
}

JNIEXPORT jintArray JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeBindTextures(JNIEnv *env, jclass cls, jlong handle) {
    (void)cls;
    AhbPool *pool = (AhbPool *)(uintptr_t)handle;
    if (!pool) return NULL;
    unbind_textures_internal(pool);

    void *eglLib = dlopen("libEGL.so", SFOS_RTLD_NOW);
    void *glesLib = dlopen("libGLESv2.so", SFOS_RTLD_NOW);
    if (!eglLib || !glesLib) return NULL;

    PFN_eglGetCurrentDisplay pGetDpy = (PFN_eglGetCurrentDisplay)dlsym(eglLib, "eglGetCurrentDisplay");
    PFN_eglGetProcAddress pGetProc = (PFN_eglGetProcAddress)dlsym(eglLib, "eglGetProcAddress");
    PFN_glGenTextures pGenTex = (PFN_glGenTextures)dlsym(glesLib, "glGenTextures");
    PFN_glDeleteTextures pDelTex = (PFN_glDeleteTextures)dlsym(glesLib, "glDeleteTextures");
    PFN_glBindTexture pBindTex = (PFN_glBindTexture)dlsym(glesLib, "glBindTexture");
    PFN_glTexParameteri pTexParam = (PFN_glTexParameteri)dlsym(glesLib, "glTexParameteri");
    if (!pGetDpy || !pGetProc || !pGenTex || !pDelTex || !pBindTex || !pTexParam) return NULL;

    EGLDisplay dpy = pGetDpy();
    if (dpy == EGL_NO_DISPLAY) return NULL;

    PFN_eglGetNativeClientBufferANDROID pGetClient =
        (PFN_eglGetNativeClientBufferANDROID)pGetProc("eglGetNativeClientBufferANDROID");
    PFN_eglCreateImageKHR pCreateImg = (PFN_eglCreateImageKHR)pGetProc("eglCreateImageKHR");
    PFN_eglDestroyImageKHR pDestroyImg = (PFN_eglDestroyImageKHR)pGetProc("eglDestroyImageKHR");
    PFN_glEGLImageTargetTexture2DOES pTargetTex =
        (PFN_glEGLImageTargetTexture2DOES)pGetProc("glEGLImageTargetTexture2DOES");
    if (!pGetClient || !pCreateImg || !pDestroyImg || !pTargetTex) return NULL;

    pGenTex(SFOS_AHB_TOTAL_SLOTS, pool->texIds);
    const EGLint imgAttrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) {
        EGLClientBuffer cb = pGetClient(pool->bufs[i]);
        if (!cb) goto fail;
        EGLImageKHR img = pCreateImg(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, imgAttrs);
        if (img == EGL_NO_IMAGE_KHR) goto fail;
        pool->images[i] = img;
        pBindTex(GL_TEXTURE_2D, pool->texIds[i]);
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        pTexParam(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        pTargetTex(GL_TEXTURE_2D, img);
    }
    pBindTex(GL_TEXTURE_2D, 0);

    pool->boundDpy = dpy;
    pool->destroyImage = pDestroyImg;
    pool->deleteTextures = pDelTex;
    pool->texturesBound = 1;

    jintArray out = (*env)->NewIntArray(env, SFOS_AHB_TOTAL_SLOTS);
    if (!out) {
        unbind_textures_internal(pool);
        return NULL;
    }
    jint vals[SFOS_AHB_TOTAL_SLOTS];
    for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) vals[i] = (jint)pool->texIds[i];
    (*env)->SetIntArrayRegion(env, out, 0, SFOS_AHB_TOTAL_SLOTS, vals);
    return out;

fail:
    pool->boundDpy = dpy;
    pool->destroyImage = pDestroyImg;
    pool->deleteTextures = pDelTex;
    pool->texturesBound = 1;
    unbind_textures_internal(pool);
    return NULL;
}

JNIEXPORT void JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeUnbindTextures(JNIEnv *env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    AhbPool *pool = (AhbPool *)(uintptr_t)handle;
    unbind_textures_internal(pool);
}

JNIEXPORT void JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeDestroyPool(JNIEnv *env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    AhbPool *pool = (AhbPool *)(uintptr_t)handle;
    if (!pool) return;
    pool->stop = 1;
    if (pool->listenFd >= 0) {
        shutdown(pool->listenFd, SFOS_SHUT_RDWR);
        close(pool->listenFd);
        pool->listenFd = -1;
    }
    if (pool->sockPath[0]) {
        unlink(pool->sockPath);
        pool->sockPath[0] = '\0';
    }
    if (pool->threadStarted) {
        pthread_join(pool->serverThread, NULL);
        pool->threadStarted = 0;
    }
    free_pool_buffers(pool);
    free(pool);
}

JNIEXPORT void JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeFastCopy(
        JNIEnv *env, jclass cls, jobject dstBuf, jint dstOff, jobject srcBuf, jint srcOff, jint bytes) {
    (void)cls;
    if (!dstBuf || !srcBuf || dstOff < 0 || srcOff < 0 || bytes <= 0) return;
    unsigned char *dst = (unsigned char *)(*env)->GetDirectBufferAddress(env, dstBuf);
    const unsigned char *src = (const unsigned char *)(*env)->GetDirectBufferAddress(env, srcBuf);
    jlong dstCap = (*env)->GetDirectBufferCapacity(env, dstBuf);
    jlong srcCap = (*env)->GetDirectBufferCapacity(env, srcBuf);
    if (!dst || !src) return;
    if ((jlong)dstOff + (jlong)bytes > dstCap || (jlong)srcOff + (jlong)bytes > srcCap) return;
    memcpy(dst + dstOff, src + srcOff, (size_t)bytes);
}

JNIEXPORT jint JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeCreateWakeSocket(JNIEnv *env, jclass cls, jstring jPath) {
    (void)cls;
    if (!jPath) return -1;
    const char *pathUtf = (*env)->GetStringUTFChars(env, jPath, NULL);
    if (!pathUtf) return -1;
    size_t pathLen = strlen(pathUtf);
    if (pathLen == 0 || pathLen >= sizeof(((struct sfos_sockaddr_un *)0)->sun_path)) {
        (*env)->ReleaseStringUTFChars(env, jPath, pathUtf);
        return -1;
    }
    int fd = socket(SFOS_AF_UNIX, SFOS_SOCK_DGRAM | SFOS_SOCK_CLOEXEC, 0);
    if (fd < 0) {
        (*env)->ReleaseStringUTFChars(env, jPath, pathUtf);
        return -1;
    }
    unlink(pathUtf);
    struct sfos_sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = SFOS_AF_UNIX;
    memcpy(addr.sun_path, pathUtf, pathLen + 1);
    if (bind(fd, &addr, (uint32_t)(sizeof(addr.sun_family) + pathLen + 1)) != 0
            || chmod(pathUtf, 0600) != 0) {
        close(fd);
        unlink(pathUtf);
        (*env)->ReleaseStringUTFChars(env, jPath, pathUtf);
        return -1;
    }
    (*env)->ReleaseStringUTFChars(env, jPath, pathUtf);
    return (jint)fd;
}

JNIEXPORT jint JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeWaitWake(JNIEnv *env, jclass cls, jint fd) {
    (void)env;
    (void)cls;
    if (fd < 0) return -1;
    unsigned char buf[64];
    long n;
    do {
        n = recv(fd, buf, sizeof(buf), 0);
    } while (n < 0 && *__errno() == SFOS_EINTR);
    if (n <= 0) return -1;
    // Coalesce any additional queued wake datagrams so we never spin redundantly.
    while (recv(fd, buf, sizeof(buf), SFOS_MSG_DONTWAIT) > 0) {}
    return 1;
}

JNIEXPORT void JNICALL
Java_org_sailfishos_nativequick_QuickSurface_nativeCloseFd(JNIEnv *env, jclass cls, jint fd) {
    (void)env;
    (void)cls;
    if (fd >= 0) {
        shutdown(fd, SFOS_SHUT_RDWR);
        close(fd);
    }
}
