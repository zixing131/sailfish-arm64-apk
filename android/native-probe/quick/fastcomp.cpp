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
#include <vector>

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

struct TexSlot {
    GLuint tex = 0;
    int w = 0;
    int h = 0;
    bool inUse = false;
    bool dirtyFull = true;
    std::vector<unsigned char> shadow;
};

struct PoolState {
    QOpenGLContext *ctx = nullptr;
    bool checked = false;
    bool bgraOk = false;
    bool pboOk = false;
    void *(*mapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield) = nullptr;
    GLboolean (*unmapBuffer)(GLenum) = nullptr;
    GLuint pbos[2] = {0, 0};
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
        pbos[0] = pbos[1] = 0;
        pboCap = 0;
        for (auto &s : entries) { s.tex = 0; s.w = s.h = 0; s.inUse = false; s.dirtyFull = true; s.shadow.clear(); }
        const char *exts = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        if (exts && std::strstr(exts, "GL_EXT_texture_format_BGRA8888")) bgraOk = true;
        mapBufferRange = reinterpret_cast<void *(*)(GLenum, GLintptr, GLsizeiptr, GLbitfield)>(
            eglGetProcAddress("glMapBufferRange"));
        unmapBuffer = reinterpret_cast<GLboolean (*)(GLenum)>(
            eglGetProcAddress("glUnmapBuffer"));
        const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        if (mapBufferRange && unmapBuffer && ver && std::strstr(ver, "OpenGL ES 3.")) {
            glGenBuffers(2, pbos);
            if (pbos[0] && pbos[1]) pboOk = true;
        }
        fprintf(stderr, "SFOS_FASTTEX bgra=%d pbo=%d ver=%s\n", int(bgraOk), int(pboOk), ver ? ver : "?");
    }

    TexSlot *acquire(int w, int h) {
        TexSlot *freeSame = nullptr;
        TexSlot *freeOther = nullptr;
        for (auto &s : entries) {
            if (s.inUse) continue;
            if (s.tex && s.w == w && s.h == h) { freeSame = &s; break; }
            if (!freeOther) freeOther = &s;
        }
        TexSlot *s = freeSame ? freeSame : freeOther;
        if (!s) return nullptr;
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
        s->inUse = true;
        ++activeCount;
        return s;
    }

    void release(TexSlot *s) {
        if (!s) return;
        s->inUse = false;
        if (activeCount > 0) --activeCount;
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
            if (!slot->dirtyFull && slot->shadow.size() == size_t(stride) * size_t(h)) {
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
                if (slot->shadow.size() == size_t(stride) * size_t(h))
                    std::memcpy(slot->shadow.data() + offset, src + offset, bytes);
                slot->dirtyFull = false;
                bool uploadedViaPbo = false;
                if (p.pboOk) {
                    const size_t fullBytes = size_t(stride) * size_t(h);
                    if (p.pboCap < fullBytes) {
                        for (int b = 0; b < 2; ++b) {
                            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, p.pbos[b]);
                            glBufferData(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(fullBytes), nullptr, GL_STREAM_DRAW);
                        }
                        p.pboCap = fullBytes;
                    }
                    const GLuint pbo = p.pbos[p.pboIdx];
                    p.pboIdx ^= 1;
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
                    void *mapped = p.mapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, GLsizeiptr(bytes),
                                                    GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
                    if (mapped) {
                        std::memcpy(mapped, src + offset, bytes);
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
            }
            pending = QImage();
        }
    }
};

} // namespace

extern "C" {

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
