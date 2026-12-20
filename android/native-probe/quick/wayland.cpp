#include "wayland.h"
#include <QtCompositor/qwaylandbufferref.h>
#include <QtCompositor/qwaylandsurface.h>
#include <QtCompositor/qwaylandinput.h>
#include <QtCompositor/qwaylandclient.h>
#include <cstring>
#include <QtCore/qdir.h>
#include <QtCore/qtimer.h>
#include <QtGui/qbackingstore.h>
#include <QtGui/qfontdatabase.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qpainter.h>
#include <QtGui/qwindow.h>
#ifdef SFOS_SESSION
#include <QtQml/qqmlengine.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <QtDBus/qdbusmessage.h>
#include <functional>
#include <QtQuick/qquickview.h>
#include <GLES2/gl2.h>
#endif
#include <cstdio>

namespace {
constexpr int width = 360, height = 56;

constexpr int desktopHeight = 720, frameBytes = width * desktopHeight * 4;

QStringList commandFor(const QString &binary) {
    const auto dir = QDir::current();
    return {dir.absoluteFilePath("ld-linux-aarch64.so.1"), "--inhibit-cache", dir.absoluteFilePath(binary)};
}

#ifdef SFOS_SESSION
// Accept only the bundled Settings entry. The caller cannot supply a path, arguments or environment.
class Launcher final : public QDBusVirtualObject {
public:
    explicit Launcher(QObject *parent) : QDBusVirtualObject(parent) {}
    std::function<void()> open;
    QString introspect(const QString &) const override {
        return QStringLiteral("<interface name=\"org.sailfishos.NativeQuick\"><method name=\"OpenSettings\"/></interface>");
    }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &bus) override {
        if (message.interface() != "org.sailfishos.NativeQuick" || message.member() != "OpenSettings"
                || !message.arguments().isEmpty()) return false;
        open();
        return !message.isReplyRequired() || bus.send(message.createReply());
    }
};
#endif

void configureCommands() {
    const auto dir = QDir::current();
    if (dir.absolutePath().contains('\'')) qFatal("Invalid runtime path");
    auto replace = [](const QString &path, const QByteArray &from, const QByteArray &to) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) qFatal("Could not open %s", qPrintable(path));
        auto bytes = file.readAll();
        file.close();
        if (bytes.count(from) != 1) qFatal("Unexpected desktop data: %s", qPrintable(path));
        bytes.replace(from, to);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(bytes) != bytes.size() || !file.flush())
            qFatal("Could not configure %s", qPrintable(path));
    };
    const QString home = "usr/share/lipstick-jolla-home-qt5/";
    // Match the real command of the child in this session, never a generic loader or a fixed PID.
    replace(home + "layers/AppLayer.qml", "'/usr/bin/jolla-startupwizard'",
            "'" + commandFor("jolla-startupwizard").join(' ').toUtf8() + "'");
    replace("usr/share/applications/jolla-settings.desktop",
            "Exec=invoker --single-instance --type=silica-qt5 /usr/bin/jolla-settings",
            "Exec=" + commandFor("jolla-settings").join(' ').toUtf8());
    replace(home + "compositor.qml", "function launch(item, arguments) {", R"qml(
    property QtObject androidApps: NemoDBus.DBusInterface {
        service: "org.sailfishos.NativeQuick"
        path: "/apps"
        iface: "org.sailfishos.NativeQuick"
    }
    function launch(item, arguments) {
        if (item && item.filePath.split('/').pop() === "jolla-settings.desktop" && (!arguments || !arguments.length)) {
            androidApps.call("OpenSettings", [])
            return
        })qml");
    replace(home + "launcher/LauncherGrid.qml", "id: launcherIcon\n",
            "id: launcherIcon\n            size: Math.min(Theme.iconSizeLauncher, Math.floor(gridview.cellWidth * 0.7))\n");
    const auto wallpaper = QUrl::fromLocalFile(dir.absoluteFilePath("usr/share/ambience/sailfish5-2/images/ambience_sailfish5-2.jpg")).toEncoded();
    replace(home + "backgrounds/HomeWallpaperLoader.qml", "return Lipstick.compositor.wallpaper.ambience.wallpaperUrl",
            "return String(Lipstick.compositor.wallpaper.ambience.wallpaperUrl) || '" + wallpaper + "'");
}
class Layer : public QWaylandBufferAttacher {
    Session *session;
    QWaylandSurface *surface;
public:
    Layer(Session *s, QWaylandSurface *w) : session(s), surface(w) {}
    void attach(const QWaylandBufferRef &buffer) override {
        if (!buffer) return unmap();
        if (!buffer.isShm()) qFatal("Expected a wl_shm client");
        const auto image = buffer.image();
        if (session->desktop) return session->present(surface, image);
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
        if (session->desktop) return;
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
    desktop = qEnvironmentVariableIsSet("SFOS_DESKTOP");
    if (desktop) {
        frames.setFileName("frames");
        if (!frames.open(QIODevice::ReadWrite) || frames.size() != 2 * frameBytes
                || !(pixels = frames.map(0, frames.size()))) qFatal("Invalid Android frame mapping");
        configureCommands();
#ifdef SFOS_SESSION
        auto *launcher = new Launcher(&client);
        launcher->open = [this] { openSettings(); };
        if (!QDBusConnection::sessionBus().registerVirtualObject("/apps", launcher)) qFatal("Could not register launcher");
#endif
        env.insert("QT_QPA_GENERIC_PLUGINS", "sfosdata");
        env.insert("QT_WAYLAND_HARDWARE_INTEGRATION", "sfos-shm");
    }
    env.insert("QT_WAYLAND_DISABLE_WINDOWDECORATION", "1");
    client.setProcessEnvironment(env);
    client.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    QObject::connect(&client, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
        [](int code, QProcess::ExitStatus) { fprintf(stderr, "Wayland client exited: %d\n", code); QCoreApplication::exit(12); });
    const auto dir = QDir::current();
    QStringList arguments = {"--inhibit-cache"};
    if (desktop) arguments << dir.absoluteFilePath("lipstick") << "--wayland-socket-name" << "sfos-desktop";
    else arguments << dir.absoluteFilePath("quick") << "--client";
    client.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"), arguments);
    if (!client.waitForStarted(3000)) qFatal("Wayland client could not start");
}

void Session::startWizard() {
    const auto home = QDir::home();
    if (home.exists(".config/jolla-startupwizard-usersession-done") || home.exists(".jolla-startupwizard-usersession-done")) return;
    launch(wizard, "jolla-startupwizard");
    QObject::connect(&wizard, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
        [](int code, QProcess::ExitStatus) { fprintf(stderr, "SFOS_WIZARD_EXIT=%d\n", code); });
}

void Session::launch(QProcess &process, const QString &binary) {
    auto env = client.processEnvironment();
    env.insert("WAYLAND_DISPLAY", "sfos-desktop");
    env.remove("QT_WAYLAND_HARDWARE_INTEGRATION");
    env.insert("vblank_mode", "0");
    process.setProcessEnvironment(env);
    process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    auto command = commandFor(binary);
    const auto executable = command.takeFirst();
    process.start(executable, command);
    fprintf(stderr, "SFOS_APP_START=%s\n", qPrintable(binary));
}

void Session::openSettings() {
#ifdef SFOS_SESSION
    if (!focus || wizard.state() != QProcess::NotRunning) return;
    if (settings.state() == QProcess::NotRunning) {
        launch(settings, "jolla-settings");
    } else if (settings.state() == QProcess::Running) {
        const auto activate = QDBusMessage::createMethodCall("com.jolla.settings", "/com/jolla/settings/ui",
                                                            "com.jolla.settings.ui", "activateWindow");
        QDBusConnection::sessionBus().send(activate);
    }
#endif
}

void Session::surfaceCreated(QWaylandSurface *surface) {
    fprintf(stderr, "SFOS_WAYLAND_SURFACE=created\n");
    surface->setBufferAttacher(new Layer(this, surface));
}

Session::~Session() {
    for (auto *p : {&settings, &wizard, &client}) {
        QObject::disconnect(p, nullptr, nullptr, nullptr);
        if (p->state() == QProcess::NotRunning) continue;
        p->terminate();
        if (!p->waitForFinished(500)) { p->kill(); p->waitForFinished(300); }
    }
    focus.reset();
}

void Session::present(QWaylandSurface *surface, const QImage &image) {
    if (!surface->client() || surface->client()->processId() != client.processId()) return;
    if (image.size() != QSize(width, desktopHeight)) {
        fprintf(stderr, "SFOS_AUXILIARY=%dx%d\n", image.width(), image.height());
        return;
    }
    if (!focus || focus->surface() != surface) {
        if (!focus && wizard.state() == QProcess::NotRunning)
            QTimer::singleShot(0, &client, [this] { startWizard(); });
        focus.reset(new QWaylandSurfaceView(surface));
        surface->setMapped(true);
        defaultInputDevice()->setKeyboardFocus(surface);
        QObject::connect(surface, &QWaylandSurface::surfaceDestroyed, surface, [this, surface] {
            if (focus && focus->surface() == surface) focus.reset();
        });
        fprintf(stderr, "SFOS_LIPSTICK_SURFACE pid=%lld size=%dx%d\n", (long long)client.processId(), width, desktopHeight);
    }
    // The renderer owns the last published slot until its next request. Coalesce intervening commits.
    // Preserve the native little-endian raster layout. GLES handles RGB565 and the BGRA swizzle.
    QImage source = image;
    packing = 0;
    if (image.format() == QImage::Format_RGB16) packing = 2;
    else if (image.format() == QImage::Format_RGB32 || image.format() == QImage::Format_ARGB32) packing = 1;
    else if (image.format() != QImage::Format_RGBA8888) source = image.convertToFormat(QImage::Format_RGBA8888);
    const int size = packing == 2 ? frameBytes / 2 : frameBytes;
    if (source.byteCount() != size) qFatal("Invalid desktop stride");
    std::memcpy(pixels + writing * frameBytes, source.constBits(), size);
    changed = true;
}

int Session::tick(unsigned op, const quint32 *points) {
    if (op && focus) {
        auto *seat = defaultInputDevice();
        if (op == 4) {
            if (pressed) seat->sendTouchCancelEvent();
            pressed = 0;
        } else {
            bool sent = false;
            for (int id = 0; id < contacts; ++id) {
                const quint32 word = points[id];
                const unsigned phase = word >> 30, bit = 1u << id;
                if (!phase || (phase != 1 && !(pressed & bit))) continue;
                const QPointF point((word >> 16) & 0x3fff, word & 0xffff);
                if (phase == 1 && !pressed) seat->setMouseFocus(focus.get(), point, point);
                if (phase == 1) pressed |= bit;
                if (phase == 3) pressed &= ~bit;
                seat->sendTouchPointEvent(id, point.x(), point.y(), phase == 1 ? Qt::TouchPointPressed :
                    phase == 2 ? Qt::TouchPointMoved : Qt::TouchPointReleased);
                sent = true;
            }
            if (sent) seat->sendTouchFrameEvent();
        }
    }
    if (op && qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS"))
        fprintf(stderr, "SFOS_TOUCH_MASK=%u\n", pressed);
    if (!changed) return -1;
    int slot = writing | (packing << 1);
    writing ^= 1;
    changed = false;
    return slot;
}
