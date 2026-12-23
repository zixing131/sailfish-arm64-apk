#include "wayland.h"
#ifdef SFOS_SESSION
#include "session.h"
#endif
#include <QtGui/qguiapplication.h>
#include <QtGui/qcolor.h>
#include <QtCore/qdir.h>
#include <QtGui/qevent.h>
#include <QtQml/qqmlcomponent.h>
#include <QtQml/qqmlengine.h>
#include <QtQuick/qquickitem.h>
#include <QtQuick/qquickrendercontrol.h>
#include <QtQuick/qquickwindow.h>
#include <QtCore/qsocketnotifier.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qendian.h>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <sys/resource.h>
#include <unistd.h>

namespace {
constexpr int maxItems = 64;

// QML animation uses geometry only. Wayland uploads its separate layer only on commit.
struct Frame {
    quint32 count = 0;
    quint32 words[maxItems * 6];

    bool collect(QQuickItem *item) {
        if (!item->isVisible()) return true;
        const auto color = item->property("color").value<QColor>();
        if (color.isValid()) {
            if (count >= maxItems || item->rotation() || item->scale() != 1 || item->opacity() != 1
                    || color.alpha() != 255 || item->clip()) return false;
            const auto p = item->mapToScene(QPointF());
            auto *v = words + count++ * 6;
            *v++ = qToBigEndian<qint32>(qRound(p.x()));
            *v++ = qToBigEndian<qint32>(qRound(p.y()));
            *v++ = qToBigEndian<qint32>(qRound(item->width()));
            *v++ = qToBigEndian<qint32>(qRound(item->height()));
            *v++ = qToBigEndian<quint32>(color.rgb());
            *v = qToBigEndian<qint32>(qRound(item->property("radius").toDouble()));
        }
        for (auto *child : item->childItems()) if (!collect(child)) return false;
        return true;
    }
};

bool sendBytes(const void *data, size_t remaining) {
    auto p = static_cast<const char *>(data);
    while (remaining) {
        ssize_t n = write(STDOUT_FILENO, p, remaining);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        remaining -= size_t(n);
    }
    return true;
}

bool respond(QQuickItem *root, Session &session) {
    Frame frame;
    if (!frame.collect(root) || !frame.count) return false;
    const size_t length = sizeof(quint32) * (1 + frame.count * 6);
    frame.count = qToBigEndian(frame.count);
    const auto &image = session.pending;
    int bytes = session.changed ? image.byteCount() : -1;
    auto header = qToBigEndian<qint32>(bytes);
    session.changed = false;
    return sendBytes(&frame, length) && sendBytes(&header, sizeof(header))
        && (bytes <= 0 || sendBytes(image.constBits(), size_t(bytes)));
}
}

int main(int argc, char **argv) {
    setpriority(PRIO_PROCESS, 0, -4);
    QGuiApplication app(argc, argv);
#ifdef SFOS_SESSION
    if (app.arguments().size() == 3 && app.arguments().at(1) == "--xdg-open")
        return runXdgOpen(app.arguments().at(2));
    if ((app.arguments().size() == 3 || app.arguments().size() == 4) && app.arguments().at(1) == "--qml-app"
            && qgetenv("WAYLAND_DISPLAY") == "sfos-desktop")
        return runQmlApp(app, app.arguments().at(2),
                         app.arguments().size() == 4 ? app.arguments().at(3) : QString());
#endif
    bool client = app.arguments().contains("--client");
    const bool desktop = qEnvironmentVariableIsSet("SFOS_DESKTOP");
    const int width = desktop ? qgetenv("SFOS_WIDTH").toInt() : 360;
    const int height = desktop ? qgetenv("SFOS_HEIGHT").toInt() : 720;
    if (width < 240 || height < 240 || width > 8192 || height > 8192 || qint64(width) * height > 16777216) {
        fprintf(stderr, "SFOS_SESSION_ERROR=output-size\n");
        return 3;
    }
#ifdef SFOS_SESSION
    SessionBus bus;
    if (client ? !SessionBus::checkOwner() : !bus.start()) {
        fprintf(stderr, "SFOS_SESSION_ERROR=dbus\n");
        return 13;
    }
#endif
    if (client) return runClient();
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setGeometry(0, 0, width, height);
    Session session(&window);
    QQmlEngine engine;
    engine.addImportPath(QDir::currentPath());
    std::unique_ptr<QObject> object;
    QQuickItem *root = nullptr;
    if (!session.desktop) {
        QQmlComponent component(&engine, QUrl::fromLocalFile(QDir::current().absoluteFilePath("Main.qml")));
        object.reset(component.create());
        root = qobject_cast<QQuickItem *>(object.get());
        if (!root || root->width() != width || root->height() != height) {
            fprintf(stderr, "QML load failed: %s\n", qPrintable(component.errorString()));
            return 1;
        }
        root->setParentItem(window.contentItem());
    }
    fprintf(stderr, "SFOS_QUICK qt=%s platform=%s uid=%d scene=%dx%d\n", qVersion(),
            qPrintable(app.platformName()), int(getuid()), width, height);
    QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
    quint32 request[1 + Session::contacts];
    size_t used = 0;
    bool down = false;
    QElapsedTimer frameCallbackTimer;
    const int envRefresh = qgetenv("SFOS_REFRESH_MHZ").toInt();
    const qint64 minMoveCallbackNs = envRefresh >= 60000 ? (500000000000LL / envRefresh) : 4000000LL;
    QObject::connect(&input, &QSocketNotifier::activated, [&](int) {
        auto n = read(STDIN_FILENO, reinterpret_cast<char *>(request) + used, sizeof(request) - used);
        if (n < 0 && errno == EINTR) return;
        if (n <= 0) return app.exit(n || used ? 2 : 0);
        used += size_t(n);
        if (used < sizeof(request)) return;
        used = 0;
        auto op = qFromBigEndian(request[0]);
#ifdef SFOS_SESSION
        if (session.desktop) {
            bus.keyguard.update(op >> 8);
            op &= 255;
            if (bus.keyguard.state() != 0) op = 4;
        }
#endif
        const bool poll = session.desktop && op == 5;
        const bool goSwitcher = session.desktop && op == 6;
        if (poll) op = 0;
        if (goSwitcher) op = 4;
        if (op > 4) return app.exit(3);
        for (int i = 1; i <= Session::contacts; ++i) {
            auto word = request[i] = qFromBigEndian(request[i]);
            if (((word >> 16) & 0x3fff) >= width || (word & 0xffff) >= height
                    || (word != 0 && (word >> 30) == 0)) return app.exit(3);
        }
        if (session.desktop) {
            // Avoid firing duplicate off-VSync frame callbacks on rapid touch-move packets while keeping 120+ Hz VSync ticks unthrottled.
            const bool fireCallback = !poll && (op != 2 || !frameCallbackTimer.isValid() || frameCallbackTimer.nsecsElapsed() >= minMoveCallbackNs);
            const bool hadFrame = session.changed;
            if (fireCallback) session.frameStarted();
            const auto slot = qToBigEndian<qint32>(session.tick(op, request + 1));
            if (goSwitcher) session.goToSwitcher();
            if (!sendBytes(&slot, sizeof(slot))) return app.exit(4);
            if (!fireCallback) return; // Publish ready buffer / touch move without triggering redundant renders.
            frameCallbackTimer.restart();
            session.missedVsync = !hadFrame;
            session.sendFrameCallbacks(session.surfaces());
            session.cleanupGraphicsResources();
            return;
        }
        // The small graphics probe uses MouseArea; only the desktop uses the full Wayland seat.
        if (op != 4) op = request[1] >> 30;
        const int x = (request[1] >> 16) & 0x3fff, y = request[1] & 0xffff;
        if (op == 4) {
            if (window.mouseGrabberItem()) window.mouseGrabberItem()->ungrabMouse();
            down = false;
        } else if (op) {
            auto type = op == 1 ? QEvent::MouseButtonPress : op == 2 ? QEvent::MouseMove : QEvent::MouseButtonRelease;
            down = op != 3;
            QMouseEvent event(type, QPointF(x, y), op == 2 ? Qt::NoButton : Qt::LeftButton,
                              down ? Qt::LeftButton : Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(&window, &event);
        }
        control.polishItems();
        session.frameStarted();
        if (!respond(root, session)) return app.exit(4);
        session.sendFrameCallbacks(session.surfaces());
        session.cleanupGraphicsResources();
    });
    return app.exec();
}
