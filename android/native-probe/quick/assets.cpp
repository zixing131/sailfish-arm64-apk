#include <QtCore/qdir.h>
#include <QtCore/qfile.h>
#include <QtCore/qobject.h>
#include <QtCore/private/qfsfileengine_p.h>
#include <QtGui/qgenericplugin.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qevent.h>
#include <QtQuick/qquickwindow.h>
#include <QtQuick/qquickitem.h>
#include <QtGui/qpa/qplatformnativeinterface.h>
#include <QtCore/qtimer.h>
#include <wayland-client.h>
#include <cstdio>

// Public Lipstick QML path API (lipstickqmlpath.h, not part of the Qt SDK).
class QmlPath {
public:
    static void prepend(const QString &path);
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

// The platform supplies read-only desktop resources under the app's private session root.
class Resources final : public QObject, public QAbstractFileEngineHandler {
    const QString root = QDir::currentPath();
public:
    Resources() {
        if (qgetenv("WAYLAND_DISPLAY") != "sfos-desktop") {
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
        qApp->installEventFilter(this);
        QTimer::singleShot(1800, this, [] {
            for (auto *w : QGuiApplication::topLevelWindows())
                fprintf(stderr, "SFOS_CLIENT_WINDOW %dx%d exposed=%d visible=%d\n", w->width(), w->height(), w->isExposed(), w->isVisible());
        });
    }
    bool eventFilter(QObject *obj, QEvent *event) override {
        if (event->type() != QEvent::Show) return false;
        auto *window = qobject_cast<QQuickWindow *>(obj);
        if (!window || window->property("sfosFlushing").toBool()) return false;
        auto *iface = QGuiApplication::platformNativeInterface();
        auto *display = static_cast<wl_display *>(iface->nativeResourceForIntegration("wl_display"));
        if (!display) return false;
        window->setProperty("sfosFlushing", true);
        connect(window, &QQuickWindow::frameSwapped, window, [display] {
            int n = wl_display_flush(display);
            static int reports = 0;
            if (reports++ < 3) fprintf(stderr, "SFOS_CLIENT_FLUSH=%d\n", n);
        }, Qt::DirectConnection);
        return false;
    }
    QAbstractFileEngine *create(const QString &file) const override {
        if (!file.startsWith("/usr/")) return nullptr;
        const auto path = QDir::cleanPath(file);
        if (!path.startsWith("/usr/share/") && !path.startsWith("/usr/lib64/qt5/")) return nullptr;
        return new QFSFileEngine(root + path);
    }
};

class AssetPlugin final : public QGenericPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QGenericPluginFactoryInterface_iid FILE "assets.json")
public:
    QObject *create(const QString &name, const QString &) override {
        if (name != "sfosdata") return nullptr;
        QmlPath::prepend(QDir::current().absoluteFilePath("usr/share/lipstick-jolla-home-qt5"));
        fprintf(stderr, "SFOS_DESKTOP_RESOURCES=private\n");
        return new Resources;
    }
};

#include "assets.moc"
