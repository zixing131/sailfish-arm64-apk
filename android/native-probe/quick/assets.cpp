#include <QtCore/qcoreapplication.h>
#include <QtCore/qcoreevent.h>
#include <QtCore/qdir.h>
#include <QtCore/qdiriterator.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qfile.h>
#include <QtCore/qmetaobject.h>
#include <QtCore/qmimedata.h>
#include <QtCore/qobject.h>
#include <QtCore/qsocketnotifier.h>
#include <QtCore/private/qfsfileengine_p.h>
#include <QtCore/private/qabstractanimation_p.h>
#include <QtGui/qclipboard.h>
#include <QtGui/qfont.h>
#include <QtGui/qfontmetrics.h>
#include <QtGui/qgenericplugin.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qimage.h>
#include <QtGui/qopenglcontext.h>
#include <QtGui/qopenglfunctions.h>
#include <QtGui/qopenglshaderprogram.h>
#include <QtGui/qpainter.h>
#include <QtGui/qstylehints.h>
#include <QtGui/qevent.h>
#include <QtQml/qqml.h>
#include <QtQuick/qquickwindow.h>
#include <QtQuick/qquickitem.h>
#include <QtQuick/qquickitemgrabresult.h>
#include <QtCore/qpointer.h>
#include <QtCore/qsharedpointer.h>
#include <QtGui/qpa/qplatformnativeinterface.h>
#include <QtCore/qtimer.h>
#include <QtCore/qtranslator.h>
#include <QtCore/qurl.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusconnectioninterface.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbuspendingcall.h>
#include <QtGui/qdesktopservices.h>
#include <QtCompositor/qwaylandcompositor.h>
#include <QtCompositor/qwaylandoutput.h>
#include <wayland-client.h>
#include <wayland-server.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <unistd.h>
#include "network.h"
#include "pictures.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <mutex>
#include <vector>

// Public Lipstick QML path API (lipstickqmlpath.h, not part of the Qt SDK).
class QmlPath {
public:
    static void prepend(const QString &path);
};

// Sailfish mlite5 dconf binding (libmlite5.so.0), matching Sailfish Silica's DeclarativeFrameRate.
class MDConfItem : public QObject {
    Q_OBJECT
    void *priv;
public:
    explicit MDConfItem(const QString &key, QObject *parent = nullptr);
    ~MDConfItem() override;
    QVariant value() const;
signals:
    void valueChanged();
};

namespace {

int parseCornerInsetFromEnv(int width) {
    const QByteArray raw = qgetenv("SFOS_ROUNDED_CORNERS");
    int maxR = 0;
    int cur = 0;
    bool inNum = false;
    for (char c : raw) {
        if (c >= '0' && c <= '9') {
            cur = cur * 10 + (c - '0');
            inNum = true;
        } else {
            if (inNum && cur > maxR && cur < width / 3) maxR = cur;
            cur = 0;
            inNum = false;
        }
    }
    if (inNum && cur > maxR && cur < width / 3) maxR = cur;
    return qMax(24, maxR > 0 ? (maxR / 2) : (width / 36));
}

struct DirectApi {
    void (*beginFrame)(int, uint64_t, int, int, int) = nullptr;
    void (*beginFrameEx)(int, uint64_t, int, int, int, int, const void *, const void *) = nullptr;
    void (*forceDisable)() = nullptr;
    void (*setBgRgba)(uint64_t, const void *, int, int) = nullptr;
    void (*setBgSolid)(uint64_t, uint32_t, int, int) = nullptr;
    int (*isBgCaptured)(uint64_t) = nullptr;
    int (*isSkippingFrame)() = nullptr;
    int (*hasFrameWork)() = nullptr;
    void (*setFpsAtlas)(const void *, int, int, int, int, int, int) = nullptr;
    void (*updateFps)(int, int, uint32_t, int, const float *, int) = nullptr;
    void (*setWaylandSurface)(void *, void *) = nullptr;
    bool resolved = false;

    void resolve() {
        if (resolved) return;
        resolved = true;
        beginFrame = reinterpret_cast<void (*)(int, uint64_t, int, int, int)>(dlsym(RTLD_DEFAULT, "sfos_direct_begin_frame"));
        beginFrameEx = reinterpret_cast<void (*)(int, uint64_t, int, int, int, int, const void *, const void *)>(
                dlsym(RTLD_DEFAULT, "sfos_direct_begin_frame_ex"));
        forceDisable = reinterpret_cast<void (*)()>(dlsym(RTLD_DEFAULT, "sfos_direct_force_disable"));
        setBgRgba = reinterpret_cast<void (*)(uint64_t, const void *, int, int)>(dlsym(RTLD_DEFAULT, "sfos_direct_set_bg_rgba"));
        setBgSolid = reinterpret_cast<void (*)(uint64_t, uint32_t, int, int)>(dlsym(RTLD_DEFAULT, "sfos_direct_set_bg_solid"));
        isBgCaptured = reinterpret_cast<int (*)(uint64_t)>(dlsym(RTLD_DEFAULT, "sfos_direct_is_bg_captured"));
        isSkippingFrame = reinterpret_cast<int (*)()>(dlsym(RTLD_DEFAULT, "sfos_direct_is_skipping_frame"));
        hasFrameWork = reinterpret_cast<int (*)()>(dlsym(RTLD_DEFAULT, "sfos_direct_has_frame_work"));
        setFpsAtlas = reinterpret_cast<void (*)(const void *, int, int, int, int, int, int)>(dlsym(RTLD_DEFAULT, "sfos_direct_set_fps_atlas"));
        updateFps = reinterpret_cast<void (*)(int, int, uint32_t, int, const float *, int)>(dlsym(RTLD_DEFAULT, "sfos_direct_update_fps"));
        setWaylandSurface = reinterpret_cast<void (*)(void *, void *)>(dlsym(RTLD_DEFAULT, "sfos_direct_set_wayland_surface"));
    }
};

DirectApi &directApi() {
    static DirectApi api;
    return api;
}

// 3-digit (0-999) VRR-friendly OpenGL framerate overlay replacing Silica's 2-digit (99-capped) counter.
class FramerateOverlay final : public QObject {
    QQuickWindow *win;
    const bool isCompositor;
    MDConfItem *dconf = nullptr;
    QTimer idleTimer;
    std::atomic<int> mode{0};        // 0=off, 1=simple, 2=detailed
    std::atomic<bool> idleDecay{false};
    std::atomic<bool> configDirty{false};
    std::atomic<long long> lastArmNs{0};

    // GUI-thread rendered glyph atlas ("0123456789") shared safely with the GL render thread.
    std::mutex atlasMu;
    QImage atlasImg;
    int atlasCellW = 0;
    int atlasCellH = 0;
    int atlasForWidth = 0;
    bool atlasDirty = false;

    // Render-thread-only GL state & timing history.
    QOpenGLShaderProgram *colorProg = nullptr;
    QOpenGLShaderProgram *texProg = nullptr;
    GLuint atlasTex = 0;
    int texCellW = 0;
    int texCellH = 0;
    static constexpr int kRingSize = 256;
    static constexpr int kHistSize = 120;
    long long tsRing[kRingSize]{};
    int tsCount = 0;
    int tsHead = 0;
    float histMs[kHistSize]{};
    int histPos = 0;
    int displayedFps = 0;

    static long long monoNs() {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }

    int parseMode(const QByteArray &val) const {
        if (isCompositor) {
            if (val == "simple" || val == "simple-compositor") return 1;
            if (val == "detailed" || val == "detailed-compositor") return 2;
        } else {
            if (val == "simple-application") return 1;
            if (val == "detailed-application") return 2;
        }
        return 0;
    }

    static int resolveSilicaFontSize(int fbW) {
        using InstanceFn = void *(*)();
        using SizeFn = int (*)(const void *);
        static auto themeInst = reinterpret_cast<InstanceFn>(dlsym(RTLD_DEFAULT, "_ZN6Silica5Theme8instanceEv"));
        static auto fontMed = reinterpret_cast<SizeFn>(dlsym(RTLD_DEFAULT, "_ZNK6Silica5Theme14fontSizeMediumEv"));
        if (themeInst && fontMed) {
            if (void *t = themeInst()) {
                const int px = fontMed(t);
                if (px >= 20 && px <= 140) return px;
            }
        }
        return qBound(42, fbW / 17, 92);
    }

    void buildAtlasOnGuiThread() {
        const int fbW = qMax(1, int(std::lround(win->width() * win->devicePixelRatio())));
        if (atlasForWidth == fbW && !atlasImg.isNull()) return;
        // Match Sailfish Silica DeclarativeFrameRate exactly: default app QFont at Theme.fontSizeMedium.
        QFont font;
        font.setPixelSize(resolveSilicaFontSize(fbW));
        const QFontMetrics fm(font);
        int cw = 0;
        for (int d = 0; d < 10; ++d) cw = qMax(cw, fm.width(QChar('0' + d)));
        cw = qMax(cw, 12);
        const int ch = fm.height();
        QImage img(cw * 10, ch, QImage::Format_RGBA8888);
        img.fill(Qt::transparent);
        QPainter p(&img);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        p.setFont(font);
        p.setPen(Qt::white);
        for (int d = 0; d < 10; ++d) {
            p.drawText(QRect(d * cw, 0, cw, ch), Qt::AlignCenter, QString(QChar('0' + d)));
        }
        p.end();
        std::lock_guard<std::mutex> lk(atlasMu);
        atlasImg = img;
        atlasCellW = cw;
        atlasCellH = ch;
        atlasForWidth = fbW;
        atlasDirty = true;
        if (isCompositor) {
            auto &api = directApi();
            api.resolve();
            if (api.setFpsAtlas) {
                const int fbH = qMax(1, int(std::lround(win->height() * win->devicePixelRatio())));
                const int rightInset = qMax(24, parseCornerInsetFromEnv(fbW) * 3 / 4);
                api.setFpsAtlas(img.constBits(), img.width(), img.height(), cw, rightInset, fbW, fbH);
            }
        }
    }

    void updateConfig() {
        const QVariant v = dconf ? dconf->value() : QVariant();
        const QByteArray val = v.isValid() ? v.toByteArray().trimmed() : QByteArray();
        const int m = parseMode(val);
        mode.store(m, std::memory_order_relaxed);
        if (m != 0) buildAtlasOnGuiThread();
        else idleTimer.stop();
        if (isCompositor) {
            auto &api = directApi();
            api.resolve();
            if (api.updateFps) api.updateFps(m, m != 0 ? qMax(1, displayedFps) : 0, 0, histPos, histMs, kHistSize);
            configDirty.store(true, std::memory_order_relaxed);
        }
        win->update();
    }

    bool ensureShaders() {
        if (colorProg && texProg) return true;
        if (!colorProg) {
            colorProg = new QOpenGLShaderProgram();
            const bool ok =
                colorProg->addShaderFromSourceCode(QOpenGLShader::Vertex,
                    "attribute vec2 aPos;\n"
                    "attribute vec4 aCol;\n"
                    "varying vec4 vCol;\n"
                    "void main() { vCol = aCol; gl_Position = vec4(aPos, 0.0, 1.0); }\n") &&
                colorProg->addShaderFromSourceCode(QOpenGLShader::Fragment,
                    "precision mediump float;\n"
                    "varying vec4 vCol;\n"
                    "void main() { gl_FragColor = vCol; }\n");
            colorProg->bindAttributeLocation("aPos", 0);
            colorProg->bindAttributeLocation("aCol", 1);
            if (!ok || !colorProg->link()) { delete colorProg; colorProg = nullptr; return false; }
        }
        if (!texProg) {
            texProg = new QOpenGLShaderProgram();
            const bool ok =
                texProg->addShaderFromSourceCode(QOpenGLShader::Vertex,
                    "attribute vec2 aPos;\n"
                    "attribute vec2 aUv;\n"
                    "varying vec2 vUv;\n"
                    "void main() { vUv = aUv; gl_Position = vec4(aPos, 0.0, 1.0); }\n") &&
                texProg->addShaderFromSourceCode(QOpenGLShader::Fragment,
                    "precision mediump float;\n"
                    "uniform sampler2D uTex;\n"
                    "varying vec2 vUv;\n"
                    "void main() { gl_FragColor = texture2D(uTex, vUv); }\n");
            texProg->bindAttributeLocation("aPos", 0);
            texProg->bindAttributeLocation("aUv", 1);
            if (!ok || !texProg->link()) { delete texProg; texProg = nullptr; return false; }
        }
        return true;
    }

    void cleanupGl() {
        if (atlasTex) {
            if (auto *ctx = QOpenGLContext::currentContext()) {
                ctx->functions()->glDeleteTextures(1, &atlasTex);
            }
            atlasTex = 0;
        }
        delete colorProg; colorProg = nullptr;
        delete texProg; texProg = nullptr;
        std::lock_guard<std::mutex> lk(atlasMu);
        atlasDirty = !atlasImg.isNull();
    }

    void render() {
        auto &api = directApi();
        api.resolve();
        const bool skipping = isCompositor && api.isSkippingFrame && api.isSkippingFrame() != 0;
        const int curMode = mode.load(std::memory_order_relaxed);
        if (curMode == 0) {
            if (isCompositor && api.updateFps) api.updateFps(0, 0, 0, 0, nullptr, 0);
            return;
        }
        // Ignore hidden background Lipstick ticks behind an active Direct Scanout app.
        if (skipping && api.hasFrameWork && api.hasFrameWork() == 0) return;

        const long long nowNs = monoNs();
        bool isIdleFrame = false;
        float lastDtMs = 8.3f;
        if (idleDecay.exchange(false, std::memory_order_relaxed)) {
            tsCount = 0;
            displayedFps = 1;
            isIdleFrame = true;
        } else {
            if (tsCount > 0) {
                const long long prevNs = tsRing[(tsHead - 1 + kRingSize) % kRingSize];
                const long long deltaNs = nowNs - prevNs;
                if (deltaNs > 700000000LL) {
                    tsCount = 0;
                    lastDtMs = 8.3f;
                    histMs[histPos] = 8.3f;
                } else {
                    lastDtMs = float(deltaNs) / 1e6f;
                    histMs[histPos] = lastDtMs;
                }
            } else {
                histMs[histPos] = 8.3f;
            }
            histPos = (histPos + 1) % kHistSize;
            tsRing[tsHead] = nowNs;
            tsHead = (tsHead + 1) % kRingSize;
            if (tsCount < kRingSize) ++tsCount;

            // Count samples within the trailing 600 ms sliding window for responsive, steady 3-digit FPS.
            int inWindow = 0;
            long long oldestNs = nowNs;
            for (int k = 0; k < tsCount; ++k) {
                const long long t = tsRing[(tsHead - 1 - k + kRingSize) % kRingSize];
                if (nowNs - t > 600000000LL) break;
                oldestNs = t;
                ++inWindow;
            }
            if (inWindow >= 2 && nowNs > oldestNs) {
                const double fps = double(inWindow - 1) * 1e9 / double(nowNs - oldestNs);
                displayedFps = qBound(1, int(std::llround(fps)), 999);
            } else {
                displayedFps = 1;
            }
            // Arm idle-decay one-shot timer on GUI thread (at most once per 200 ms) so idle GPU stays at base 1 Hz.
            long long prevArm = lastArmNs.load(std::memory_order_relaxed);
            if (nowNs - prevArm >= 200000000LL && lastArmNs.compare_exchange_strong(
                    prevArm, nowNs, std::memory_order_relaxed)) {
                QCoreApplication::postEvent(this, new QEvent(QEvent::User));
            }
        }

        if (isCompositor && api.updateFps) {
            const uint32_t dtUs = (isIdleFrame || displayedFps <= 1) ? 0u : uint32_t(qMax(1.0f, lastDtMs * 1000.0f));
            api.updateFps(curMode, displayedFps, dtUs, histPos, histMs, kHistSize);
        }
        if (skipping) return;

        auto *ctx = QOpenGLContext::currentContext();
        if (!ctx) return;
        auto *gl = ctx->functions();
        if (!gl || !ensureShaders()) return;

        // Upload digit atlas if freshly generated or resized on the GUI thread.
        {
            QImage upload;
            int cw = 0, ch = 0;
            {
                std::lock_guard<std::mutex> lk(atlasMu);
                if (atlasDirty && !atlasImg.isNull()) {
                    upload = atlasImg;
                    cw = atlasCellW;
                    ch = atlasCellH;
                    atlasDirty = false;
                }
            }
            if (!upload.isNull()) {
                if (!atlasTex) gl->glGenTextures(1, &atlasTex);
                gl->glBindTexture(GL_TEXTURE_2D, atlasTex);
                gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, upload.width(), upload.height(),
                                 0, GL_RGBA, GL_UNSIGNED_BYTE, upload.constBits());
                texCellW = cw;
                texCellH = ch;
            }
        }
        if (!atlasTex || texCellW <= 0 || texCellH <= 0) return;

        const int fbW = qMax(1, int(std::lround(win->width() * win->devicePixelRatio())));
        const int fbH = qMax(1, int(std::lround(win->height() * win->devicePixelRatio())));
        auto toNdcX = [fbW](float px) { return (px / float(fbW)) * 2.0f - 1.0f; };
        auto toNdcY = [fbH](float py) { return 1.0f - (py / float(fbH)) * 2.0f; };

        // Save minimal GL state mutated by overlay and restore afterwards.
        GLint prevProg = 0, prevTex = 0, prevActTex = 0, prevArrBuf = 0, prevElemBuf = 0, prevVp[4] = {};
        gl->glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
        gl->glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActTex);
        gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        gl->glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevArrBuf);
        gl->glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prevElemBuf);
        gl->glGetIntegerv(GL_VIEWPORT, prevVp);
        const GLboolean prevBlend = gl->glIsEnabled(GL_BLEND);
        const GLboolean prevDepth = gl->glIsEnabled(GL_DEPTH_TEST);
        const GLboolean prevScissor = gl->glIsEnabled(GL_SCISSOR_TEST);
        const GLboolean prevCull = gl->glIsEnabled(GL_CULL_FACE);

        gl->glViewport(0, 0, fbW, fbH);
        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
        gl->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        gl->glDisable(GL_DEPTH_TEST);
        gl->glDisable(GL_SCISSOR_TEST);
        gl->glDisable(GL_CULL_FACE);
        gl->glEnable(GL_BLEND);
        gl->glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        // Batch solid quads (6 vertices * (x,y,r,g,b,a) per quad).
        std::vector<float> solid;
        solid.reserve(curMode == 2 ? (kHistSize + 4) * 36 : 4 * 36);
        auto pushQuad = [&](float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
            const float nx0 = toNdcX(x0), nx1 = toNdcX(x1);
            const float ny0 = toNdcY(y0), ny1 = toNdcY(y1);
            const float verts[36] = {
                nx0, ny0, r, g, b, a,   nx0, ny1, r, g, b, a,   nx1, ny0, r, g, b, a,
                nx1, ny0, r, g, b, a,   nx0, ny1, r, g, b, a,   nx1, ny1, r, g, b, a
            };
            solid.insert(solid.end(), verts, verts + 36);
        };

        const float barH = float(curMode == 2 ? qMax(48, fbW / 18) : qMax(10, fbW / 110));
        const float barY0 = 0.0f;
        const float barY1 = barH;

        if (curMode == 1) {
            // Stay green on idle/smooth frames; only turn yellow/red on actual active frame drops (> 17 ms).
            float r = 0.0f, g = 0.92f, b = 0.0f;
            if (!isIdleFrame && displayedFps > 1) {
                if (lastDtMs > 30.0f) { r = 0.95f; g = 0.15f; b = 0.10f; }
                else if (lastDtMs > 17.5f) { r = 0.92f; g = 0.72f; b = 0.05f; }
            }
            pushQuad(0.0f, barY0, float(fbW), barY1, r, g, b, 0.95f);
            const float sweepX = (float(histPos) / float(kHistSize)) * float(fbW);
            pushQuad(sweepX, barY0, sweepX + qMax(6.0f, float(fbW) / 120.0f), barY1, 1.0f, 1.0f, 1.0f, 0.95f);
        } else {
            pushQuad(0.0f, barY0, float(fbW), barY1, 0.0f, 0.0f, 0.0f, 0.58f);
            const float colW = float(fbW) / float(kHistSize);
            for (int i = 0; i < kHistSize; ++i) {
                const float dt = histMs[i];
                const float norm = qBound(0.08f, dt / 25.0f, 1.0f);
                const float h = norm * (barH - 2.0f);
                float r = 0.08f, g = 0.92f, b = 0.25f;
                if (dt > 17.5f) { r = 0.95f; g = 0.18f; b = 0.18f; }
                else if (dt > 10.0f) { r = 0.95f; g = 0.78f; b = 0.12f; }
                const float bx0 = float(i) * colW;
                const float bx1 = bx0 + qMax(1.5f, colW - 1.0f);
                pushQuad(bx0, barY0, bx1, barY0 + h, r, g, b, 0.92f);
            }
            const float curX = float(histPos) * colW;
            pushQuad(curX, barY0, curX + qMax(3.0f, colW), barY1, 1.0f, 1.0f, 1.0f, 0.9f);
        }

        // Authentic Sailfish top-right 3-digit FPS box (0-999, exact Theme.fontSizeMedium, tight black backing).
        char digits[8];
        const int len = std::snprintf(digits, sizeof(digits), "%d", displayedFps);
        const float padX = 5.0f;
        const float padY = 0.0f;
        const float boxW = float(len * texCellW) + padX * 2.0f;
        const float boxH = float(texCellH) + padY * 2.0f;
        const float rightInset = float(qMax(24, parseCornerInsetFromEnv(fbW) * 3 / 4));
        const float topGap = 4.0f;
        const float boxX1 = float(fbW) - rightInset;
        const float boxX0 = boxX1 - boxW;
        const float boxY0 = barH + topGap;
        const float boxY1 = boxY0 + boxH;
        pushQuad(boxX0, boxY0, boxX1, boxY1, 0.0f, 0.0f, 0.0f, 0.88f);

        colorProg->bind();
        gl->glEnableVertexAttribArray(0);
        gl->glEnableVertexAttribArray(1);
        gl->glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), solid.data());
        gl->glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), solid.data() + 2);
        gl->glDrawArrays(GL_TRIANGLES, 0, GLsizei(solid.size() / 6));
        gl->glDisableVertexAttribArray(1);
        gl->glDisableVertexAttribArray(0);
        colorProg->release();

        // Draw 1..3 textured digit quads.
        std::vector<float> glyphs;
        glyphs.reserve(size_t(len) * 24);
        for (int i = 0; i < len; ++i) {
            const int d = digits[i] - '0';
            if (d < 0 || d > 9) continue;
            const float gx0 = boxX0 + padX + float(i * texCellW);
            const float gx1 = gx0 + float(texCellW);
            const float gy0 = boxY0 + padY;
            const float gy1 = gy0 + float(texCellH);
            const float nx0 = toNdcX(gx0), nx1 = toNdcX(gx1);
            const float ny0 = toNdcY(gy0), ny1 = toNdcY(gy1);
            const float u0 = float(d) * 0.1f, u1 = float(d + 1) * 0.1f;
            const float verts[24] = {
                nx0, ny0, u0, 0.0f,   nx0, ny1, u0, 1.0f,   nx1, ny0, u1, 0.0f,
                nx1, ny0, u1, 0.0f,   nx0, ny1, u0, 1.0f,   nx1, ny1, u1, 1.0f
            };
            glyphs.insert(glyphs.end(), verts, verts + 24);
        }
        if (!glyphs.empty()) {
            texProg->bind();
            gl->glActiveTexture(GL_TEXTURE0);
            gl->glBindTexture(GL_TEXTURE_2D, atlasTex);
            texProg->setUniformValue("uTex", 0);
            gl->glEnableVertexAttribArray(0);
            gl->glEnableVertexAttribArray(1);
            gl->glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), glyphs.data());
            gl->glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), glyphs.data() + 2);
            gl->glDrawArrays(GL_TRIANGLES, 0, GLsizei(glyphs.size() / 4));
            gl->glDisableVertexAttribArray(1);
            gl->glDisableVertexAttribArray(0);
            texProg->release();
        }

        // Restore GL state cleanly so Qt SceneGraph stays intact.
        gl->glViewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
        gl->glActiveTexture(GLenum(prevActTex));
        gl->glBindTexture(GL_TEXTURE_2D, GLuint(prevTex));
        gl->glBindBuffer(GL_ARRAY_BUFFER, GLuint(prevArrBuf));
        gl->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, GLuint(prevElemBuf));
        gl->glUseProgram(GLuint(prevProg));
        if (!prevBlend) gl->glDisable(GL_BLEND);
        if (prevDepth) gl->glEnable(GL_DEPTH_TEST);
        if (prevScissor) gl->glEnable(GL_SCISSOR_TEST);
        if (prevCull) gl->glEnable(GL_CULL_FACE);
        win->resetOpenGLState();
    }

public:
    FramerateOverlay(QQuickWindow *window, bool compositor)
        : QObject(window), win(window), isCompositor(compositor) {
        idleTimer.setSingleShot(true);
        idleTimer.setInterval(850);
        connect(&idleTimer, &QTimer::timeout, this, [this] {
            if (mode.load(std::memory_order_relaxed) != 0) {
                idleDecay.store(true, std::memory_order_relaxed);
                win->update();
            }
        });
        dconf = new MDConfItem(QStringLiteral("/desktop/jolla/silica_framerate"), this);
        connect(dconf, &MDConfItem::valueChanged, this, [this] { updateConfig(); });
        connect(win, &QWindow::widthChanged, this, [this] {
            if (mode.load(std::memory_order_relaxed) != 0) buildAtlasOnGuiThread();
        });
        connect(win, &QQuickWindow::afterRendering, this, [this] { render(); }, Qt::DirectConnection);
        connect(win, &QQuickWindow::sceneGraphInvalidated, this, [this] { cleanupGl(); }, Qt::DirectConnection);
        updateConfig();
    }

    bool consumeDirectFpsUpdate() {
        return idleDecay.load(std::memory_order_relaxed) || configDirty.exchange(false, std::memory_order_relaxed);
    }

    bool event(QEvent *ev) override {
        if (ev->type() == QEvent::User) {
            if (mode.load(std::memory_order_relaxed) != 0) idleTimer.start();
            return true;
        }
        return QObject::event(ev);
    }
};

} // namespace

// Detects when a single fullscreen Sailfish app is unobscured in Lipstick and activates
// Direct Scanout (bypassing Lipstick's Turnip GPU upload+draw+readback for locked 120 FPS).
class DirectScanoutController final : public QObject {
    Q_OBJECT
    QQuickWindow *win;
    FramerateOverlay *fps;
    QObject *cachedRoot = nullptr;
    bool surfaceBound = false;
    bool ambienceHooksBound = false;
    QByteArray lastAmbSig;
    std::atomic<long long> edgeGuardUntilNs{0};
    std::atomic<long long> ambienceGuardUntilNs{0};
    std::atomic<uint64_t> grabbedBgKey{0};
    std::atomic<uint64_t> pendingGrabKey{0};
    std::atomic<uint64_t> orientEpoch{1};

    struct BindAmbienceEvent final : QEvent {
        static constexpr Type EventType = static_cast<Type>(QEvent::User + 42);
        QPointer<QObject> wallpaper;
        explicit BindAmbienceEvent(QObject *wp) : QEvent(EventType), wallpaper(wp) {}
    };

    struct BgGrabEvent final : QEvent {
        static constexpr Type EventType = static_cast<Type>(QEvent::User + 41);
        uint64_t key;
        QPointer<QQuickItem> item;
        int w, h;
        bool bgraPremul;
        BgGrabEvent(uint64_t k, QQuickItem *it, int width, int height, bool bgra = false)
            : QEvent(EventType), key(k), item(it), w(width), h(height), bgraPremul(bgra) {}
    };

    static long long monoNs() {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }

    static bool isPropTrue(QObject *obj, const char *name) {
        return obj && obj->property(name).toBool();
    }

    QObject *findCompositorRoot() {
        if (cachedRoot) return cachedRoot;
        if (win->property("appLayer").isValid()) {
            cachedRoot = win;
            return cachedRoot;
        }
        if (auto *ci = win->contentItem()) {
            if (ci->property("appLayer").isValid()) {
                cachedRoot = ci;
                return cachedRoot;
            }
            for (auto *ch : ci->childItems()) {
                if (ch && ch->property("appLayer").isValid()) {
                    cachedRoot = ch;
                    return cachedRoot;
                }
            }
        }
        for (auto *ch : win->children()) {
            if (ch && ch->property("appLayer").isValid()) {
                cachedRoot = ch;
                return cachedRoot;
            }
        }
        return nullptr;
    }

    static void scanVisibleTree(QQuickItem *item, int &waylandCount, QQuickItem *surfs[2],
                                bool &hasOverlay, const char *&overlayName) {
        if (!item || !item->isVisible() || item->opacity() <= 0.01) return;
        const auto children = item->childItems();
        QList<QQuickItem *> negKids, posKids;
        for (auto *ch : children) {
            if (!ch) continue;
            if (ch->z() < 0.0) negKids.append(ch);
            else posKids.append(ch);
        }
        auto zLess = [](QQuickItem *a, QQuickItem *b) { return a->z() < b->z(); };
        if (negKids.size() > 1) std::stable_sort(negKids.begin(), negKids.end(), zLess);
        if (posKids.size() > 1) std::stable_sort(posKids.begin(), posKids.end(), zLess);
        for (auto *ch : negKids) scanVisibleTree(ch, waylandCount, surfs, hasOverlay, overlayName);
        const char *cls = item->metaObject()->className();
        if (item->inherits("QWaylandSurfaceItem")) {
            if (item->width() > 0 && item->height() > 0) {
                if (waylandCount < 2) surfs[waylandCount] = item;
                ++waylandCount;
            }
        }
        if (std::strstr(cls, "CloseGestureHint")) {
            if (isPropTrue(item, "active") || isPropTrue(item, "hinting")) {
                hasOverlay = true;
                overlayName = cls;
            }
        } else if (std::strstr(cls, "NotificationPreview") || std::strstr(cls, "VolumeControl")
                || std::strstr(cls, "Shutter") || std::strstr(cls, "UnresponsiveApplicationDialog")) {
            if (item->width() > 0 && item->height() > 0) {
                hasOverlay = true;
                overlayName = cls;
            }
        }
        if (std::strstr(cls, "OverlayLayer")) {
            for (auto *ch : children) {
                if (ch && ch->isVisible() && ch->opacity() > 0.01 && ch->width() > 0 && ch->height() > 0) {
                    hasOverlay = true;
                    overlayName = ch->metaObject()->className();
                }
            }
        }
        for (auto *ch : posKids) scanVisibleTree(ch, waylandCount, surfs, hasOverlay, overlayName);
    }

    void onBeforeSync() {
        auto &api = directApi();
        api.resolve();
        if (!api.beginFrame) return;
        if (!surfaceBound && api.setWaylandSurface) {
            if (auto *iface = QGuiApplication::platformNativeInterface()) {
                void *dpy = iface->nativeResourceForIntegration("wl_display");
                void *surf = iface->nativeResourceForWindow("surface", win);
                if (dpy && surf) {
                    api.setWaylandSurface(dpy, surf);
                    surfaceBound = true;
                }
            }
        }

        const int fbW = qMax(1, int(std::lround(win->width() * win->devicePixelRatio())));
        const int fbH = qMax(1, int(std::lround(win->height() * win->devicePixelRatio())));
        const int fpsUpdate = (fps && fps->consumeDirectFpsUpdate()) ? 1 : 0;

        bool eligible = false;
        bool twoLayer = false;
        uint64_t bgKey = 0;
        bool wantRenderBg = false;
        QQuickItem *bgGrabTarget = nullptr;
        QQuickItem *botItem = nullptr;
        QQuickItem *topItem = nullptr;

        const long long now = monoNs();
        QObject *root = findCompositorRoot();
        QObject *wallpaper = root ? root->property("wallpaper").value<QObject *>() : nullptr;
        QByteArray curAmbSig;
        if (wallpaper) {
            if (!ambienceHooksBound) {
                ambienceHooksBound = true;
                QCoreApplication::postEvent(this, new BindAmbienceEvent(wallpaper));
            }
            QObject *amb = wallpaper->property("ambience").value<QObject *>();
            QObject *appWp = wallpaper->property("applicationWallpaperItem").value<QObject *>();
            QObject *appLayerTmp = root ? root->property("appLayer").value<QObject *>() : nullptr;
            QQuickItem *underlayTmp = appLayerTmp ? appLayerTmp->property("underlayItem").value<QQuickItem *>() : nullptr;
            QObject *appBgCurItem = nullptr;
            if (underlayTmp) {
                for (auto *ch : underlayTmp->childItems()) {
                    if (ch && ch->isVisible() && ch->width() > 0 && ch->height() > 0) {
                        appBgCurItem = ch->property("item").value<QObject *>();
                        break;
                    }
                }
            }
            curAmbSig = QByteArray::number(reinterpret_cast<quintptr>(appWp), 16) + "|"
                      + QByteArray::number(reinterpret_cast<quintptr>(appBgCurItem), 16);
            if (amb) {
                curAmbSig += "|" + amb->property("url").toString().toUtf8()
                           + "|" + amb->property("applicationWallpaperUrl").toString().toUtf8()
                           + "|" + amb->property("wallpaperUrl").toString().toUtf8()
                           + "|" + amb->property("wallpaperFilter").toString().toUtf8()
                           + "|" + amb->property("colorScheme").toString().toUtf8()
                           + "|" + amb->property("highlightColor").toString().toUtf8();
            }
            if (!lastAmbSig.isEmpty() && curAmbSig != lastAmbSig) {
                lastAmbSig = curAmbSig;
                ambienceGuardUntilNs.store(now + 1200000000LL, std::memory_order_relaxed);
                grabbedBgKey.store(0, std::memory_order_release);
                pendingGrabKey.store(0, std::memory_order_release);
                if (api.forceDisable) api.forceDisable();
            } else if (lastAmbSig.isEmpty()) {
                lastAmbSig = curAmbSig;
            }
        }
        if (now >= edgeGuardUntilNs.load(std::memory_order_relaxed)
                && now >= ambienceGuardUntilNs.load(std::memory_order_relaxed)) {
            if (root && !isPropTrue(root, "deviceIsLocked") && !isPropTrue(root, "floatingScreenshotButtonActive")
                    && !isPropTrue(root, "homeVisible")
                    && root->property("keyboardHeight").toReal() <= 0.5) {
                QObject *appLayer = root->property("appLayer").value<QObject *>();
                QObject *topmost = root->property("topmostWindow").value<QObject *>();
                QObject *appWin = appLayer ? appLayer->property("window").value<QObject *>() : nullptr;
                QObject *homeLayer = root->property("homeLayer").value<QObject *>();
                QObject *launcherLayer = root->property("launcherLayer").value<QObject *>();
                QObject *topMenuLayer = root->property("topMenuLayer").value<QObject *>();
                QObject *lockLayer = root->property("lockScreenLayer").value<QObject *>();
                QObject *dialogLayer = root->property("dialogLayer").value<QObject *>();
                QObject *alarmLayer = root->property("alarmLayer").value<QObject *>();
                QObject *cameraLayer = root->property("cameraLayer").value<QObject *>();
                QObject *shutdownLayer = root->property("shutdownLayer").value<QObject *>();
                QObject *notifOverview = root->property("notificationOverviewLayer").value<QObject *>();
                QObject *peekLayer = root->property("peekingLayer").value<QObject *>();

                if (appLayer && appWin && topmost == appWin
                        && isPropTrue(appLayer, "opaque") && !isPropTrue(appLayer, "renderSnapshot")
                        && !isPropTrue(appLayer, "peekedAt") && !isPropTrue(appLayer, "peekingAtHome")
                        && !isPropTrue(appLayer, "closingToHome") && !isPropTrue(appLayer, "snapshotInUse")
                        && appLayer->property("closingWindowId").toInt() == 0
                        && appLayer->property("pendingWindowId").toInt() == 0
                        && !isPropTrue(homeLayer, "active")
                        && !isPropTrue(launcherLayer, "exposed")
                        && !isPropTrue(topMenuLayer, "exposed")
                        && !isPropTrue(lockLayer, "exposed")
                        && !isPropTrue(dialogLayer, "exposed")
                        && !isPropTrue(alarmLayer, "exposed")
                        && !isPropTrue(cameraLayer, "exposed")
                        && !isPropTrue(shutdownLayer, "exposed")
                        && !isPropTrue(notifOverview, "exposed")
                        && (!peekLayer || (isPropTrue(peekLayer, "opaque")
                            && !isPropTrue(peekLayer, "peeking")
                            && !isPropTrue(peekLayer, "closing")))
                        && (!wallpaper || (!isPropTrue(wallpaper, "animating") && !isPropTrue(wallpaper, "transitioning")))) {
                    if (auto *appItem = qobject_cast<QQuickItem *>(appWin)) {
                        const QPointF tl = appItem->mapToScene(QPointF(0, 0));
                        const qreal winOp = appWin->property("windowOpacity").isValid()
                                ? appWin->property("windowOpacity").toReal() : 1.0;
                        if (appItem->isVisible() && appItem->opacity() >= 0.999 && winOp >= 0.999
                                && std::abs(appItem->scale() - 1.0) <= 0.001
                                && std::abs(appItem->rotation()) <= 0.01
                                && std::abs(tl.x()) <= 0.5 && std::abs(tl.y()) <= 0.5
                                && std::abs(appItem->width() - win->width()) <= 1.0
                                && std::abs(appItem->height() - win->height()) <= 1.0) {
                            int wlCount = 0;
                            QQuickItem *surfs[2] = {nullptr, nullptr};
                            bool hasOverlay = false;
                            const char *overlayName = "";
                            scanVisibleTree(win->contentItem(), wlCount, surfs, hasOverlay, overlayName);
                            auto coversScreen = [this](QQuickItem *s) -> bool {
                                if (!s) return false;
                                const QPointF p0 = s->mapToScene(QPointF(0, 0));
                                const QPointF p1 = s->mapToScene(QPointF(s->width(), s->height()));
                                return std::abs(p0.x()) <= 0.5 && std::abs(p0.y()) <= 0.5
                                        && std::abs(p1.x() - win->width()) <= 1.0
                                        && std::abs(p1.y() - win->height()) <= 1.0;
                            };
                            if (!hasOverlay && wlCount == 1 && coversScreen(surfs[0])) {
                                const bool renderBg = isPropTrue(appLayer, "renderBackground")
                                        || isPropTrue(appWin, "renderBackground");
                                QQuickItem *underlay = appLayer->property("underlayItem").value<QQuickItem *>();
                                QQuickItem *appBg = nullptr;
                                bool bgAnim = false;
                                if (renderBg && underlay) {
                                    for (auto *ch : underlay->childItems()) {
                                        if (ch && ch->isVisible() && ch->width() > 0 && ch->height() > 0) {
                                            if (isPropTrue(ch, "animating") || isPropTrue(ch, "overrideAnimating")
                                                    || isPropTrue(ch, "delayReload")
                                                    || ch->property("replacedItem").value<QObject *>() != nullptr)
                                                bgAnim = true;
                                            if (QObject *bgIt = ch->property("item").value<QObject *>()) {
                                                if (bgIt->property("opacity").toReal() < 0.99) bgAnim = true;
                                            } else {
                                                bgAnim = true;
                                            }
                                            appBg = ch;
                                            break;
                                        }
                                    }
                                    if (wallpaper) {
                                        if (QObject *appWp = wallpaper->property("applicationWallpaperItem").value<QObject *>()) {
                                            if (appWp->property("opacity").toReal() < 0.99) bgAnim = true;
                                        }
                                    }
                                }
                                if (!bgAnim && (!renderBg || appBg)) {
                                    eligible = true;
                                    wantRenderBg = renderBg;
                                    bgGrabTarget = appBg;
                                    botItem = surfs[0];
                                    uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(appWin)) * 11400714819323198485ULL;
                                    key ^= orientEpoch.load(std::memory_order_relaxed) * 0x517cc1b727220a95ULL;
                                    if (renderBg) key ^= 0x9e3779b97f4a7c15ULL;
                                    if (!curAmbSig.isEmpty()) {
                                        uint64_t h = 1469598103934665603ULL;
                                        for (char c : curAmbSig) h = (h ^ uint8_t(c)) * 1099511628211ULL;
                                        key ^= h;
                                    }
                                    if (key == 0) key = 1;
                                    bgKey = key;
                                }
                            } else if (!hasOverlay && wlCount == 2 && coversScreen(surfs[0]) && coversScreen(surfs[1])) {
                                // Stacked dual-surface fullscreen app (e.g. Sailfish Browser: opaque WebView
                                // bottom + transparent Chrome toolbar overlay top). Composite directly on
                                // Android GLES 3, bypassing Lipstick PanVK upload + draw + readback.
                                const qint64 pid0 = surfs[0]->property("processId").toLongLong();
                                const qint64 pid1 = surfs[1]->property("processId").toLongLong();
                                if (pid0 == pid1) {
                                    eligible = true;
                                    twoLayer = true;
                                    wantRenderBg = true;
                                    botItem = surfs[0];
                                    topItem = surfs[1];
                                    bgGrabTarget = surfs[1];
                                    uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfs[0])) * 11400714819323198485ULL
                                            ^ static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfs[1])) * 0xbf58476d1ce4e5b9ULL
                                            ^ (orientEpoch.load(std::memory_order_relaxed) * 0x517cc1b727220a95ULL)
                                            ^ 0x243f6a8885a308d3ULL;
                                    if (key == 0) key = 2;
                                    bgKey = key;
                                }
                            }
                        }
                    }
                }
            }
        }
        static int lastDirectMode = -1;
        const int curMode = eligible ? (twoLayer ? 2 : 1) : 0;
        if (curMode != lastDirectMode) {
            lastDirectMode = curMode;
            fprintf(stderr, "SFOS_DIRECT_MODE=%s\n", curMode == 2 ? "2layer" : (curMode == 1 ? "1layer" : "off"));
        }
        if (api.beginFrameEx) {
            api.beginFrameEx(eligible ? 1 : 0, bgKey, fbW, fbH, fpsUpdate, twoLayer ? 1 : 0, botItem, topItem);
        } else {
            api.beginFrame(eligible ? 1 : 0, bgKey, fbW, fbH, fpsUpdate);
        }
        if (eligible && bgKey != 0 && bgKey != grabbedBgKey.load(std::memory_order_acquire)) {
            if (api.isBgCaptured && api.isBgCaptured(bgKey)) {
                grabbedBgKey.store(bgKey, std::memory_order_release);
                pendingGrabKey.store(0, std::memory_order_release);
            } else if (!wantRenderBg) {
                if (api.setBgSolid) {
                    api.setBgSolid(bgKey, 0xFF000000u, fbW, fbH);
                    grabbedBgKey.store(bgKey, std::memory_order_release);
                    pendingGrabKey.store(0, std::memory_order_release);
                }
            } else if (bgGrabTarget && bgKey != pendingGrabKey.load(std::memory_order_acquire)) {
                pendingGrabKey.store(bgKey, std::memory_order_release);
                QCoreApplication::postEvent(this, new BgGrabEvent(bgKey, bgGrabTarget, fbW, fbH, twoLayer));
            }
        }
    }

    void onAmbienceInvalidated(bool startGuard) {
        if (startGuard) ambienceGuardUntilNs.store(monoNs() + 1300000000LL, std::memory_order_relaxed);
        else ambienceGuardUntilNs.store(0, std::memory_order_relaxed);
        grabbedBgKey.store(0, std::memory_order_release);
        pendingGrabKey.store(0, std::memory_order_release);
        auto &api = directApi();
        api.resolve();
        if (api.forceDisable) api.forceDisable();
        win->update();
    }

    bool event(QEvent *ev) override {
        if (ev->type() == BindAmbienceEvent::EventType) {
            auto *be = static_cast<BindAmbienceEvent *>(ev);
            if (QObject *wp = be->wallpaper.data()) {
                auto hook = [this](QObject *src, const char *sig, bool guard) {
                    if (src && src->metaObject()->indexOfSignal(QMetaObject::normalizedSignature(sig + 1)) >= 0) {
                        connect(src, sig, this, guard ? SLOT(onAmbienceChanging()) : SLOT(onAmbienceDone()));
                    }
                };
                hook(wp, SIGNAL(transitionComplete()), false);
                hook(wp, SIGNAL(applicationWallpaperItemChanged()), true);
                if (QObject *amb = wp->property("ambience").value<QObject *>()) {
                    hook(amb, SIGNAL(urlChanged()), true);
                    hook(amb, SIGNAL(applicationWallpaperUrlChanged()), true);
                    hook(amb, SIGNAL(wallpaperUrlChanged()), true);
                    hook(amb, SIGNAL(highlightColorChanged()), true);
                }
            }
            return true;
        }
        if (ev->type() == BgGrabEvent::EventType) {
            auto *ge = static_cast<BgGrabEvent *>(ev);
            if (ge->key != pendingGrabKey.load(std::memory_order_acquire) || !ge->item || !ge->item->isVisible()) {
                if (ge->key == pendingGrabKey.load(std::memory_order_acquire))
                    pendingGrabKey.store(0, std::memory_order_release);
                return true;
            }
            auto res = ge->item->grabToImage(QSize(ge->w, ge->h));
            if (!res) {
                pendingGrabKey.store(0, std::memory_order_release);
                return true;
            }
            const uint64_t key = ge->key;
            const int w = ge->w, h = ge->h;
            const bool bgra = ge->bgraPremul;
            connect(res.data(), &QQuickItemGrabResult::ready, this, [this, res, key, w, h, bgra]() {
                QImage img = res->image();
                if (!img.isNull()) {
                    if (img.width() != w || img.height() != h)
                        img = img.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
                    img = img.convertToFormat(bgra ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGBA8888);
                    auto &api = directApi();
                    api.resolve();
                    if (api.setBgRgba && img.bytesPerLine() == w * 4) {
                        api.setBgRgba(key, img.constBits(), w, h);
                        grabbedBgKey.store(key, std::memory_order_release);
                    }
                }
                if (pendingGrabKey.load(std::memory_order_acquire) == key)
                    pendingGrabKey.store(0, std::memory_order_release);
            });
            return true;
        }
        return QObject::event(ev);
    }

private slots:
    void onAmbienceChanging() { onAmbienceInvalidated(true); }
    void onAmbienceDone() { onAmbienceInvalidated(false); }

public:
    DirectScanoutController(QQuickWindow *window, FramerateOverlay *overlay)
        : QObject(window), win(window), fps(overlay) {
        win->installEventFilter(this);
        if (auto *iface = QGuiApplication::platformNativeInterface()) {
            void *dpy = iface->nativeResourceForIntegration("wl_display");
            void *surf = iface->nativeResourceForWindow("surface", win);
            auto &api = directApi();
            api.resolve();
            if (api.setWaylandSurface && dpy && surf) api.setWaylandSurface(dpy, surf);
        }
        connect(win, &QQuickWindow::beforeSynchronizing, this, [this] { onBeforeSync(); }, Qt::DirectConnection);
    }

    void onOrientationChanged() {
        orientEpoch.fetch_add(1, std::memory_order_relaxed);
        grabbedBgKey.store(0, std::memory_order_release);
        pendingGrabKey.store(0, std::memory_order_release);
        auto &api = directApi();
        api.resolve();
        if (api.forceDisable) api.forceDisable();
        win->update();
    }

    bool eventFilter(QObject *obj, QEvent *ev) override {
        if (obj == win && (ev->type() == QEvent::TouchBegin || ev->type() == QEvent::TouchUpdate
                           || ev->type() == QEvent::MouseButtonPress)) {
            const int w = win->width();
            const int h = win->height();
            bool nearEdge = false;
            if (ev->type() == QEvent::MouseButtonPress) {
                const auto p = static_cast<QMouseEvent *>(ev)->pos();
                nearEdge = (p.x() < 28 || p.x() > w - 28 || p.y() < 28 || p.y() > h - 36);
            } else {
                const auto *te = static_cast<QTouchEvent *>(ev);
                for (const auto &pt : te->touchPoints()) {
                    const auto p = pt.pos();
                    if (p.x() < 28 || p.x() > w - 28 || p.y() < 28 || p.y() > h - 36) {
                        nearEdge = true;
                        break;
                    }
                }
            }
            if (nearEdge) {
                edgeGuardUntilNs.store(monoNs() + 500000000LL, std::memory_order_relaxed);
                auto &api = directApi();
                api.resolve();
                if (api.forceDisable) api.forceDisable();
                win->update();
            }
        }
        return false;
    }
};

static void reportBusy(QQuickItem *item) {
    if (!item || !item->isVisible()) return;
    if (QByteArray(item->metaObject()->className()).contains("BusyIndicator")) {
        QByteArray path;
        for (auto *it = item; it; it = it->parentItem()) {
            path += it->metaObject()->className();
            path += '/';
        }
        fprintf(stderr, "SFOS_BUSY=%s\n", path.constData());
    }
    for (auto *child : item->childItems()) reportBusy(child);
}

struct PathMap {
    QString root, argShare, parentProc;
    QString map(const QString &file) const {
        const auto path = QDir::cleanPath(file);
        if (path == "/usr/bin/invoker") return root + "/bin/invoker";
        if (path.startsWith("/usr/bin/")) {
            const QString name = path.mid(9);
            if (!name.isEmpty() && !name.contains('/')) {
                const QString cand = root + "/bin/" + name;
                if (QFileInfo::exists(cand)) return cand;
            }
        }
        if (path == "/usr/libexec/ambience-wallpaper-tool") return root + "/ambience-wallpaper-tool";
        if (path.startsWith("/usr/libexec/")) return root + path;
        if (path.startsWith("/usr/local/bin/")) {
            const QString cand = root + "/usr/libexec/" + path.mid(15);
            if (!path.mid(15).contains('/') && QFileInfo::exists(cand)) return cand;
        }
        if (path.startsWith("/usr/share/") || path.startsWith("/usr/lib64/qt5/")
                || path.startsWith("/usr/lib64/maliit/") || path.startsWith("/usr/lib64/nemo-transferengine/")
                || path == "/opt" || path.startsWith("/opt/"))
            return root + path;
        if (path == "/etc/os-release" || path == "/etc/hw-release" || path == "/etc/machine-id"
                || path == "/etc/unique-id" || path == "/etc/signond.conf" || path == "/etc/locale.conf"
                || path == "/var/lib/dbus/machine-id" || path.startsWith("/etc/ssu/")
                || path.startsWith("/etc/zypp/") || path.startsWith("/etc/dbus-1/")
                || path.startsWith("/etc/location/") || path.startsWith("/var/cache/ssu/"))
            return root + path;
        if (!argShare.isEmpty() && path.startsWith(argShare))
            return root + "/usr/share/" + path.mid(argShare.size());
        return {};
    }
};

// QDirIterator calls setFileName with the original path again, including on recursive descent.
class ResourceDirectory : public QFSFileEngine {
    PathMap paths;
    bool supervisorProc = false;
    class Entries : public QAbstractFileEngineIterator {
        QDirIterator files;
    public:
        Entries(const QString &path, QDir::Filters filters, const QStringList &names)
            : QAbstractFileEngineIterator(filters, names), files(path, names, filters) {}
        bool hasNext() const override { return files.hasNext(); }
        QString next() override { return files.next(); }
        QString currentFileName() const override { return files.fileName(); }
        QFileInfo currentFileInfo() const override { return files.fileInfo(); }
    };
public:
    ResourceDirectory(const QString &path, const PathMap &map, bool supervisor = false)
        : QFSFileEngine(path), paths(map), supervisorProc(supervisor) {}
    void setFileName(const QString &file) override {
        const auto clean = QDir::cleanPath(file);
        supervisorProc = !paths.parentProc.isEmpty() && clean == paths.parentProc;
        const auto mapped = supervisorProc ? clean : paths.map(clean);
        QFSFileEngine::setFileName(mapped.isEmpty() ? clean : mapped);
    }
    QString owner(FileOwner own) const override {
        if (supervisorProc)
            return own == OwnerUser ? QStringLiteral("root") : QStringLiteral("privileged");
        return QFSFileEngine::owner(own);
    }
    Iterator *beginEntryList(QDir::Filters filters, const QStringList &names) override {
        return new Entries(fileName(AbsoluteName), filters, names);
    }
};

// The Android data partition isn't in Sailfish's partition model. Match VideoClip's start threshold and reserve.
class CameraStorage : public QObject {
    Q_OBJECT
public:
    Q_INVOKABLE double available() const {
        struct statvfs fs;
        if (statvfs(QFile::encodeName(QDir::homePath()).constData(), &fs)) return 0;
        const double bytes = double(fs.f_bavail) * fs.f_frsize;
        return bytes < (32 << 20) ? 0 : bytes - (16 << 20);
    }
};

// Hand-written Qt 5.6.3 QMetaObject for QDesktopServices::setUrlHandler so Qt.openUrlExternally()
// routes links from any Sailfish app directly to sailfish-browser via org.sailfishos.NativeQuick.
class ExternalUrlHandler final : public QObject {
public:
    explicit ExternalUrlHandler(QObject *parent = nullptr) : QObject(parent) {}
    static const QMetaObject staticMetaObject;
    const QMetaObject *metaObject() const override { return &staticMetaObject; }
    void *qt_metacast(const char *_clname) override {
        if (!_clname) return nullptr;
        if (std::strcmp(_clname, "ExternalUrlHandler") == 0) return static_cast<void *>(this);
        return QObject::qt_metacast(_clname);
    }
    int qt_metacall(QMetaObject::Call _c, int _id, void **_a) override {
        _id = QObject::qt_metacall(_c, _id, _a);
        if (_id < 0) return _id;
        if (_c == QMetaObject::InvokeMetaMethod) {
            if (_id == 0) openUrl(*reinterpret_cast<const QUrl *>(_a[1]));
            _id -= 1;
        }
        return _id;
    }
    static void qt_static_metacall(QObject *_o, QMetaObject::Call _c, int _id, void **_a) {
        if (_c == QMetaObject::InvokeMetaMethod && _id == 0)
            static_cast<ExternalUrlHandler *>(_o)->openUrl(*reinterpret_cast<const QUrl *>(_a[1]));
    }
    void openUrl(const QUrl &url) {
        const QString s = url.toString().trimmed();
        if (s.isEmpty()) return;
        auto bus = QDBusConnection::sessionBus();
        if (!bus.isConnected()) return;
        auto call = QDBusMessage::createMethodCall(
            QStringLiteral("org.sailfishos.NativeQuick"),
            QStringLiteral("/apps"),
            QStringLiteral("org.sailfishos.NativeQuick"),
            QStringLiteral("OpenUrl"));
        call << s;
        bus.asyncCall(call, 5000);
        fprintf(stderr, "SFOS_OPEN_URL=%s\n", qPrintable(s));
    }
};

struct qt_meta_stringdata_ExternalUrlHandler_t {
    QByteArrayData data[4];
    char stringdata0[32];
};
#define SFOS_URL_MOC_LIT(idx, ofs, len) \
    Q_STATIC_BYTE_ARRAY_DATA_HEADER_INITIALIZER_WITH_OFFSET(len, \
    qptrdiff(offsetof(qt_meta_stringdata_ExternalUrlHandler_t, stringdata0) + ofs - idx * sizeof(QByteArrayData)))
static const qt_meta_stringdata_ExternalUrlHandler_t qt_meta_stringdata_ExternalUrlHandler = {
    {
        SFOS_URL_MOC_LIT(0, 0, 18), // "ExternalUrlHandler"
        SFOS_URL_MOC_LIT(1, 19, 7), // "openUrl"
        SFOS_URL_MOC_LIT(2, 27, 0), // ""
        SFOS_URL_MOC_LIT(3, 28, 3)  // "url"
    },
    "ExternalUrlHandler\0openUrl\0\0url"
};
#undef SFOS_URL_MOC_LIT
static const uint qt_meta_data_ExternalUrlHandler[] = {
    7, 0, 0, 0, 1, 14, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 19, 2, 0x0a,
    QMetaType::Void, QMetaType::QUrl, 3,
    0
};
const QMetaObject ExternalUrlHandler::staticMetaObject = {
    { &QObject::staticMetaObject, qt_meta_stringdata_ExternalUrlHandler.data,
      qt_meta_data_ExternalUrlHandler, ExternalUrlHandler::qt_static_metacall, nullptr, nullptr }
};

static int connectUnixSocket(const QByteArray &path) {
    if (path.isEmpty() || size_t(path.size()) >= sizeof(sockaddr_un::sun_path)) return -1;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.constData(), size_t(path.size()) + 1);
    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr),
                  socklen_t(sizeof(addr.sun_family) + path.size() + 1)) != 0) {
        ::close(fd);
        return -1;
    }
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

class OrientationBridge final : public QObject {
    Q_OBJECT
    QQuickWindow *win;
    std::function<void()> onRotated;
    QByteArray sockPath;
    int fd = -1;
    QSocketNotifier *notifier = nullptr;
    int retries = 0;
    bool hasState = false;
    bool autoRotate = false;
    Qt::ScreenOrientation lastOrient = Qt::PortraitOrientation;

    void closeSocket() {
        if (notifier) {
            notifier->setEnabled(false);
            notifier->deleteLater();
            notifier = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    void applyOrientation() {
        if (!win || !hasState) return;
        const Qt::ScreenOrientation target = autoRotate ? lastOrient : Qt::PortraitOrientation;
        const int curSensor = win->property("sensorOrientation").toInt();
        bool updatedSensor = false;
        if (curSensor != int(target)) {
            // Update LipstickCompositor::m_sensorOrientation (+184 in liblipstick-qt5.so.0) after verifying
            // the live slot matches Q_PROPERTY(sensorOrientation) so updateWindows() never snaps back.
            int *slot = reinterpret_cast<int *>(reinterpret_cast<char *>(win) + 184);
            if (*slot == curSensor) {
                *slot = int(target);
                updatedSensor = true;
                QMetaObject::invokeMethod(win, "sensorOrientationChanged", Qt::DirectConnection);
            }
        }
        const QString lock = win->property("orientationLock").toString();
        const bool dynamic = lock.isEmpty() || lock == QStringLiteral("dynamic");
        bool changedScreen = false;
        if (dynamic && win->property("screenOrientation").toInt() != int(target)) {
            win->setProperty("screenOrientation", QVariant::fromValue(target));
            changedScreen = true;
        }
        if (updatedSensor || changedScreen) {
            if (onRotated) onRotated();
            fprintf(stderr, "SFOS_ORIENTATION=applied orient=%d auto=%d sensor=%d\n",
                    int(target), int(autoRotate), int(updatedSensor));
        }
    }

private slots:
    void tryConnect() {
        if (fd >= 0 || sockPath.isEmpty()) return;
        fd = connectUnixSocket(sockPath);
        if (fd < 0) {
            if (retries++ < 30) QTimer::singleShot(200, this, SLOT(tryConnect()));
            return;
        }
        retries = 0;
        notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
        connect(notifier, &QSocketNotifier::activated, this, &OrientationBridge::onReadable);
        fprintf(stderr, "SFOS_ORIENTATION=connected\n");
    }

    void onReadable() {
        if (fd < 0) return;
        uint8_t buf[64];
        bool updated = false;
        for (;;) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n > 0) {
                const uint8_t b = buf[n - 1];
                const bool ar = (b & 0x80u) != 0;
                const int raw = int(b & 0x0Fu);
                Qt::ScreenOrientation ori = Qt::PortraitOrientation;
                if (raw == int(Qt::PortraitOrientation) || raw == int(Qt::LandscapeOrientation)
                        || raw == int(Qt::InvertedPortraitOrientation) || raw == int(Qt::InvertedLandscapeOrientation)) {
                    ori = static_cast<Qt::ScreenOrientation>(raw);
                }
                autoRotate = ar;
                lastOrient = ori;
                hasState = true;
                updated = true;
            } else if (n == 0) {
                closeSocket();
                QTimer::singleShot(500, this, SLOT(tryConnect()));
                break;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                closeSocket();
                QTimer::singleShot(500, this, SLOT(tryConnect()));
                break;
            }
        }
        if (updated) applyOrientation();
    }

    void onLockChanged() {
        applyOrientation();
    }

public:
    OrientationBridge(QQuickWindow *window, std::function<void()> rotatedCb, const QByteArray &path)
        : QObject(window), win(window), onRotated(std::move(rotatedCb)), sockPath(path) {
        if (win && win->metaObject()->indexOfSignal("orientationLockChanged()") >= 0) {
            QObject::connect(win, SIGNAL(orientationLockChanged()), this, SLOT(onLockChanged()));
        }
        tryConnect();
    }

    ~OrientationBridge() override { closeSocket(); }
};

class ClipboardBridge final : public QObject {
    Q_OBJECT
    static constexpr uint32_t kMaxClipBytes = 512u * 1024u;
    QByteArray sockPath;
    int fd = -1;
    QSocketNotifier *notifier = nullptr;
    int retries = 0;
    QByteArray rxBuf;
    QString lastText;
    bool suppressLocal = false;

    void closeSocket() {
        if (notifier) {
            notifier->setEnabled(false);
            notifier->deleteLater();
            notifier = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        rxBuf.clear();
    }

    bool writeAll(const char *data, size_t len) {
        if (fd < 0) return false;
        size_t sent = 0;
        while (sent < len) {
            const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += size_t(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return false;
            } else {
                closeSocket();
                QTimer::singleShot(500, this, SLOT(tryConnect()));
                return false;
            }
        }
        return true;
    }

private slots:
    void tryConnect() {
        if (fd >= 0 || sockPath.isEmpty()) return;
        fd = connectUnixSocket(sockPath);
        if (fd < 0) {
            if (retries++ < 30) QTimer::singleShot(200, this, SLOT(tryConnect()));
            return;
        }
        retries = 0;
        notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
        connect(notifier, &QSocketNotifier::activated, this, &ClipboardBridge::onReadable);
        fprintf(stderr, "SFOS_CLIPBOARD=connected\n");
    }

    void onReadable() {
        if (fd < 0) return;
        char buf[8192];
        for (;;) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n > 0) {
                rxBuf.append(buf, int(n));
                if (uint32_t(rxBuf.size()) > kMaxClipBytes + 16u) {
                    closeSocket();
                    QTimer::singleShot(500, this, SLOT(tryConnect()));
                    return;
                }
            } else if (n == 0) {
                closeSocket();
                QTimer::singleShot(500, this, SLOT(tryConnect()));
                return;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                closeSocket();
                QTimer::singleShot(500, this, SLOT(tryConnect()));
                return;
            }
        }
        while (rxBuf.size() >= 4) {
            uint32_t beLen = 0;
            std::memcpy(&beLen, rxBuf.constData(), 4);
            const uint32_t len = ntohl(beLen);
            if (len == 0 || len > kMaxClipBytes) {
                closeSocket();
                QTimer::singleShot(500, this, SLOT(tryConnect()));
                return;
            }
            if (uint32_t(rxBuf.size()) < 4u + len) break;
            const QString text = QString::fromUtf8(rxBuf.constData() + 4, int(len));
            rxBuf.remove(0, int(4u + len));
            if (!text.isEmpty() && text != lastText) {
                lastText = text;
                if (auto *cb = QGuiApplication::clipboard()) {
                    suppressLocal = true;
                    cb->setText(text, QClipboard::Clipboard);
                    suppressLocal = false;
                    fprintf(stderr, "SFOS_CLIP_SYNC=android_to_sfos bytes=%u\n", len);
                }
            }
        }
    }

    void onLocalClipboardChanged() {
        if (suppressLocal || fd < 0) return;
        auto *cb = QGuiApplication::clipboard();
        if (!cb) return;
        QString text = cb->text(QClipboard::Clipboard);
        if (text.isEmpty()) {
            if (const QMimeData *md = cb->mimeData(QClipboard::Clipboard)) {
                for (const char *mime : {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"}) {
                    const QByteArray raw = md->data(QLatin1String(mime));
                    if (!raw.isEmpty()) {
                        text = QString::fromUtf8(raw);
                        break;
                    }
                }
            }
        }
        if (text.isEmpty() || text == lastText) return;
        const QByteArray utf8 = text.toUtf8();
        if (utf8.isEmpty() || uint32_t(utf8.size()) > kMaxClipBytes) return;
        lastText = text;
        const uint32_t beLen = htonl(uint32_t(utf8.size()));
        QByteArray frame;
        frame.reserve(4 + utf8.size());
        frame.append(reinterpret_cast<const char *>(&beLen), 4);
        frame.append(utf8);
        if (writeAll(frame.constData(), size_t(frame.size()))) {
            fprintf(stderr, "SFOS_CLIP_SYNC=sfos_to_android bytes=%d\n", utf8.size());
        }
    }

public:
    ClipboardBridge(QObject *parent, const QByteArray &path) : QObject(parent), sockPath(path) {
        if (auto *cb = QGuiApplication::clipboard()) {
            connect(cb, &QClipboard::dataChanged, this, &ClipboardBridge::onLocalClipboardChanged);
        }
        tryConnect();
    }

    ~ClipboardBridge() override { closeSocket(); }
};

// Configure Qt 5.6's per-thread QUnifiedTimer for high-refresh (120/144 Hz) animations.
// With QSG_FIXED_ANIMATION_STEP=1, QSGAnimationDriver stays in real wall-clock TimerMode on BOTH
// the GUI thread and QSGRenderThread; QUnifiedTimer defaults to 16 ms (62.5 FPS) unless unlocked
// once per thread (calling setTimingInterval repeatedly would restart QAnimationDriver every frame).
static int sfosAnimIntervalMs() {
    const int envRefresh = qgetenv("SFOS_REFRESH_MHZ").toInt();
    const int refreshMhz = envRefresh >= 60000 ? qMin(envRefresh, 144000) : 120000;
    return qBound(4, (1000000 / refreshMhz) - 2, 14);
}

static void configureThreadAnimTimer(bool create) {
    if (auto *ut = QUnifiedTimer::instance(create)) {
        static thread_local int appliedMs = -1;
        const int targetMs = sfosAnimIntervalMs();
        if (appliedMs != targetMs) {
            ut->setTimingInterval(targetMs);
            appliedMs = targetMs;
        }
        ut->setConsistentTiming(false);
    }
}

// The platform supplies read-only desktop resources under the app's private session root.
class Resources final : public QObject, public QAbstractFileEngineHandler {
    const PathMap paths;
    const QString root;
    PictureIndex index;
    bool browser = false;
    bool compositorMode = false;
public:
    explicit Resources(const PathMap &map) : paths(map), root(map.root) {
        // Request higher scheduling priority (best-effort) to favor big cores on big.LITTLE SoCs.
        setpriority(PRIO_PROCESS, 0, -4);
        configureThreadAnimTimer(true);
        if (qgetenv("WAYLAND_DISPLAY") != "sfos-desktop") {
            compositorMode = true;
            qApp->installEventFilter(this);
            QTimer::singleShot(2000, this, [] {
                auto home = QDir::home();
                fprintf(stderr, "SFOS_BOOT_STATE modern=%d legacy=%d marker=%d\n",
                    home.exists(".config/jolla-startupwizard-usersession-done"),
                    home.exists(".jolla-startupwizard-usersession-done"), QDir::current().exists("init-done"));
                for (auto *w : QGuiApplication::allWindows()) {
                    if (!w->isVisible()) continue;
                    fprintf(stderr, "SFOS_WINDOW %s initialized=%d ready=%d\n", w->metaObject()->className(),
                        w->property("systemInitComplete").toInt(), w->property("completed").toInt());
                    if (auto *quick = qobject_cast<QQuickWindow *>(w)) reportBusy(quick->contentItem());
                }
            });
            return;
        }
        // Match the host's touch slop in application coordinates, without changing Lipstick's unlock gestures.
        const int distance = qgetenv("SFOS_DRAG_DISTANCE").toInt();
        if (distance > 0 && distance < 90) {
            auto *hints = QGuiApplication::styleHints();
            fprintf(stderr, "SFOS_DRAG_DISTANCE=%d native=%d\n", distance, hints->startDragDistance());
            hints->setStartDragDistance(distance);
        }
        // Load fallback catalogs from their real path so qtTrId does not show untranslated keys.
        const auto app = QFileInfo(QCoreApplication::arguments().first()).fileName();
        browser = app == "sailfish-browser";
        // QtWayland's generic plugin has no QPlatformServices::openUrl(); handle external URLs via supervisor D-Bus.
        auto *urlHandler = new ExternalUrlHandler(this);
        if (!browser) {
            QDesktopServices::setUrlHandler(QStringLiteral("http"), urlHandler, "openUrl");
            QDesktopServices::setUrlHandler(QStringLiteral("https"), urlHandler, "openUrl");
        }
        QDesktopServices::setUrlHandler(QStringLiteral("mailto"), urlHandler, "openUrl");
        QDesktopServices::setUrlHandler(QStringLiteral("tel"), urlHandler, "openUrl");
        QDesktopServices::setUrlHandler(QStringLiteral("file"), urlHandler, "openUrl");
        if (app == "jolla-gallery") {
            auto *ifc = QDBusConnection::sessionBus().interface();
            if ((!ifc || !ifc->isServiceRegistered("org.freedesktop.Tracker3.Miner.Files")) && !index.start())
                fprintf(stderr, "SFOS_PICTURES=unavailable\n");
        }
        if (app == "jolla-camera") qmlRegisterType<CameraStorage>("Sailfish.Native", 1, 0, "CameraStorage");
        auto installQm = [this](const QString &path) {
            if (!QFileInfo(path).isFile()) return;
            auto *translator = new QTranslator(this);
            if (translator->load(path)) QCoreApplication::installTranslator(translator);
            else delete translator;
        };
        const QString langEnv = QString::fromUtf8(qgetenv("LANGUAGE"));
        const QString langPrimary = langEnv.section(':', 0, 0).section('.', 0, 0);
        auto translate = [&](const QString &dirPath, const QString &catalog) {
            const QString base = dirPath + "/" + catalog;
            // Qt checks translators in reverse install order: English fallback first, user locale on top.
            installQm(base + "_eng_en.qm");
            installQm(base + "-eng_en.qm");
            installQm(base + "-en_US.qm");
            installQm(base + "-en_GB.qm");
            if (!langPrimary.isEmpty() && !langPrimary.startsWith("en")) {
                installQm(base + "-" + langPrimary + ".qm");
                installQm(base + "_" + langPrimary + ".qm");
                const QString langShort = langPrimary.section('_', 0, 0);
                if (langShort != langPrimary) {
                    installQm(base + "-" + langShort + ".qm");
                    installQm(base + "_" + langShort + ".qm");
                }
            }
        };
        const QString shortName = app.section('-', -1);
        QStringList catalogs;
        if (app == "voicecall-ui") catalogs << "voicecall";
        if (app == "jolla-messages") catalogs << "sailfish_messages";
        catalogs << app << shortName << ("sailfish_" + shortName) << ("sailfish-" + shortName)
                 << ("jolla-" + shortName) << ("sailfish_components_" + shortName + "_qt5");
        catalogs.removeDuplicates();
        for (const auto &cat : catalogs) translate(root + "/usr/share/translations", cat);
        const QString appTrDir = root + "/usr/share/" + app + "/translations";
        if (QDir(appTrDir).exists()) {
            installQm(appTrDir + "/" + app + ".qm");
            translate(appTrDir, app);
        }
        QQuickWindow::setDefaultAlphaBuffer(true);
        qApp->installEventFilter(this);
        fprintf(stderr, "SFOS_RESOURCES entries=%d themeDirs=%d\n",
            QDir("/usr/share/jolla-settings/entries").entryList({"*.json"}, QDir::Files).size(),
            QDir("/usr/share/themes/sailfish-default/silica").entryList({"z*"}, QDir::Dirs).size());
        QTimer::singleShot(1800, this, [] {
            for (auto *w : QGuiApplication::topLevelWindows())
                fprintf(stderr, "SFOS_CLIENT_WINDOW %dx%d exposed=%d visible=%d\n", w->width(), w->height(), w->isExposed(), w->isVisible());
        });
    }
    bool eventFilter(QObject *obj, QEvent *event) override {
        if (event->type() != QEvent::Show) return false;
        auto *window = qobject_cast<QQuickWindow *>(obj);
        if (!window || window->property("sfosFlushing").toBool()) return false;
        if (compositorMode) {
            auto *comp = dynamic_cast<QWaylandCompositor *>(window);
            if (!comp) return false;
            window->setProperty("sfosFlushing", true);
            const int envRefresh = qgetenv("SFOS_REFRESH_MHZ").toInt();
            const int refreshMhz = envRefresh >= 60000 ? qMin(envRefresh, 144000) : 120000;
            if (auto *out = comp->primaryOutput()) {
                const auto cur = out->mode();
                if (cur.size.isValid() && cur.refreshRate != refreshMhz)
                    out->setMode({cur.size, refreshMhz});
            }
            // Release client wl_surface_frame callbacks as soon as Lipstick enters scene sync
            // (not after beforeRendering) so Sailfish GPU apps pipeline Frame N+1 in parallel with
            // Lipstick's Direct Scanout handoff & Android display instead of serial ping-ponging.
            // QueuedConnection guarantees wl_display calls always execute on Lipstick's GUI/Wayland thread.
            connect(window, &QQuickWindow::beforeSynchronizing, window, [comp] {
                comp->frameStarted();
                comp->sendFrameCallbacks(comp->surfaces());
                if (auto *dpy = comp->waylandDisplay()) wl_display_flush_clients(dpy);
            }, Qt::QueuedConnection);
            auto *fpsOverlay = new FramerateOverlay(window, true);
            auto *directCtrl = new DirectScanoutController(window, fpsOverlay);
            if (const QByteArray orientPath = qgetenv("SFOS_ORIENT_BRIDGE"); !orientPath.isEmpty()) {
                new OrientationBridge(window, [directCtrl] { directCtrl->onOrientationChanged(); }, orientPath);
            }
            if (const QByteArray clipPath = qgetenv("SFOS_CLIP_BRIDGE"); !clipPath.isEmpty()) {
                new ClipboardBridge(window, clipPath);
            }
            // QSGAnimationDriver sets consistentTiming=true when QSG_FIXED_ANIMATION_STEP=1 on BOTH
            // the GUI thread and QSGRenderThread (and whenever a new window/render thread starts).
            // Unlock timingInterval once per thread and keep real wall-clock timing on both threads.
            auto enforceWallClock = [window] {
                configureThreadAnimTimer(false);
                QTimer::singleShot(0, window, [] { configureThreadAnimTimer(false); });
                connect(window, &QQuickWindow::afterAnimating, window, [] {
                    configureThreadAnimTimer(false);
                }, Qt::DirectConnection);
                connect(window, &QQuickWindow::sceneGraphInitialized, window, [] {
                    configureThreadAnimTimer(true);
                }, Qt::DirectConnection);
                connect(window, &QQuickWindow::beforeSynchronizing, window, [] {
                    configureThreadAnimTimer(false);
                }, Qt::DirectConnection);
            };
            enforceWallClock();
            fprintf(stderr, "SFOS_COMPOSITOR_PIPELINE=threaded-120 refresh=%d anim_ms=%d\n", refreshMhz, sfosAnimIntervalMs());
            return false;
        }
        auto *iface = QGuiApplication::platformNativeInterface();
        auto *display = static_cast<wl_display *>(iface->nativeResourceForIntegration("wl_display"));
        if (!display) return false;
        window->setProperty("sfosFlushing", true);
        // Sailfish Silica apps render transparent over Lipstick's Ambience ApplicationBackground/CoverBackground.
        if (browser || window->color() == QColor(Qt::white)) window->setColor(Qt::transparent);
        new FramerateOverlay(window, false);
        configureThreadAnimTimer(false);
        QTimer::singleShot(0, window, [] { configureThreadAnimTimer(false); });
        connect(window, &QQuickWindow::afterAnimating, window, [] {
            configureThreadAnimTimer(false);
        }, Qt::DirectConnection);
        connect(window, &QQuickWindow::sceneGraphInitialized, window, [] {
            configureThreadAnimTimer(true);
        }, Qt::DirectConnection);
        connect(window, &QQuickWindow::beforeSynchronizing, window, [] {
            configureThreadAnimTimer(false);
        }, Qt::DirectConnection);
        connect(window, &QQuickWindow::frameSwapped, window, [display] {
            int n = wl_display_flush(display);
            static int reports = 0;
            if (reports++ < 3) fprintf(stderr, "SFOS_CLIENT_FLUSH=%d\n", n);
        }, Qt::DirectConnection);
        return false;
    }
    QAbstractFileEngine *create(const QString &file) const override {
        if (!file.startsWith('/')) return nullptr;
        const auto clean = QDir::cleanPath(file);
        if (!paths.parentProc.isEmpty() && clean == paths.parentProc)
            return new ResourceDirectory(clean, paths, true);
        const auto mapped = paths.map(clean);
        return mapped.isEmpty() ? nullptr : new ResourceDirectory(mapped, paths, false);
    }
};

class AssetPlugin final : public QGenericPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QGenericPluginFactoryInterface_iid FILE "assets.json")
public:
    QObject *create(const QString &name, const QString &) override {
        if (name != "sfosdata") return nullptr;
        if (qEnvironmentVariableIsSet("SFOS_RESOLVER") && !configureNetwork())
            qWarning("Android DNS or certificate store unavailable");
        PathMap map;
        map.root = QDir::currentPath();
        // libsailfishapp resolves ../share/<app> relative to argv[0] (<work>/<app>).
        if (!QCoreApplication::arguments().isEmpty()) {
            const QFileInfo argFi(QCoreApplication::arguments().first());
            map.argShare = QDir::cleanPath(argFi.absolutePath() + "/../share") + '/';
            // Allow store-client to authorize our supervisor's storeCredentials() D-Bus call.
            if (argFi.fileName() == "store-client") {
                const qint64 sup = qgetenv("SFOS_SUPERVISOR_PID").toLongLong();
                map.parentProc = QStringLiteral("/proc/%1").arg(sup > 0 ? sup : qint64(getppid()));
            }
        }
        QmlPath::prepend(QDir::current().absoluteFilePath("usr/share/lipstick-jolla-home-qt5"));
        fprintf(stderr, "SFOS_DESKTOP_RESOURCES=private\n");
        return new Resources(map);
    }
};

#include "assets.moc"
