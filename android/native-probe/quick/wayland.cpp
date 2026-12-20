#include "wayland.h"
#include <QtCompositor/qwaylandbufferref.h>
#include <QtCompositor/qwaylandsurface.h>
#include <QtCore/qdir.h>
#include <QtGui/qbackingstore.h>
#include <QtGui/qfontdatabase.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qpainter.h>
#include <QtGui/qwindow.h>
#ifdef SFOS_SESSION
#include <QtQml/qqmlengine.h>
#include <QtQuick/qquickview.h>
#include <GLES2/gl2.h>
#endif
#include <cstdio>

namespace {
constexpr int width = 360, height = 56;

// One trusted, fixed-size Wayland client supplies a raster layer below the animated QML area.
class Layer : public QWaylandBufferAttacher {
    Session *session;
public:
    explicit Layer(Session *s) : session(s) {}
    void attach(const QWaylandBufferRef &buffer) override {
        if (!buffer) return unmap();
        if (!buffer.isShm()) qFatal("Expected a wl_shm client");
        const auto image = buffer.image();
        if (image.size() != QSize(width, height)) {
            fprintf(stderr, "Skip auxiliary surface %dx%d\n", image.width(), image.height());
            return;
        }
        session->pending = image.convertToFormat(QImage::Format_RGBA8888);
        session->pending.detach();
        session->changed = true;
        fprintf(stderr, "SFOS_WAYLAND_COMMIT=%dx%d format=wl_shm\n", width, height);
    }
    void unmap() override {
        session->pending = QImage();
        session->changed = true;
    }
};

class Panel : public QWindow {
    QBackingStore backing{this};
public:
    void exposeEvent(QExposeEvent *) override {
        if (!isExposed()) return;
        fprintf(stderr, "SFOS_WAYLAND_EXPOSE=%dx%d\n", size().width(), size().height());
        backing.resize(size());
        QRect bounds(QPoint(), size());
        backing.beginPaint(bounds);
        QPainter painter(backing.paintDevice());
        painter.fillRect(bounds, QColor("#061c2c"));
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(QColor("#40e5d1"));
        painter.setPen(Qt::NoPen);
        painter.drawEllipse(QPoint(38, 28), 5, 5);
        QFont font("Liberation Sans");
        font.setPixelSize(15);
        painter.setFont(font);
        painter.setPen(QColor("#c8eee9"));
        painter.drawText(bounds.adjusted(54, 0, 0, 0), Qt::AlignVCenter, "Wayland client  /  Sailfish Qt 5.6.3");
        painter.end();
        backing.endPaint();
        backing.flush(bounds);
    }
};
}

int runClient() {
    if (QFontDatabase::addApplicationFont("LiberationSans-Regular.ttf") < 0) return 11;
#ifdef SFOS_SESSION
    QQuickView panel;
    panel.engine()->addImportPath(QDir::currentPath());
    panel.setSource(QUrl::fromLocalFile(QDir::current().absoluteFilePath("Panel.qml")));
    if (panel.status() != QQuickView::Ready) return 14;
    QObject::connect(&panel, &QQuickWindow::sceneGraphInitialized, &panel, [] {
        fprintf(stderr, "SFOS_QSG_RENDERER=%s\n", glGetString(GL_RENDERER));
    }, Qt::DirectConnection);
#else
    if (QGuiApplication::platformName() != "wayland") return 10;
    Panel panel;
#endif
    panel.setFlags(Qt::FramelessWindowHint);
    panel.resize(width, height);
    panel.show();
    fprintf(stderr, "SFOS_WAYLAND_CLIENT=%s pid=%lld\n", qPrintable(QGuiApplication::platformName()), (long long)QCoreApplication::applicationPid());
    return QGuiApplication::exec();
}

Session::Session(QWindow *window) : QWaylandCompositor("sfos-0", ExtensionFlags()),
    output(this, window, "Sailfish", "Native Quick") {
    addDefaultShell();
    output.setMode({window->size(), 60000});
    output.setPhysicalSize({68, 136});
    setPrimaryOutput(&output);
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("WAYLAND_DISPLAY", "sfos-0");
#ifdef SFOS_SESSION
    env.insert("QT_QPA_PLATFORM", "wayland-egl");
    env.insert("QT_WAYLAND_CLIENT_BUFFER_INTEGRATION", "wayland-egl");
    env.insert("EGL_PLATFORM", "wayland");
    env.insert("LIBGL_ALWAYS_SOFTWARE", "1");
    env.insert("LIBGL_DRIVERS_PATH", QDir::currentPath());
    env.insert("LP_NUM_THREADS", "2");
    env.insert("QSG_RENDER_LOOP", "basic");
#else
    env.insert("QT_QPA_PLATFORM", "wayland");
#endif
    env.insert("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1");
    client.setProcessEnvironment(env);
    client.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    QObject::connect(&client, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
        [](int code, QProcess::ExitStatus) { fprintf(stderr, "Wayland client exited: %d\n", code); QCoreApplication::exit(12); });
    const auto dir = QDir::current();
    client.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"), {"--inhibit-cache", dir.absoluteFilePath("quick"), "--client"});
    if (!client.waitForStarted(3000)) qFatal("Wayland client could not start");
}

void Session::surfaceCreated(QWaylandSurface *surface) {
    fprintf(stderr, "SFOS_WAYLAND_SURFACE=created\n");
    surface->setBufferAttacher(new Layer(this));
}
