#include <QtCore/qdir.h>
#include <QtCore/qdiriterator.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qfile.h>
#include <QtCore/qobject.h>
#include <QtCore/private/qfsfileengine_p.h>
#include <QtCore/private/qabstractanimation_p.h>
#include <QtGui/qgenericplugin.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qstylehints.h>
#include <QtGui/qevent.h>
#include <QtQml/qqml.h>
#include <QtQuick/qquickwindow.h>
#include <QtQuick/qquickitem.h>
#include <QtGui/qpa/qplatformnativeinterface.h>
#include <QtCore/qtimer.h>
#include <QtCore/qtranslator.h>
#include <QtCompositor/qwaylandcompositor.h>
#include <QtCompositor/qwaylandoutput.h>
#include <wayland-client.h>
#include <wayland-server.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "network.h"
#include "pictures.h"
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

struct PathMap {
    QString root, argShare, parentProc;
    QString map(const QString &file) const {
        const auto path = QDir::cleanPath(file);
        if (path == "/usr/bin/invoker") return root + "/bin/invoker";
        if (path == "/usr/libexec/ambience-wallpaper-tool") return root + "/ambience-wallpaper-tool";
        if (path.startsWith("/usr/libexec/")) return root + path;
        if (path.startsWith("/usr/local/bin/")) {
            const QString cand = root + "/usr/libexec/" + path.mid(15);
            if (!path.mid(15).contains('/') && QFileInfo::exists(cand)) return cand;
        }
        if (path.startsWith("/usr/share/") || path.startsWith("/usr/lib64/qt5/")
                || path.startsWith("/usr/lib64/maliit/"))
            return root + path;
        if (path == "/etc/os-release" || path == "/etc/hw-release" || path == "/etc/machine-id"
                || path == "/etc/unique-id" || path == "/etc/signond.conf" || path == "/etc/locale.conf"
                || path == "/var/lib/dbus/machine-id" || path.startsWith("/etc/ssu/")
                || path.startsWith("/etc/zypp/") || path.startsWith("/var/cache/ssu/"))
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

// The platform supplies read-only desktop resources under the app's private session root.
class Resources final : public QObject, public QAbstractFileEngineHandler {
    const PathMap paths;
    const QString root;
    PictureIndex index;
    bool browser = false;
    bool compositorMode = false;
public:
    explicit Resources(const PathMap &map) : paths(map), root(map.root) {
        // Qt 5.6 defaults QUnifiedTimer to 16 ms (62.5 FPS). Unlock to match 120/144 Hz host displays.
        const int envRefresh = qgetenv("SFOS_REFRESH_MHZ").toInt();
        const int refreshMhz = envRefresh >= 60000 ? qMin(envRefresh, 144000) : 120000;
        const int animIntervalMs = qBound(4, (1000000 / refreshMhz) - 1, 8);
        if (auto *ut = QUnifiedTimer::instance(true)) {
            ut->setTimingInterval(animIntervalMs);
        }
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
        if (app == "jolla-gallery" && !index.start()) fprintf(stderr, "SFOS_PICTURES=unavailable\n");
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
            // Release client wl_surface_frame callbacks right as Lipstick begins compositing.
            // QueuedConnection ensures wl_display calls always execute on Lipstick's GUI/Wayland thread
            // even when QSG_RENDER_LOOP=threaded runs rendering on a separate thread.
            connect(window, &QQuickWindow::beforeRendering, window, [comp] {
                comp->frameStarted();
                comp->sendFrameCallbacks(comp->surfaces());
                if (auto *dpy = comp->waylandDisplay()) wl_display_flush_clients(dpy);
            }, Qt::QueuedConnection);
            fprintf(stderr, "SFOS_COMPOSITOR_PIPELINE=threaded-120 refresh=%d\n", refreshMhz);
            return false;
        }
        auto *iface = QGuiApplication::platformNativeInterface();
        auto *display = static_cast<wl_display *>(iface->nativeResourceForIntegration("wl_display"));
        if (!display) return false;
        window->setProperty("sfosFlushing", true);
        // Sailfish Silica apps render transparent over Lipstick's Ambience ApplicationBackground/CoverBackground.
        if (browser || window->color() == QColor(Qt::white)) window->setColor(Qt::transparent);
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
