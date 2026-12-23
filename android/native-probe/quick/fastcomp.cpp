#include <QtCore/qcoreapplication.h>
#include <QtCore/qcoreevent.h>
#include <QtCore/qobject.h>
#include <QtCore/qthread.h>
#include <QtGui/qimage.h>
#include <QtGui/qopenglcontext.h>
#include <QtQuick/qsgtexture.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <stdint.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <vector>

struct wl_resource;
struct wl_client;
struct wl_shm_buffer;

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_STREAM_DRAW
#define GL_STREAM_DRAW 0x88E0
#endif
#ifndef GL_MAP_WRITE_BIT
#define GL_MAP_WRITE_BIT 0x0002
#endif
#ifndef GL_MAP_INVALIDATE_BUFFER_BIT
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#endif
#ifndef GL_MAP_UNSYNCHRONIZED_BIT
#define GL_MAP_UNSYNCHRONIZED_BIT 0x0020
#endif

namespace {

struct ParallelPboCopy {
    static constexpr int kWorkers = 3;
    pthread_t threads[kWorkers]{};
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t go = PTHREAD_COND_INITIALIZER;
    pthread_cond_t done = PTHREAD_COND_INITIALIZER;
    int startedCount = 0;
    bool initialized = false, stop = false;
    unsigned int generation = 0;
    int remaining = 0;
    unsigned char *dst = nullptr;
    const unsigned char *src = nullptr;
    size_t totalLen = 0;

    struct WorkerArg {
        ParallelPboCopy *self;
        int id;
    } args[kWorkers]{};

    static void *worker(void *arg) {
        auto *wa = static_cast<WorkerArg *>(arg);
        ParallelPboCopy *self = wa->self;
        const int id = wa->id;
        unsigned int seen = 0;
        pthread_mutex_lock(&self->mu);
        while (!self->stop) {
            while (self->generation == seen && !self->stop) pthread_cond_wait(&self->go, &self->mu);
            if (self->stop) break;
            seen = self->generation;
            const int nthreads = self->startedCount + 1;
            const size_t total = self->totalLen;
            const size_t chunk = (total / size_t(nthreads)) & ~size_t(63);
            const size_t begin = chunk * size_t(id + 1);
            const size_t end = (id + 1 == self->startedCount) ? total : chunk * size_t(id + 2);
            unsigned char *d = self->dst + begin;
            const unsigned char *s = self->src + begin;
            pthread_mutex_unlock(&self->mu);
            if (end > begin) std::memcpy(d, s, end - begin);
            pthread_mutex_lock(&self->mu);
            if (--self->remaining == 0) pthread_cond_signal(&self->done);
        }
        pthread_mutex_unlock(&self->mu);
        return nullptr;
    }

    void copy(void *d_void, const void *s_void, size_t n) {
        auto *d = static_cast<unsigned char *>(d_void);
        const auto *s = static_cast<const unsigned char *>(s_void);
        if (n < (1u << 20)) {
            std::memcpy(d, s, n);
            return;
        }
        if (!initialized) {
            initialized = true;
            for (int i = 0; i < kWorkers; ++i) {
                args[i] = {this, i};
                if (pthread_create(&threads[i], nullptr, worker, &args[i]) == 0)
                    ++startedCount;
                else
                    break;
            }
        }
        if (startedCount == 0) {
            std::memcpy(d, s, n);
            return;
        }
        const int nthreads = startedCount + 1;
        const size_t chunk = (n / size_t(nthreads)) & ~size_t(63);
        pthread_mutex_lock(&mu);
        dst = d;
        src = s;
        totalLen = n;
        remaining = startedCount;
        ++generation;
        pthread_cond_broadcast(&go);
        pthread_mutex_unlock(&mu);
        std::memcpy(d, s, chunk);
        pthread_mutex_lock(&mu);
        while (remaining > 0) pthread_cond_wait(&done, &mu);
        pthread_mutex_unlock(&mu);
    }
};

struct ShmReleaseEntry {
    const void *data = nullptr;
    wl_resource *res = nullptr;
    bool earlyReleased = false;
    bool pendingRelease = false;
};

struct ShmReleaseTracker {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    ShmReleaseEntry entries[32];
    int nextSlot = 0;

    void track(wl_resource *res, const void *data) {
        if (!res || !data) return;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.res == res || e.data == data) {
                e.res = res;
                e.data = data;
                e.earlyReleased = false;
                e.pendingRelease = false;
                pthread_mutex_unlock(&mu);
                return;
            }
        }
        entries[nextSlot] = {data, res, false, false};
        nextSlot = (nextSlot + 1) & 31;
        pthread_mutex_unlock(&mu);
    }

    void untrack(wl_resource *res) {
        if (!res) return;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.res == res) e = {};
        }
        pthread_mutex_unlock(&mu);
    }

    bool consumeEarlyRelease(wl_resource *res) {
        if (!res) return false;
        bool wasEarly = false;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.res == res) {
                wasEarly = e.earlyReleased;
                e = {};
                break;
            }
        }
        pthread_mutex_unlock(&mu);
        return wasEarly;
    }

    wl_resource *takeForEarlyRelease(const void *data) {
        if (!data) return nullptr;
        wl_resource *res = nullptr;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.data == data && e.res && !e.earlyReleased) {
                e.earlyReleased = true;
                e.pendingRelease = false;
                res = e.res;
                break;
            }
        }
        pthread_mutex_unlock(&mu);
        return res;
    }

    bool markPendingEarlyRelease(const void *data) {
        if (!data) return false;
        bool marked = false;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.data == data && e.res && !e.earlyReleased && !e.pendingRelease) {
                e.pendingRelease = true;
                marked = true;
                break;
            }
        }
        pthread_mutex_unlock(&mu);
        return marked;
    }

    int drainPendingReleases(wl_resource **out, int maxOut) {
        int count = 0;
        pthread_mutex_lock(&mu);
        for (auto &e : entries) {
            if (e.pendingRelease && !e.earlyReleased && e.res && count < maxOut) {
                e.pendingRelease = false;
                e.earlyReleased = true;
                out[count++] = e.res;
            }
        }
        pthread_mutex_unlock(&mu);
        return count;
    }
};

ShmReleaseTracker &shmTracker() {
    static ShmReleaseTracker t;
    return t;
}

ParallelPboCopy &pboCopier() {
    static ParallelPboCopy c;
    return c;
}

static void (*real_wl_resource_post_event_ptr)() = nullptr;

static void init_real_post_event() {
    if (!real_wl_resource_post_event_ptr) {
        real_wl_resource_post_event_ptr = reinterpret_cast<void (*)()>(dlsym(RTLD_NEXT, "wl_resource_post_event"));
    }
}

static void sendReleaseOnWaylandThread(wl_resource *res) {
    if (!res) return;
    static void (*real_post_array)(wl_resource *, uint32_t, void *) = nullptr;
    static wl_client *(*real_get_client)(wl_resource *) = nullptr;
    static void (*real_client_flush)(wl_client *) = nullptr;
    if (!real_post_array)
        real_post_array = reinterpret_cast<void (*)(wl_resource *, uint32_t, void *)>(
            dlsym(RTLD_NEXT, "wl_resource_post_event_array"));
    if (!real_get_client)
        real_get_client = reinterpret_cast<wl_client *(*)(wl_resource *)>(dlsym(RTLD_NEXT, "wl_resource_get_client"));
    if (!real_client_flush)
        real_client_flush = reinterpret_cast<void (*)(wl_client *)>(dlsym(RTLD_NEXT, "wl_client_flush"));
    if (real_post_array) {
        real_post_array(res, 0, nullptr);
        if (real_get_client && real_client_flush) {
            if (wl_client *cl = real_get_client(res)) real_client_flush(cl);
        }
    }
}

class EarlyReleaseDispatcher final : public QObject {
public:
    bool event(QEvent *ev) override {
        if (ev->type() == QEvent::User) {
            wl_resource *batch[32];
            const int n = shmTracker().drainPendingReleases(batch, 32);
            for (int i = 0; i < n; ++i) sendReleaseOnWaylandThread(batch[i]);
            return true;
        }
        return QObject::event(ev);
    }
};

static EarlyReleaseDispatcher *earlyDispatcher = nullptr;

static void ensureEarlyDispatcherOnGuiThread() {
    if (earlyDispatcher) return;
    if (auto *app = QCoreApplication::instance()) {
        if (QThread::currentThread() == app->thread()) {
            earlyDispatcher = new EarlyReleaseDispatcher();
            earlyDispatcher->setParent(app);
        }
    }
}

void releaseShmBufferEarly(const void *data) {
    auto *app = QCoreApplication::instance();
    if (!app || QThread::currentThread() == app->thread()) {
        wl_resource *res = shmTracker().takeForEarlyRelease(data);
        if (res) sendReleaseOnWaylandThread(res);
        return;
    }
    if (earlyDispatcher && shmTracker().markPendingEarlyRelease(data)) {
        QCoreApplication::postEvent(earlyDispatcher, new QEvent(QEvent::User), Qt::HighEventPriority);
    }
}

struct TexSlot {
    GLuint tex = 0;
    int w = 0;
    int h = 0;
    bool inUse = false;
    bool dirtyFull = true;
    int fullStreak = 0;
    std::vector<unsigned char> shadow;
};

struct PoolState {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    QOpenGLContext *ctx = nullptr;
    bool checked = false;
    bool bgraOk = false;
    bool pboOk = false;
    void *(*mapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = nullptr;
    GLboolean (*unmapBuffer)(GLenum) = nullptr;
    GLuint pbos[3] = {0, 0, 0};
    int pboIdx = 0;
    size_t pboCap = 0;
    TexSlot entries[4];
    int activeCount = 0;

    void initForCurrentContext() {
        auto *cur = QOpenGLContext::currentContext();
        if (checked && cur == ctx) return;
        ctx = cur;
        checked = true;
        bgraOk = false;
        pboOk = false;
        pbos[0] = pbos[1] = pbos[2] = 0;
        pboCap = 0;
        for (auto &s : entries) { s.tex = 0; s.w = s.h = 0; s.inUse = false; s.dirtyFull = true; s.fullStreak = 0; s.shadow.clear(); }
        const char *exts = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        if (exts && std::strstr(exts, "GL_EXT_texture_format_BGRA8888")) bgraOk = true;
        mapBufferRange = reinterpret_cast<void *(*)(GLenum, GLintptr, GLsizeiptr, GLbitfield)>(
            eglGetProcAddress("glMapBufferRange"));
        unmapBuffer = reinterpret_cast<GLboolean (*)(GLenum)>(
            eglGetProcAddress("glUnmapBuffer"));
        const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        if (mapBufferRange && unmapBuffer && ver && std::strstr(ver, "OpenGL ES 3.")) {
            glGenBuffers(3, pbos);
            if (pbos[0] && pbos[1] && pbos[2]) pboOk = true;
        }
        fprintf(stderr, "SFOS_FASTTEX bgra=%d pbo=%d ring=3 ver=%s\n", int(bgraOk), int(pboOk), ver ? ver : "?");
    }

    TexSlot *acquire(int w, int h) {
        pthread_mutex_lock(&mu);
        TexSlot *freeSame = nullptr;
        TexSlot *freeOther = nullptr;
        for (auto &s : entries) {
            if (s.inUse) continue;
            if (s.tex && s.w == w && s.h == h) { freeSame = &s; break; }
            if (!freeOther) freeOther = &s;
        }
        TexSlot *s = freeSame ? freeSame : freeOther;
        if (!s) {
            pthread_mutex_unlock(&mu);
            return nullptr;
        }
        s->inUse = true;
        ++activeCount;
        pthread_mutex_unlock(&mu);
        if (s->tex && (s->w != w || s->h != h)) {
            glDeleteTextures(1, &s->tex);
            s->tex = 0;
            s->shadow.clear();
        }
        if (!s->tex) {
            glGenTextures(1, &s->tex);
            glBindTexture(GL_TEXTURE_2D, s->tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_BGRA_EXT, w, h, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);
            s->w = w;
            s->h = h;
            s->dirtyFull = true;
            s->shadow.assign(size_t(w) * size_t(h) * 4, 0);
        }
        return s;
    }

    void release(TexSlot *s) {
        if (!s) return;
        pthread_mutex_lock(&mu);
        s->inUse = false;
        if (activeCount > 0) --activeCount;
        pthread_mutex_unlock(&mu);
    }
};

PoolState &pool() {
    static PoolState p;
    return p;
}

class FastWaylandTexture final : public QSGTexture {
    QImage pending;
    QSize sz;
    bool alpha;
    TexSlot *slot = nullptr;

public:
    FastWaylandTexture(const QImage &img, bool hasAlpha)
        : pending(img), sz(img.size()), alpha(hasAlpha) {}

    ~FastWaylandTexture() override {
        if (slot) pool().release(slot);
    }

    int textureId() const override { return slot ? int(slot->tex) : 0; }
    QSize textureSize() const override { return sz; }
    bool hasAlphaChannel() const override { return alpha; }
    bool hasMipmaps() const override { return false; }

    void bind() override {
        auto &p = pool();
        p.initForCurrentContext();
        if (!slot) {
            slot = p.acquire(sz.width(), sz.height());
            if (!slot) return;
        }
        glBindTexture(GL_TEXTURE_2D, slot->tex);
        updateBindOptions();
        if (!pending.isNull()) {
            const int w = sz.width();
            const int h = sz.height();
            const int stride = w * 4;
            const unsigned char *src = pending.constBits();
            int first = 0, end = h;
            // During sustained full-screen scrolling/animation, bypass shadow memcmp+memcpy to cut
            // CPU memory traffic by 65% (12.8 MB instead of 38.4 MB/frame), re-probing every 60 frames.
            const bool bypassShadow = slot->fullStreak >= 2 && (slot->fullStreak % 60) != 0;
            if (!bypassShadow && !slot->dirtyFull && slot->shadow.size() == size_t(stride) * size_t(h)) {
                unsigned char *sh = slot->shadow.data();
                while (first < end && std::memcmp(sh + size_t(first) * stride, src + size_t(first) * stride, stride) == 0)
                    ++first;
                if (first < end) {
                    while (end > first + 1 && std::memcmp(sh + size_t(end - 1) * stride, src + size_t(end - 1) * stride, stride) == 0)
                        --end;
                }
            }
            if (first < end) {
                const int rows = end - first;
                const size_t offset = size_t(first) * stride;
                const size_t bytes = size_t(rows) * stride;
                if (rows >= (h * 3) / 4) {
                    ++slot->fullStreak;
                    if (slot->fullStreak >= 2 && (slot->fullStreak % 60) != 0) {
                        slot->dirtyFull = true;
                    } else {
                        if (slot->shadow.size() == size_t(stride) * size_t(h))
                            std::memcpy(slot->shadow.data() + offset, src + offset, bytes);
                        slot->dirtyFull = false;
                    }
                } else {
                    slot->fullStreak = 0;
                    if (slot->shadow.size() == size_t(stride) * size_t(h))
                        std::memcpy(slot->shadow.data() + offset, src + offset, bytes);
                    slot->dirtyFull = false;
                }
                bool uploadedViaPbo = false;
                if (p.pboOk) {
                    const size_t fullBytes = size_t(stride) * size_t(h);
                    if (p.pboCap < fullBytes) {
                        for (int b = 0; b < 3; ++b) {
                            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, p.pbos[b]);
                            glBufferData(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(fullBytes), nullptr, GL_STREAM_DRAW);
                        }
                        p.pboCap = fullBytes;
                    }
                    const GLuint pbo = p.pbos[p.pboIdx];
                    p.pboIdx = (p.pboIdx + 1) % 3;
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
                    void *mapped = p.mapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, GLsizeiptr(bytes),
                                                    GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
                    if (mapped) {
                        pboCopier().copy(mapped, src + offset, bytes);
                        p.unmapBuffer(GL_PIXEL_UNPACK_BUFFER);
                        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, w, rows, GL_BGRA_EXT, GL_UNSIGNED_BYTE, nullptr);
                        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                        uploadedViaPbo = true;
                    } else {
                        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                    }
                }
                if (!uploadedViaPbo) {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, w, rows, GL_BGRA_EXT, GL_UNSIGNED_BYTE, src + offset);
                }
            } else {
                slot->fullStreak = 0;
            }
            // Buffer pixels are now copied into GPU PBO/texture; immediately release wl_buffer
            // so the app can render frame K+1 without blocking on Lipstick's next frame.
            releaseShmBufferEarly(src);
            pending = QImage();
        }
    }
};

} // namespace

extern "C" int sfos_check_post_event(wl_resource *res, uint32_t opcode, void **real_out) {
    init_real_post_event();
    *real_out = reinterpret_cast<void *>(real_wl_resource_post_event_ptr);
    if (opcode == 0 && shmTracker().consumeEarlyRelease(res)) return 1;
    return 0;
}

extern "C" {

wl_shm_buffer *wl_shm_buffer_get(wl_resource *resource) {
    static wl_shm_buffer *(*real_get)(wl_resource *) = nullptr;
    static void *(*real_data)(wl_shm_buffer *) = nullptr;
    if (!real_get) real_get = reinterpret_cast<wl_shm_buffer *(*)(wl_resource *)>(dlsym(RTLD_NEXT, "wl_shm_buffer_get"));
    if (!real_data) real_data = reinterpret_cast<void *(*)(wl_shm_buffer *)>(dlsym(RTLD_NEXT, "wl_shm_buffer_get_data"));
    wl_shm_buffer *shm = real_get ? real_get(resource) : nullptr;
    if (shm && real_data) {
        ensureEarlyDispatcherOnGuiThread();
        shmTracker().track(resource, real_data(shm));
    }
    return shm;
}

void wl_resource_destroy(wl_resource *resource) {
    static void (*real_destroy)(wl_resource *) = nullptr;
    if (!real_destroy) real_destroy = reinterpret_cast<void (*)(wl_resource *)>(dlsym(RTLD_NEXT, "wl_resource_destroy"));
    shmTracker().untrack(resource);
    if (real_destroy) real_destroy(resource);
}

// Tail-call trampoline preserving all AArch64 variadic registers/stack for wl_resource_post_event.
__attribute__((naked)) void wl_resource_post_event(wl_resource *, uint32_t, ...) {
    __asm__ volatile(
        "sub sp, sp, #96\n"
        "stp x0, x1, [sp, #0]\n"
        "stp x2, x3, [sp, #16]\n"
        "stp x4, x5, [sp, #32]\n"
        "stp x6, x7, [sp, #48]\n"
        "stp x8, x30, [sp, #64]\n"
        "add x2, sp, #80\n"
        "bl sfos_check_post_event\n"
        "mov x17, x0\n"
        "ldr x16, [sp, #80]\n"
        "ldp x0, x1, [sp, #0]\n"
        "ldp x2, x3, [sp, #16]\n"
        "ldp x4, x5, [sp, #32]\n"
        "ldp x6, x7, [sp, #48]\n"
        "ldp x8, x30, [sp, #64]\n"
        "add sp, sp, #96\n"
        "cbnz x17, 1f\n"
        "cbz x16, 1f\n"
        "br x16\n"
        "1: ret\n"
    );
}

// Turnip's Wayland WSI tags ANGLE's alpha-bearing wl_shm buffers as XRGB8888 (1).
// Reporting ARGB8888 (0) in Lipstick enables Qt SceneGraph blending over ApplicationBackground.
uint32_t wl_shm_buffer_get_format(void *buffer) {
    static uint32_t (*real_fn)(void *) = nullptr;
    if (!real_fn) real_fn = reinterpret_cast<uint32_t (*)(void *)>(dlsym(RTLD_NEXT, "wl_shm_buffer_get_format"));
    uint32_t fmt = real_fn ? real_fn(buffer) : 0;
    return fmt == 1 ? 0 : fmt;
}

// Fast-path Wayland wl_shm surface textures in Lipstick: reuse pooled GL_BGRA_EXT textures
// with dirty-row glTexSubImage2D/PBO upload, eliminating per-frame CPU BGRA->RGBA swizzle & VkImage churn.
QSGTexture *_ZNK12QQuickWindow22createTextureFromImageERK6QImage(const void *self, const QImage &image) {
    static QSGTexture *(*real_fn)(const void *, const QImage &) = nullptr;
    if (!real_fn)
        real_fn = reinterpret_cast<QSGTexture *(*)(const void *, const QImage &)>(
            dlsym(RTLD_NEXT, "_ZNK12QQuickWindow22createTextureFromImageERK6QImage"));
    const auto fmt = image.format();
    if (image.width() >= 500 && image.height() >= 500
            && image.bytesPerLine() == image.width() * 4
            && (fmt == QImage::Format_ARGB32_Premultiplied || fmt == QImage::Format_ARGB32 || fmt == QImage::Format_RGB32)) {
        auto &p = pool();
        if (QOpenGLContext::currentContext()) {
            p.initForCurrentContext();
            if (p.bgraOk)
                return new FastWaylandTexture(image, fmt != QImage::Format_RGB32);
        }
    }
    return real_fn(self, image);
}

} // extern "C"
