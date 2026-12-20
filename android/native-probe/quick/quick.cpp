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
#include <QtCore/qendian.h>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <unistd.h>

namespace {
constexpr int width = 360, height = 720, maxItems = 64;

// The test scene has solid, axis-aligned rectangles only. No pixel data crosses the pipe.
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

bool respond(QQuickItem *root) {
    Frame frame;
    if (!frame.collect(root) || !frame.count) return false;
    const size_t length = sizeof(quint32) * (1 + frame.count * 6);
    frame.count = qToBigEndian(frame.count);
    // Smaller than PIPE_BUF, and only one request may be in flight.
    ssize_t n;
    do { n = write(STDOUT_FILENO, &frame, length); } while (n < 0 && errno == EINTR);
    return n == ssize_t(length);
}
}

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    QQuickRenderControl control;
    QQuickWindow window(&control);
    window.setGeometry(0, 0, width, height);
    QQmlEngine engine;
    engine.addImportPath(QDir::currentPath());
    QQmlComponent component(&engine, QUrl::fromLocalFile(QDir::current().absoluteFilePath("Main.qml")));
    std::unique_ptr<QObject> object(component.create());
    auto *root = qobject_cast<QQuickItem *>(object.get());
    if (!root || root->width() != width || root->height() != height) {
        fprintf(stderr, "QML load failed: %s\n", qPrintable(component.errorString()));
        return 1;
    }
    root->setParentItem(window.contentItem());
    fprintf(stderr, "SFOS_QUICK qt=%s platform=%s uid=%d scene=360x720\n", qVersion(),
            qPrintable(app.platformName()), int(getuid()));
    QSocketNotifier input(STDIN_FILENO, QSocketNotifier::Read);
    quint32 request[3];
    size_t used = 0;
    bool down = false;
    QObject::connect(&input, &QSocketNotifier::activated, [&](int) {
        auto n = read(STDIN_FILENO, reinterpret_cast<char *>(request) + used, sizeof(request) - used);
        if (n < 0 && errno == EINTR) return;
        if (n <= 0) return app.exit(n || used ? 2 : 0);
        used += size_t(n);
        if (used < sizeof(request)) return;
        used = 0;
        auto op = qFromBigEndian(request[0]);
        auto x = qFromBigEndian(request[1]);
        auto y = qFromBigEndian(request[2]);
        if (op > 4 || x >= width || y >= height) return app.exit(3);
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
        if (!respond(root)) app.exit(4);
    });
    return app.exec();
}
