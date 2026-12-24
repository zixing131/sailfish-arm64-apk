#include "wayland.h"
#include "direct-shm.h"
#include <wayland-server.h>
#include <QtCompositor/qwaylandbufferref.h>
#include <QtCompositor/qwaylandsurface.h>
#include <QtCompositor/qwaylandinput.h>
#include <QtCompositor/qwaylandclient.h>
#include <cstring>
#include <QtCore/qdir.h>
#include <QtCore/qdatastream.h>
#include <QtCore/qtimer.h>
#include <QtCore/qurl.h>
#include <QtGui/qbackingstore.h>
#include <QtGui/qfontdatabase.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qpainter.h>
#include <QtGui/qwindow.h>
#ifdef SFOS_SESSION
#include <QtQml/qqmlengine.h>
#include <QtDBus/qdbusargument.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusconnectioninterface.h>
#include <QtDBus/qdbusextratypes.h>
#include <QtDBus/qdbusreply.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbuspendingcall.h>
#include <functional>
#include <QtQuick/qquickview.h>
#include <GLES2/gl2.h>
#endif
#include <QtCore/qpointer.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qdiriterator.h>
#include <QtCore/qdatetime.h>
#include <QtCore/qset.h>
#include <QtCore/qthread.h>
#include <cstdio>
#include <elf.h>
#include <thread>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cerrno>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <unistd.h>

namespace {
constexpr int width = 360, height = 56;

struct LocalAppEntry {
    QString mode;
    QString target;
};

QMap<QString, LocalAppEntry> &localApps() {
    static QMap<QString, LocalAppEntry> cache;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        QFile f("usr/share/sailfish-native/local-apps.tsv");
        if (f.open(QIODevice::ReadOnly) && f.size() <= 32768) {
            const QRegularExpression idRe("\\A[A-Za-z0-9_+.-]+\\z");
            while (!f.atEnd()) {
                const auto parts = QString::fromUtf8(f.readLine()).trimmed().split('\t');
                if (parts.size() != 3) continue;
                const QString &app = parts[0], &mode = parts[1], &target = parts[2];
                if (app.startsWith('.') || !idRe.match(app).hasMatch()) continue;
                if (mode != "elf" && mode != "qml") continue;
                if (target.contains("..") || target.contains('\\')) continue;
                cache[app] = {mode, target};
            }
        }
    }
    return cache;
}

bool usesContacts(const QString &binary) {
    return binary == "jolla-contacts" || binary == "jolla-messages" || binary == "voicecall-ui";
}

QStringList commandFor(const QString &binary) {
    const auto dir = QDir::current();
    QStringList command{dir.absoluteFilePath("launch-" + binary), "--inhibit-cache"};
    command << dir.absoluteFilePath(binary);
    if (binary == "store-client") command << "show";
    else if (localApps().contains(binary) && localApps().value(binary).mode == "qml")
        command << "--qml-app" << binary << localApps().value(binary).target;
    else if (binary == "harbour-geosphere-wetter") command << "--qml-app" << binary;
    return command;
}

// The original Exec lines identify this image. Never execute a command supplied by a desktop file or caller.
const struct { const char *binary; const char *original; } bundled[] = {
    {"jolla-settings", "invoker --single-instance --type=silica-qt5 /usr/bin/jolla-settings"},
    {"jolla-clock", "/usr/bin/sailjail -p jolla-clock.desktop /usr/bin/jolla-clock"},
    {"jolla-gallery", "/usr/bin/sailjail -p jolla-gallery.desktop /usr/bin/jolla-gallery"},
    {"jolla-camera", "/usr/bin/invoker --type=silica-media,silica-qt5 -A -- /usr/bin/jolla-camera"},
    {"jolla-contacts", "/usr/bin/sailjail -p jolla-contacts.desktop /usr/bin/jolla-contacts"},
    {"store-client", "invoker --type=silica-qt5 /usr/bin/store-client show"},
    {"jolla-messages", "/usr/bin/sailjail -- /usr/bin/jolla-messages"},
    {"voicecall-ui", "/usr/bin/voicecall-ui"},
    {"sailfish-browser", "/usr/bin/invoker --type=browser,silica-qt5 -A -- /usr/bin/sailfish-browser %U"},
    {"sailfish-tutorial", "invoker -s --type=silica-qt5 /usr/bin/sailfish-tutorial"},
    {"silicacomponentgallery-qt5", "invoker --type=silica-qt5 -n -d 5 -s /usr/bin/silicacomponentgallery-qt5"},
};

const struct { const char *binary; const char *original; } optionalApps[] = {
    {"harbour-meecalc", "harbour-meecalc"},
    {"harbour-sailfishclub-repo", "harbour-sailfishclub-repo"},
    {"harbour-geosphere-wetter", "sailfish-qml /usr/share/harbour-geosphere-wetter/qml/harbour-geosphere-wetter.qml"},
};

#ifdef SFOS_SESSION
class Launcher final : public QDBusVirtualObject {
public:
    explicit Launcher(QObject *parent) : QDBusVirtualObject(parent) {
        sshd.setProcessChannelMode(QProcess::MergedChannels);
        QObject::connect(&sshd, &QProcess::readyReadStandardOutput, this, [this] {
            const auto lines = sshd.readAllStandardOutput().split('\n');
            for (const auto &line : lines) {
                if (!line.trimmed().isEmpty())
                    fprintf(stderr, "SFOS_SSHD_LOG=%s\n", line.constData());
            }
        });
        QObject::connect(&sshd, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            this, [](int code, QProcess::ExitStatus status) {
                fprintf(stderr, "SFOS_SSHD=exited code=%d crash=%d\n", code, int(status == QProcess::CrashExit));
            });
    }
    ~Launcher() override { stopSshd(); }
    struct StorageReplyEvent : QEvent {
        static constexpr Type EventType = static_cast<Type>(QEvent::User + 17);
        QDBusMessage reply;
        QDBusConnection bus;
        StorageReplyEvent(QDBusMessage r, QDBusConnection b)
            : QEvent(EventType), reply(std::move(r)), bus(std::move(b)) {}
    };
    bool event(QEvent *e) override {
        if (e->type() == StorageReplyEvent::EventType) {
            auto *ev = static_cast<StorageReplyEvent *>(e);
            ev->bus.send(ev->reply);
            return true;
        }
        return QDBusVirtualObject::event(e);
    }
    std::function<bool(const QString &)> open;
    std::function<qint64(const QString &)> appPid;
    std::function<bool(uint, int)> radio;
    QProcess sshd;
    bool devModeEnabled = false;
    bool sshEnabled = false;
    int sshPort = 2222;

    static QString devStateDir() {
        const QString d = QDir::homePath() + "/.local/share/sailfish-native";
        QDir().mkpath(d);
        return d;
    }

    static QString readSmallFile(const QString &path) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(f.read(256)).trimmed();
    }

    static void writeSmallFile(const QString &path, const QByteArray &data, bool secret = false) {
        QFile f(path);
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            f.write(data);
            f.flush();
            f.close();
            if (secret) ::chmod(QFile::encodeName(path).constData(), 0600);
        }
    }

    static QString detectWlanIp() {
        const QString hostIp = readSmallFile(QDir::current().absoluteFilePath("connectivity/wlan-ip"));
        if (!hostIp.isEmpty()) return hostIp;
        struct ifaddrs *ifaddr = nullptr;
        if (getifaddrs(&ifaddr) != 0 || !ifaddr) return {};
        QString bestWlan, bestLan, bestAny;
        for (auto *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
            char buf[INET_ADDRSTRLEN] = {};
            auto *sin = reinterpret_cast<struct sockaddr_in *>(ifa->ifa_addr);
            if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;
            const QString ip = QString::fromLatin1(buf);
            const QString name = QString::fromLatin1(ifa->ifa_name);
            if (name.startsWith("wlan") || name.startsWith("swlan") || name.startsWith("ap") || name.startsWith("eth")) {
                if (bestWlan.isEmpty()) bestWlan = ip;
            } else if (ip.startsWith("192.168.") || ip.startsWith("10.") || ip.startsWith("172.")) {
                if (bestLan.isEmpty()) bestLan = ip;
            } else if (bestAny.isEmpty()) {
                bestAny = ip;
            }
        }
        freeifaddrs(ifaddr);
        if (!bestWlan.isEmpty()) return bestWlan;
        if (!bestLan.isEmpty()) return bestLan;
        return bestAny;
    }

    static bool hasSshPassword() {
        return !readSmallFile(devStateDir() + "/ssh-password").isEmpty();
    }

    void stopSshd() {
        if (sshd.state() == QProcess::NotRunning) return;
        sshd.terminate();
        if (!sshd.waitForFinished(400)) {
            sshd.kill();
            sshd.waitForFinished(300);
        }
        fprintf(stderr, "SFOS_SSHD=stopped\n");
    }

    void syncSshd() {
        stopSshd();
        const QString state = devStateDir();
        const QString pidPath = state + "/sshd.pid";
        // Terminate any orphaned sshd left behind by a previous crashed/restarted session
        // whose ephemeral cache/quick-* symlinks were pruned.
        const qint64 stalePid = readSmallFile(pidPath).toLongLong();
        if (stalePid > 1 && stalePid != getpid()) {
            if (::kill(static_cast<pid_t>(stalePid), SIGTERM) == 0) {
                usleep(120000);
                ::kill(static_cast<pid_t>(stalePid), SIGKILL);
                fprintf(stderr, "SFOS_SSHD=cleaned-stale-pid pid=%lld\n", (long long)stalePid);
            }
            QFile::remove(pidPath);
        }
        if (!devModeEnabled || !sshEnabled) return;
        const auto dir = QDir::current();
        const QFileInfo binInfo(dir.absoluteFilePath("sfos-sshd"));
        const QString bin = binInfo.canonicalFilePath().isEmpty() ? binInfo.absoluteFilePath() : binInfo.canonicalFilePath();
        if (!QFileInfo(bin).isFile()) {
            fprintf(stderr, "SFOS_SSHD=missing-binary\n");
            return;
        }
        const QString passPath = state + "/ssh-password";
        auto env = QProcessEnvironment::systemEnvironment();
        env.insert("HOME", QDir::homePath());
        env.insert("SFOS_REAL_HOME", QDir::homePath());
        env.insert("WAYLAND_DISPLAY", "sfos-desktop");
        env.insert("SFOS_SSH_PASSFILE", passPath);
        env.insert("SFOS_SSH_HOSTKEY_DIR", state);
        env.insert("SFOS_RUNTIME", dir.absolutePath());
        env.insert("SFOS_ROOT", dir.absoluteFilePath("rootfs"));
        const QFileInfo sfosShInfo(dir.absoluteFilePath("sfos-sh"));
        const QString sfosSh = sfosShInfo.canonicalFilePath().isEmpty() ? sfosShInfo.absoluteFilePath() : sfosShInfo.canonicalFilePath();
        env.insert("SFOS_SSH_SHELL", QFileInfo(sfosSh).isFile() ? sfosSh : QStringLiteral("/system/bin/sh"));
        const QFileInfo ldInfo(dir.absoluteFilePath("ld-linux-aarch64.so.1"));
        if (!ldInfo.canonicalFilePath().isEmpty()) env.insert("SFOS_LD_LINUX", ldInfo.canonicalFilePath());
        const QFileInfo bbInfo(dir.absoluteFilePath("busybox"));
        if (!bbInfo.canonicalFilePath().isEmpty()) env.insert("SFOS_BUSYBOX", bbInfo.canonicalFilePath());
        env.insert("PATH", QStringLiteral("/bin:/sbin:/usr/bin:/usr/sbin:/system/bin:/vendor/bin"));
        env.insert("PS1", "[defaultuser@SailfishOS \\w]$ ");
        env.insert("TERM", "xterm-256color");
        sshd.setProcessEnvironment(env);
        sshd.start(bin, {"-F", "-e", "-R", "-p", QString::number(sshPort), "-P", pidPath});
        if (sshd.waitForStarted(1500)) {
            fprintf(stderr, "SFOS_SSHD=started port=%d pid=%lld\n", sshPort, (long long)sshd.processId());
        } else {
            fprintf(stderr, "SFOS_SSHD=start-failed port=%d\n", sshPort);
        }
    }

    void initDevMode() {
        const QString state = devStateDir();
        devModeEnabled = readSmallFile(state + "/devmode-enabled") == "1";
        sshEnabled = readSmallFile(state + "/ssh-enabled") == "1";
        const int p = readSmallFile(state + "/ssh-port").toInt();
        sshPort = (p >= 1025 && p <= 65535) ? p : 2222;
        if (devModeEnabled && sshEnabled) syncSshd();
    }

    QVariantMap devModeInfo(const QString &generatedPassword = {}) const {
        const QString ip = detectWlanIp();
        const QString host = ip.isEmpty() ? QStringLiteral("127.0.0.1") : ip;
        const QString portStr = QString::number(sshPort);
        QVariantMap m;
        m.insert("devModeEnabled", devModeEnabled);
        m.insert("sshEnabled", sshEnabled);
        m.insert("sshRunning", sshd.state() == QProcess::Running);
        m.insert("sshPort", sshPort);
        m.insert("hasPassword", hasSshPassword());
        m.insert("username", QStringLiteral("defaultuser"));
        m.insert("wlanIp", ip);
        m.insert("sshAddress", host + ":" + portStr);
        m.insert("sshCommand", QStringLiteral("ssh -p %1 defaultuser@%2").arg(portStr, host));
        m.insert("usbAddress", QStringLiteral("127.0.0.1:%1").arg(portStr));
        m.insert("usbForward", QStringLiteral("adb forward tcp:%1 tcp:%1").arg(portStr));
        if (!generatedPassword.isEmpty()) m.insert("generatedPassword", generatedPassword);
        return m;
    }

    static QString generateRandomPassword() {
        static const char alphabet[] = "abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
        QFile urandom("/dev/urandom");
        unsigned char bytes[12] = {};
        if (urandom.open(QIODevice::ReadOnly)) urandom.read(reinterpret_cast<char *>(bytes), sizeof(bytes));
        QString out;
        out.reserve(12);
        for (unsigned char b : bytes) out.append(QLatin1Char(alphabet[b % (sizeof(alphabet) - 1)]));
        return out;
    }

    static QString backupDirPath() {
        const QString d = devStateDir() + "/backups";
        QDir().mkpath(d);
        return d;
    }

    static bool isSafeBackupName(const QString &name) {
        static const QRegularExpression re("\\A[A-Za-z0-9._-]+\\.tar\\.gz\\z");
        return !name.isEmpty() && !name.contains("..") && re.match(name).hasMatch();
    }

    static QVariantMap collectBackupsInfo() {
        const QString dirPath = backupDirPath();
        QDir bdir(dirPath);
        const QFileInfoList entries = bdir.entryInfoList({"*.tar.gz"}, QDir::Files, QDir::Time);
        QStringList items;
        double totalBackupBytes = 0;
        for (const auto &fi : entries) {
            totalBackupBytes += double(fi.size());
            items.append(fi.fileName() + "\t"
                         + QString::number(fi.size()) + "\t"
                         + fi.lastModified().toString("yyyy-MM-dd HH:mm"));
        }
        QVariantMap info;
        info.insert("backupDir", dirPath);
        info.insert("items", items);
        info.insert("count", entries.size());
        info.insert("totalBytes", totalBackupBytes);
        return info;
    }

    QString introspect(const QString &) const override {
        return QStringLiteral("<interface name=\"org.sailfishos.NativeQuick\"><method name=\"Open\">"
                              "<arg type=\"s\" direction=\"in\"/></method><method name=\"OpenUrl\">"
                              "<arg type=\"s\" direction=\"in\"/></method><signal name=\"activatePid\">"
                              "<arg type=\"i\" name=\"pid\"/></signal><signal name=\"goToSwitcher\"/>"
                              "<method name=\"SetLocale\">"
                              "<arg type=\"s\" direction=\"in\"/></method><method name=\"GetStorage\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"GetBackups\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"CreateBackup\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"RestoreBackup\">"
                              "<arg type=\"s\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>"
                              "<method name=\"DeleteBackup\"><arg type=\"s\" direction=\"in\"/>"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"RestartKeyboard\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"CleanCache\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"ResetUserConfig\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"GetDevMode\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"SetDevMode\">"
                              "<arg type=\"b\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>"
                              "<method name=\"SetSshEnabled\"><arg type=\"b\" direction=\"in\"/>"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"SetSshPort\">"
                              "<arg type=\"i\" direction=\"in\"/><arg type=\"a{sv}\" direction=\"out\"/></method>"
                              "<method name=\"SetSshPassword\"><arg type=\"s\" direction=\"in\"/>"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"GenerateSshPassword\">"
                              "<arg type=\"a{sv}\" direction=\"out\"/></method><method name=\"Wifi\"/>"
                              "<method name=\"Bluetooth\"/><method name=\"ManageBluetooth\"/><method name=\"PairedDevices\"/>"
                              "<method name=\"Internet\"/><method name=\"Airplane\"/><method name=\"Location\"/>"
                              "<method name=\"Display\"/>"
                              "<method name=\"InvokeRemoteAction\"><arg type=\"s\" direction=\"in\"/></method>"
                              "<method name=\"InvokeAppDBus\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/>"
                              "<arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"av\" direction=\"in\"/></method>"
                              "</interface>");
    }
    static QString desktopForService(const QString &service) {
        if (service == "com.jolla.settings") return QStringLiteral("jolla-settings.desktop");
        if (service == "com.jolla.clock") return QStringLiteral("jolla-clock.desktop");
        if (service == "com.jolla.camera") return QStringLiteral("jolla-camera.desktop");
        if (service == "com.jolla.gallery") return QStringLiteral("jolla-gallery.desktop");
        if (service == "org.sailfishos.browser.ui" || service == "org.sailfishos.browser")
            return QStringLiteral("sailfish-browser.desktop");
        if (service == "com.jolla.contacts.ui") return QStringLiteral("jolla-contacts.desktop");
        if (service == "org.sailfishos.Messages") return QStringLiteral("jolla-messages.desktop");
        if (service == "com.jolla.voicecall.ui") return QStringLiteral("voicecall-ui.desktop");
        if (service == "com.jolla.jollastore") return QStringLiteral("store-client.desktop");
        return {};
    }
    static QVariant decodeRemoteArg(const QString &tok) {
        const QByteArray raw = QByteArray::fromBase64(tok.toLatin1());
        if (!raw.isEmpty() && raw.toBase64() == tok.toLatin1()) {
            QDataStream ds(raw);
            QVariant v;
            ds >> v;
            if (ds.status() == QDataStream::Ok && v.isValid()) return v;
        }
        if (tok == "true") return true;
        if (tok == "false") return false;
        if (tok.size() >= 2 && ((tok.startsWith('\'') && tok.endsWith('\'')) || (tok.startsWith('"') && tok.endsWith('"'))))
            return tok.mid(1, tok.size() - 2);
        bool ok = false;
        const int num = tok.toInt(&ok);
        if (ok) return num;
        return tok;
    }
    bool invokeAppDBus(uint callerPid, const QString &service, const QString &path, const QString &iface,
                       const QString &method, const QVariantList &args, const QDBusConnection &bus) {
        if (service == "com.jolla.lipstick.ConnectionSelector") {
            return radio && radio(callerPid, -6);
        }
        const QString desktop = desktopForService(service);
        if (!desktop.isEmpty()) open(desktop);
        auto sendCall = [this, desktop, service, path, iface, method, args, bus]() {
            auto call = QDBusMessage::createMethodCall(service, path, iface, method);
            if (!args.isEmpty()) call.setArguments(args);
            bus.asyncCall(call, 5000);
            if (!desktop.isEmpty() && appPid) {
                const qint64 pid = appPid(desktop);
                if (pid > 0) emitActivatePid(pid, bus);
            }
            fprintf(stderr, "SFOS_APP_DBUS svc=%s method=%s args=%d\n",
                    qPrintable(service), qPrintable(method), args.size());
        };
        if (bus.interface() && bus.interface()->isServiceRegistered(service)) {
            sendCall();
            return true;
        }
        if (desktop.isEmpty()) return false;
        auto attempts = std::make_shared<int>(0);
        auto *timer = new QTimer(this);
        timer->setInterval(120);
        QObject::connect(timer, &QTimer::timeout, this, [timer, attempts, service, bus, sendCall]() {
            (*attempts)++;
            if (bus.interface() && bus.interface()->isServiceRegistered(service)) {
                timer->stop();
                timer->deleteLater();
                sendCall();
                return;
            }
            if (*attempts >= 50) {
                timer->stop();
                timer->deleteLater();
                fprintf(stderr, "SFOS_APP_DBUS_TIMEOUT svc=%s\n", qPrintable(service));
            }
        });
        timer->start();
        return true;
    }
    void emitActivatePid(qint64 pid, const QDBusConnection &bus) const {
        if (pid <= 0) return;
        auto sig = QDBusMessage::createSignal(QStringLiteral("/apps"),
                                              QStringLiteral("org.sailfishos.NativeQuick"),
                                              QStringLiteral("activatePid"));
        sig << int(pid);
        bus.send(sig);
    }
    void openInBrowser(const QString &url, const QDBusConnection &bus) {
        if (!open(QStringLiteral("sailfish-browser.desktop"))) return;
        const qint64 existingPid = appPid ? appPid(QStringLiteral("sailfish-browser.desktop")) : 0;
        if (existingPid > 0) emitActivatePid(existingPid, bus);
        auto attempts = std::make_shared<int>(0);
        auto *timer = new QTimer(this);
        timer->setInterval(150);
        QObject::connect(timer, &QTimer::timeout, this, [this, timer, attempts, url, bus]() {
            (*attempts)++;
            const bool uiReady = bus.interface()
                && bus.interface()->isServiceRegistered(QStringLiteral("org.sailfishos.browser.ui"));
            const bool baseReady = !uiReady && bus.interface()
                && bus.interface()->isServiceRegistered(QStringLiteral("org.sailfishos.browser"));
            if (uiReady || baseReady) {
                timer->stop();
                timer->deleteLater();
                const QString svc = uiReady ? QStringLiteral("org.sailfishos.browser.ui")
                                            : QStringLiteral("org.sailfishos.browser");
                const QString path = uiReady ? QStringLiteral("/ui") : QStringLiteral("/");
                auto call = QDBusMessage::createMethodCall(svc, path, svc, QStringLiteral("openUrl"));
                call << QStringList{url};
                bus.asyncCall(call, 5000);
                const qint64 pid = appPid ? appPid(QStringLiteral("sailfish-browser.desktop")) : 0;
                if (pid > 0) emitActivatePid(pid, bus);
                fprintf(stderr, "SFOS_BROWSER_OPEN_URL=%s svc=%s attempts=%d\n",
                        qPrintable(url), qPrintable(svc), *attempts);
                return;
            }
            if (*attempts >= 55) {
                timer->stop();
                timer->deleteLater();
                fprintf(stderr, "SFOS_BROWSER_OPEN_URL_TIMEOUT=%s\n", qPrintable(url));
            }
        });
        timer->start();
    }
    static double dirSizeBytes(const QString &rootPath) {
        double total = 0;
        QDirIterator it(rootPath, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            const auto fi = it.fileInfo();
            if (!fi.isSymLink()) total += double(fi.size());
        }
        return total;
    }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &bus) override {
        if (message.interface() != "org.sailfishos.NativeQuick") return false;
        const auto method = message.member();
        if (method == "Open" && message.signature() == "s") {
            const QString entry = message.arguments().first().toString();
            if (!open(entry)) return false;
        } else if (method == "OpenUrl" && message.signature() == "s") {
            const QString target = message.arguments().first().toString().trimmed();
            if (target.isEmpty()) return false;
            fprintf(stderr, "SFOS_SUPERVISOR_OPEN_URL=%s\n", qPrintable(target));
            if (target.endsWith(".desktop") || (target.startsWith("file://") && target.endsWith(".desktop"))) {
                const QString local = target.startsWith("file://") ? QUrl(target).toLocalFile() : target;
                open(QFileInfo(local).fileName());
            } else if (target.startsWith("http://", Qt::CaseInsensitive)
                       || target.startsWith("https://", Qt::CaseInsensitive)) {
                openInBrowser(target, bus);
            } else if (target.startsWith("tel:", Qt::CaseInsensitive)) {
                open(QStringLiteral("voicecall-ui.desktop"));
            } else if (target.startsWith("file://", Qt::CaseInsensitive) && target.endsWith(".html", Qt::CaseInsensitive)) {
                openInBrowser(target, bus);
            }
        } else if (method == "GetStorage" && message.arguments().isEmpty()) {
            const QString home = QDir::homePath();
            const QString cachePath = QString::fromUtf8(qgetenv("XDG_CACHE_HOME"));
            message.setDelayedReply(true);
            QDBusMessage pendingMsg = message;
            QDBusConnection conn = bus;
            QPointer<Launcher> self(this);
            std::thread([self, home, cachePath, pendingMsg, conn]() mutable {
                struct statvfs fs;
                double total = 0, avail = 0;
                if (statvfs(QFile::encodeName(home).constData(), &fs) == 0) {
                    total = double(fs.f_blocks) * double(fs.f_frsize);
                    avail = double(fs.f_bavail) * double(fs.f_frsize);
                }
                const double appsBytes = dirSizeBytes(home + "/local-apps");
                const double cacheBytes = cachePath.isEmpty() ? 0.0 : dirSizeBytes(cachePath);
                QVariantMap info;
                info.insert("totalBytes", total);
                info.insert("freeBytes", avail);
                info.insert("usedBytes", qMax(0.0, total - avail));
                info.insert("appsBytes", appsBytes);
                info.insert("cacheBytes", cacheBytes);
                info.insert("homePath", home);
                if (self) {
                    QCoreApplication::postEvent(self.data(),
                        new StorageReplyEvent(pendingMsg.createReply(QVariant::fromValue(info)), conn));
                }
            }).detach();
            return true;
        } else if (method == "GetBackups" && message.arguments().isEmpty()) {
            return bus.send(message.createReply(QVariant::fromValue(collectBackupsInfo())));
        } else if (method == "CreateBackup" && message.arguments().isEmpty()) {
            const QString home = QDir::homePath();
            const QString workDir = QDir::currentPath();
            const QString loader = QDir::current().absoluteFilePath("ld-linux-aarch64.so.1");
            const QString busybox = QDir::current().absoluteFilePath("busybox");
            message.setDelayedReply(true);
            QDBusMessage pendingMsg = message;
            QDBusConnection conn = bus;
            QPointer<Launcher> self(this);
            std::thread([self, home, workDir, loader, busybox, pendingMsg, conn]() mutable {
                const QString bdir = backupDirPath();
                const QString stamp = QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss");
                const QString fileName = "sailfish-backup-" + stamp + ".tar.gz";
                const QString tmpTar = bdir + "/.sailfish-backup-" + stamp + ".tar";
                const QString tmpGz = tmpTar + ".gz";
                const QString finalPath = bdir + "/" + fileName;
                QStringList targets;
                for (const char *rel : {".config", ".local/share", "Documents", "Pictures", "Music", "Videos", "Downloads"}) {
                    if (QFileInfo::exists(home + "/" + rel)) targets.append(QString::fromLatin1(rel));
                }
                bool ok = false;
                QString errMsg;
                if (targets.isEmpty()) {
                    errMsg = QStringLiteral("未找到可备份的用户数据目录");
                } else if (!QFileInfo(busybox).isFile() || !QFileInfo(loader).isFile()) {
                    errMsg = QStringLiteral("缺少内置打包工具");
                } else {
                    auto env = QProcessEnvironment::systemEnvironment();
                    env.insert("LD_LIBRARY_PATH", workDir);
                    QFile::remove(tmpTar);
                    QFile::remove(tmpGz);
                    // Busybox is glibc-dynamically linked so tar -z cannot execvp("gzip") on Android;
                    // run tar -cf and gzip -f as two explicit ld-linux invocations.
                    QProcess tarProc;
                    tarProc.setWorkingDirectory(home);
                    tarProc.setProcessChannelMode(QProcess::MergedChannels);
                    tarProc.setProcessEnvironment(env);
                    QStringList args{"--inhibit-cache", busybox, "tar", "-cf", tmpTar,
                                     "--exclude=.local/share/sailfish-native/backups",
                                     "--exclude=.local/share/sailfish-native/backups/*",
                                     "--exclude=.local/share/Trash",
                                     "--exclude=*.tmp"};
                    args.append(targets);
                    tarProc.start(loader, args);
                    if (tarProc.waitForFinished(120000) && tarProc.exitStatus() == QProcess::NormalExit
                            && tarProc.exitCode() == 0 && QFileInfo(tmpTar).size() > 0) {
                        QProcess gzProc;
                        gzProc.setWorkingDirectory(bdir);
                        gzProc.setProcessChannelMode(QProcess::MergedChannels);
                        gzProc.setProcessEnvironment(env);
                        gzProc.start(loader, {"--inhibit-cache", busybox, "gzip", "-f", tmpTar});
                        if (gzProc.waitForFinished(120000) && gzProc.exitStatus() == QProcess::NormalExit
                                && gzProc.exitCode() == 0 && QFileInfo(tmpGz).size() > 0) {
                            QFile::remove(finalPath);
                            ok = QFile::rename(tmpGz, finalPath);
                            if (!ok) errMsg = QStringLiteral("写入备份文件失败");
                        } else {
                            errMsg = QString::fromUtf8(gzProc.readAllStandardOutput()).trimmed().left(160);
                            if (errMsg.isEmpty()) errMsg = QStringLiteral("压缩失败或超时");
                        }
                    } else {
                        errMsg = QString::fromUtf8(tarProc.readAllStandardOutput()).trimmed().left(160);
                        if (errMsg.isEmpty()) errMsg = QStringLiteral("打包超时或退出码异常");
                    }
                    QFile::remove(tmpTar);
                    QFile::remove(tmpGz);
                }
                QVariantMap res = collectBackupsInfo();
                res.insert("ok", ok);
                res.insert("fileName", ok ? fileName : QString());
                res.insert("error", errMsg);
                fprintf(stderr, "SFOS_BACKUP_CREATE ok=%d file=%s\n", int(ok), qPrintable(fileName));
                if (self) {
                    QCoreApplication::postEvent(self.data(),
                        new StorageReplyEvent(pendingMsg.createReply(QVariant::fromValue(res)), conn));
                }
            }).detach();
            return true;
        } else if (method == "RestoreBackup" && message.signature() == "s") {
            const QString fileName = message.arguments().first().toString().trimmed();
            const QString home = QDir::homePath();
            const QString workDir = QDir::currentPath();
            const QString loader = QDir::current().absoluteFilePath("ld-linux-aarch64.so.1");
            const QString busybox = QDir::current().absoluteFilePath("busybox");
            message.setDelayedReply(true);
            QDBusMessage pendingMsg = message;
            QDBusConnection conn = bus;
            QPointer<Launcher> self(this);
            std::thread([self, fileName, home, workDir, loader, busybox, pendingMsg, conn]() mutable {
                bool ok = false;
                QString errMsg;
                const QString fullPath = backupDirPath() + "/" + fileName;
                if (!isSafeBackupName(fileName) || !QFileInfo(fullPath).isFile()) {
                    errMsg = QStringLiteral("备份文件不存在或文件名无效");
                } else if (!QFileInfo(busybox).isFile() || !QFileInfo(loader).isFile()) {
                    errMsg = QStringLiteral("缺少内置解压工具");
                } else {
                    auto env = QProcessEnvironment::systemEnvironment();
                    env.insert("LD_LIBRARY_PATH", workDir);
                    const QString tmpTar = backupDirPath() + "/.restore-" + QString::number(QDateTime::currentMSecsSinceEpoch()) + ".tar";
                    QFile::remove(tmpTar);
                    QProcess gunzipProc;
                    gunzipProc.setWorkingDirectory(home);
                    gunzipProc.setProcessEnvironment(env);
                    gunzipProc.setStandardOutputFile(tmpTar);
                    gunzipProc.start(loader, {"--inhibit-cache", busybox, "gzip", "-dc", fullPath});
                    if (gunzipProc.waitForFinished(120000) && gunzipProc.exitStatus() == QProcess::NormalExit
                            && gunzipProc.exitCode() == 0 && QFileInfo(tmpTar).size() > 0) {
                        QProcess tarProc;
                        tarProc.setWorkingDirectory(home);
                        tarProc.setProcessChannelMode(QProcess::MergedChannels);
                        tarProc.setProcessEnvironment(env);
                        tarProc.start(loader, {"--inhibit-cache", busybox, "tar", "-xf", tmpTar, "-C", home});
                        if (tarProc.waitForFinished(120000) && tarProc.exitStatus() == QProcess::NormalExit
                                && tarProc.exitCode() == 0) {
                            ok = true;
                        } else {
                            errMsg = QString::fromUtf8(tarProc.readAllStandardOutput()).trimmed().left(160);
                            if (errMsg.isEmpty()) errMsg = QStringLiteral("解包恢复失败");
                        }
                    } else {
                        errMsg = QString::fromUtf8(gunzipProc.readAllStandardError()).trimmed().left(160);
                        if (errMsg.isEmpty()) errMsg = QStringLiteral("解压备份失败");
                    }
                    QFile::remove(tmpTar);
                }
                QVariantMap res = collectBackupsInfo();
                res.insert("ok", ok);
                res.insert("fileName", fileName);
                res.insert("error", errMsg);
                fprintf(stderr, "SFOS_BACKUP_RESTORE ok=%d file=%s\n", int(ok), qPrintable(fileName));
                if (self) {
                    QCoreApplication::postEvent(self.data(),
                        new StorageReplyEvent(pendingMsg.createReply(QVariant::fromValue(res)), conn));
                }
            }).detach();
            return true;
        } else if (method == "DeleteBackup" && message.signature() == "s") {
            const QString fileName = message.arguments().first().toString().trimmed();
            bool ok = false;
            if (isSafeBackupName(fileName)) ok = QFile::remove(backupDirPath() + "/" + fileName);
            QVariantMap res = collectBackupsInfo();
            res.insert("ok", ok);
            return bus.send(message.createReply(QVariant::fromValue(res)));
        } else if (method == "RestartKeyboard" && message.arguments().isEmpty()) {
            restartMaliitKeyboard();
            QVariantMap res;
            res.insert("ok", true);
            return bus.send(message.createReply(QVariant::fromValue(res)));
        } else if (method == "CleanCache" && message.arguments().isEmpty()) {
            const QString cachePath = QString::fromUtf8(qgetenv("XDG_CACHE_HOME"));
            const QString curWorkName = QFileInfo(QDir::currentPath()).fileName();
            message.setDelayedReply(true);
            QDBusMessage pendingMsg = message;
            QDBusConnection conn = bus;
            QPointer<Launcher> self(this);
            std::thread([self, cachePath, curWorkName, pendingMsg, conn]() mutable {
                double freed = 0;
                if (!cachePath.isEmpty()) {
                    QDir cdir(cachePath);
                    const QFileInfoList entries = cdir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
                    for (const auto &fi : entries) {
                        const QString name = fi.fileName();
                        if (name == curWorkName || name.startsWith("desktop-assets-") || name == "mesa-shader-cache")
                            continue;
                        if (fi.isDir() && !fi.isSymLink()) {
                            freed += dirSizeBytes(fi.absoluteFilePath());
                            QDir(fi.absoluteFilePath()).removeRecursively();
                        } else {
                            freed += double(fi.size());
                            QFile::remove(fi.absoluteFilePath());
                        }
                    }
                }
                QVariantMap res;
                res.insert("ok", true);
                res.insert("freedBytes", freed);
                fprintf(stderr, "SFOS_CLEAN_CACHE freed=%.0f\n", freed);
                if (self) {
                    QCoreApplication::postEvent(self.data(),
                        new StorageReplyEvent(pendingMsg.createReply(QVariant::fromValue(res)), conn));
                }
            }).detach();
            return true;
        } else if (method == "ResetUserConfig" && message.arguments().isEmpty()) {
            const QString home = QDir::homePath();
            QDir(home + "/.config/dconf").removeRecursively();
            QDir(home + "/.config/lipstick").removeRecursively();
            QDir(home + "/.config/nemomobile").removeRecursively();
            QFile::remove(home + "/.local/share/sailfish-native/locale.conf");
            QVariantMap res;
            res.insert("ok", true);
            fprintf(stderr, "SFOS_RESET_USER_CONFIG=done\n");
            return bus.send(message.createReply(QVariant::fromValue(res)));
        } else if (method == "GetDevMode" && message.arguments().isEmpty()) {
            return bus.send(message.createReply(QVariant::fromValue(devModeInfo())));
        } else if (method == "SetDevMode" && message.signature() == "b") {
            devModeEnabled = message.arguments().first().toBool();
            writeSmallFile(devStateDir() + "/devmode-enabled", devModeEnabled ? "1\n" : "0\n");
            if (!devModeEnabled) {
                sshEnabled = false;
                writeSmallFile(devStateDir() + "/ssh-enabled", "0\n");
            }
            syncSshd();
            fprintf(stderr, "SFOS_DEVMODE=%d\n", int(devModeEnabled));
            return bus.send(message.createReply(QVariant::fromValue(devModeInfo())));
        } else if (method == "SetSshEnabled" && message.signature() == "b") {
            sshEnabled = devModeEnabled && message.arguments().first().toBool();
            writeSmallFile(devStateDir() + "/ssh-enabled", sshEnabled ? "1\n" : "0\n");
            syncSshd();
            return bus.send(message.createReply(QVariant::fromValue(devModeInfo())));
        } else if (method == "SetSshPort" && message.signature() == "i") {
            const int port = message.arguments().first().toInt();
            if (port >= 1025 && port <= 65535) {
                sshPort = port;
                writeSmallFile(devStateDir() + "/ssh-port", QByteArray::number(sshPort) + "\n");
                if (devModeEnabled && sshEnabled) syncSshd();
            }
            return bus.send(message.createReply(QVariant::fromValue(devModeInfo())));
        } else if (method == "SetSshPassword" && message.signature() == "s") {
            const QString pw = message.arguments().first().toString();
            const QString path = devStateDir() + "/ssh-password";
            if (pw.isEmpty()) QFile::remove(path);
            else writeSmallFile(path, pw.toUtf8() + "\n", true);
            return bus.send(message.createReply(QVariant::fromValue(devModeInfo())));
        } else if (method == "GenerateSshPassword" && message.arguments().isEmpty()) {
            const QString pw = generateRandomPassword();
            writeSmallFile(devStateDir() + "/ssh-password", pw.toUtf8() + "\n", true);
            return bus.send(message.createReply(QVariant::fromValue(devModeInfo(pw))));
        } else if (method == "SetLocale" && message.signature() == "s") {
            const QString loc = message.arguments().first().toString().trimmed();
            static const QRegularExpression locRe("\\A[A-Za-z0-9_@.-]{2,32}\\z");
            if (!locRe.match(loc).hasMatch()) return false;
            const QByteArray body = "LANG=" + loc.toUtf8() + "\n";
            const QString dir = QDir::homePath() + "/.local/share/sailfish-native";
            QDir().mkpath(dir);
            QFile pf(dir + "/locale.conf");
            if (pf.open(QIODevice::WriteOnly | QIODevice::Truncate)) pf.write(body);
            QFile ef("etc/locale.conf");
            if (ef.open(QIODevice::WriteOnly | QIODevice::Truncate)) ef.write(body);
            fprintf(stderr, "SFOS_SET_LOCALE=%s\n", qPrintable(loc));
        } else if (method == "InvokeRemoteAction" && message.signature() == "s") {
            const QString raw = message.arguments().first().toString().trimmed();
            const QStringList parts = raw.split(QRegularExpression("\\s+"), QString::SkipEmptyParts);
            if (parts.size() < 4) return false;
            const QString svc = parts.at(0), path = parts.at(1), iface = parts.at(2), meth = parts.at(3);
            QVariantList args;
            for (int i = 4; i < parts.size(); ++i) args.append(decodeRemoteArg(parts.at(i)));
            if (svc == "com.jolla.camera" && meth == "showFrontViewfinder" && args.isEmpty()) args.append(true);
            const auto pid = bus.interface()->servicePid(message.service());
            invokeAppDBus(pid.isValid() ? pid.value() : 0u, svc, path, iface, meth, args, bus);
        } else if (method == "InvokeAppDBus" && message.signature() == "ssssav") {
            const QString svc = message.arguments().at(0).toString();
            const QString path = message.arguments().at(1).toString();
            const QString iface = message.arguments().at(2).toString();
            const QString meth = message.arguments().at(3).toString();
            QVariantList args;
            const QDBusArgument dbusArgs = message.arguments().at(4).value<QDBusArgument>();
            if (dbusArgs.currentType() == QDBusArgument::ArrayType) {
                dbusArgs.beginArray();
                while (!dbusArgs.atEnd()) {
                    QDBusVariant dv;
                    dbusArgs >> dv;
                    args.append(dv.variant());
                }
                dbusArgs.endArray();
            }
            const auto pid = bus.interface()->servicePid(message.service());
            invokeAppDBus(pid.isValid() ? pid.value() : 0u, svc, path, iface, meth, args, bus);
        } else if (message.arguments().isEmpty()) {
            static const QMap<QString, int> requests{{"Wifi", -2}, {"Bluetooth", -3}, {"ManageBluetooth", -4},
                                                      {"PairedDevices", -5}, {"Internet", -6}, {"Airplane", -7},
                                                      {"Location", -8}, {"Display", -9}};
            if (!requests.contains(method)) return false;
            const auto pid = bus.interface()->servicePid(message.service());
            if (!pid.isValid() || !radio(pid.value(), requests.value(method))) return false;
        } else return false;
        return !message.isReplyRequired() || bus.send(message.createReply());
    }
};
#endif

void configureCommands() {
    const auto dir = QDir::current();
    if (dir.absolutePath().contains('\'')) qFatal("Invalid runtime path");
    auto replace = [](const QString &path, const QByteArray &from, const QByteArray &to, int expected = 1) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) qFatal("Could not open %s", qPrintable(path));
        auto bytes = file.readAll();
        file.close();
        if (bytes.count(from) != expected) qFatal("Unexpected desktop data: %s", qPrintable(path));
        bytes.replace(from, to);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(bytes) != bytes.size() || !file.flush())
            qFatal("Could not configure %s", qPrintable(path));
    };
    const QString home = "usr/share/lipstick-jolla-home-qt5/";
    const int gestureInset = qBound(0, qgetenv("SFOS_GESTURE_INSET").toInt(), qgetenv("SFOS_HEIGHT").toInt() / 8);
    if (gestureInset) {
        // Start a Sailfish swipe just inside Android's mandatory gesture region, without blocking system navigation.
        replace(home + "compositor.qml", "PeekFilter.boundaryHeight: peekFilterConfigs.boundaryHeight",
                "PeekFilter.boundaryHeight: peekFilterConfigs.boundaryHeight + " + QByteArray::number(gestureInset));
        replace(home + "compositor.qml", "PeekFilter.keyboardBoundaryHeight: peekFilterConfigs.keyboardBoundaryHeight",
                "PeekFilter.keyboardBoundaryHeight: peekFilterConfigs.keyboardBoundaryHeight + " + QByteArray::number(gestureInset));
    }
    // Cutouts and rounded corners are configured natively via /desktop/sailfish/silica/{cutouts,rounded_corners} in dconf.
    // Show Silica's own pressed state on touch-down; keep its drag cancellation and release handling.
    replace("usr/lib64/qt5/qml/Sailfish/Silica/BackgroundItem.qml",
            "property bool _pressEffectDelay: true", "property bool _pressEffectDelay: false");
    // The original fade stops at the gesture threshold. Only the visual follows the rest of the drag.
    const QString lock = home + "lockscreen/LockItem.qml";
    replace(lock, "property real peekOffset: clock.followPeekPosition", R"qml(
            readonly property real dragProgress: lockScreen.panning && clock.followPeekPosition
                ? 1 - Math.pow(1 - Math.min(1, Math.abs(lockScreen.absoluteProgress) / Math.max(1, lockScreen.width)), 2)
                : lockScreen.progress
            property real peekOffset: clock.followPeekPosition)qml");
    replace(lock, "? lockScreen.progress * (lockItem.contentTopMargin", "? dragProgress * (lockItem.contentTopMargin");
    replace(lock, ": lockScreen.progress)", ": dragProgress)");
    // Respect Settings > Gestures for the timed hint as well as the existing first-use hints.
    replace(home + "main.qml", "id: hintTimer", R"qml(id: hintTimer
            property ConfigurationValue showHints: ConfigurationValue {
                key: "/desktop/sailfish/silica/hints_enabled"
                defaultValue: true
            })qml");
    replace(home + "main.qml", "hintTimer.start()", "if (hintTimer.showHints.value) hintTimer.start()");
    // Enable native landscape rotation for Home screen, Switcher, App Launcher, TopMenu, and LockScreen.
    replace(home + "main.qml",
            "key: \"/desktop/lipstick-jolla-home/allow_homescreen_rotation\"\n        defaultValue: false",
            "key: \"/desktop/lipstick-jolla-home/allow_homescreen_rotation\"\n        defaultValue: true");
    replace(home + "lockscreen/LockScreen.qml",
            "key: \"/desktop/lipstick-jolla-home/allow_homescreen_rotation\"\n        defaultValue: false",
            "key: \"/desktop/lipstick-jolla-home/allow_homescreen_rotation\"\n        defaultValue: true");
    // Lipstick matches the first executable, not the arguments following the glibc loader.
    auto bind = [&dir](const QString &binary) {
        const auto command = commandFor(binary);
        if (!QFile::link(dir.absoluteFilePath("ld-linux-aarch64.so.1"), command.first()))
            qFatal("Could not bind launcher for %s", qPrintable(binary));
        return command.join(' ').toUtf8();
    };
    replace(home + "layers/AppLayer.qml", "'/usr/bin/jolla-startupwizard'", "'" + bind("jolla-startupwizard") + "'");
    // Accounts are configured from Settings or Store; keep first-boot wizard non-blocking.
    replace("usr/share/jolla-startupwizard/main.qml", "return _createStoreAccountPage()", "return root._pageAfterAccountSetup");
    for (const auto &app : bundled)
        replace(QString("usr/share/applications/%1.desktop").arg(app.binary), QByteArray("Exec=") + app.original,
                "Exec=" + bind(app.binary));
    for (const auto &app : optionalApps) {
        if (localApps().contains(app.binary)) continue;
        const QString desktop = QString("usr/share/applications/%1.desktop").arg(app.binary);
        if (!QFileInfo(desktop).isFile() || !QFileInfo(app.binary).isFile()) continue;
        replace(desktop, QByteArray("Exec=") + app.original, "Exec=" + bind(app.binary));
    }
    for (auto it = localApps().cbegin(); it != localApps().cend(); ++it) {
        const QString desktop = QString("usr/share/applications/%1.desktop").arg(it.key());
        if (!QFileInfo(desktop).isFile() || !QFileInfo(it.key()).isFile()) continue;
        QFile file(desktop);
        if (!file.open(QIODevice::ReadOnly)) qFatal("Could not open %s", qPrintable(desktop));
        QString text = QString::fromUtf8(file.readAll());
        file.close();
        const QRegularExpression execRe("(?m)^Exec=[^\\r\\n]*");
        if (!execRe.match(text).hasMatch()) qFatal("Missing Exec= in %s", qPrintable(desktop));
        const QString replacement = "Exec=" + QString::fromUtf8(bind(it.key()));
        text.replace(execRe, replacement);
        const QByteArray out = text.toUtf8();
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(out) != out.size() || !file.flush())
            qFatal("Could not configure %s", qPrintable(desktop));
    }
    replace(home + "compositor.qml", "function launch(item, arguments) {\n        launchManager.launch(item, arguments || [])", R"qml(
    property QtObject androidApps: NemoDBus.DBusInterface {
        service: "org.sailfishos.NativeQuick"
        path: "/apps"
        iface: "org.sailfishos.NativeQuick"
        signalsEnabled: true
        function activatePid(pid) {
            if (!pid || !Desktop.instance || !Desktop.instance.switcher) return
            var sm = Desktop.instance.switcher.model
            for (var i = 0; i < sm.itemCount; i++) {
                var wid = sm.windowId(i)
                var w = Lipstick.compositor.windowForId(wid)
                if (w && w.processId === pid) {
                    Lipstick.compositor.goToApplication(wid)
                    return
                }
            }
        }
        function goToSwitcher() {
            if (!Lipstick.compositor) return
            if (Lipstick.compositor.launcherLayer) Lipstick.compositor.launcherLayer.hide()
            if (Lipstick.compositor.homeLayer && Lipstick.compositor.homeLayer.switcher) {
                Lipstick.compositor.homeLayer.lastActiveLayer = Lipstick.compositor.homeLayer.switcher
                Lipstick.compositor.homeLayer.setCurrentItem(Lipstick.compositor.homeLayer.switcher, false)
            }
            Lipstick.compositor.goToSwitcher(true)
        }
    }
    function launch(item, arguments) {
        if (item && (!arguments || !arguments.length)) {
            androidApps.call("Open", [item.filePath.split('/').pop()], function() {
                if (!item || item.isLaunching || !Desktop.instance) return
                item.isLaunching = true
                Desktop.instance.switcher.activateWindowFor(item)
            })
        })qml");
    replace(home + "compositor.qml",
            "function invokeRemoteAction(remoteAction, trusted) {\n        launchManager.invokeRemoteAction(remoteAction, trusted)\n    }",
            R"qml(function invokeRemoteAction(remoteAction, trusted) {
        if (remoteAction && String(remoteAction).length > 0) {
            var s = String(remoteAction).trim()
            var svc = s.split(/\s+/)[0]
            if (svc === "com.jolla.lipstick.ConnectionSelector"
                    || svc === "com.jolla.clock" || svc === "com.jolla.camera"
                    || svc === "com.jolla.settings" || svc === "com.jolla.gallery"
                    || svc === "org.sailfishos.browser.ui" || svc === "org.sailfishos.browser") {
                if (Lipstick.compositor.topMenuLayer && Lipstick.compositor.topMenuLayer.exposed) {
                    Lipstick.compositor.topMenuLayer.hide()
                }
                androidApps.call("InvokeRemoteAction", [s])
                return
            }
        }
        launchManager.invokeRemoteAction(remoteAction, trusted)
    })qml");
    replace(home + "compositor.qml",
            "function invokeDBusMethod(service, path, iface, method, arguments) {\n        launchManager.invokeDBusMethod(service, path, iface, method, arguments || [])\n    }",
            R"qml(function invokeDBusMethod(service, path, iface, method, arguments) {
        if (service === "com.jolla.lipstick.ConnectionSelector"
                || service === "com.jolla.clock" || service === "com.jolla.camera"
                || service === "com.jolla.settings" || service === "com.jolla.gallery"
                || service === "org.sailfishos.browser.ui" || service === "org.sailfishos.browser") {
            if (Lipstick.compositor.topMenuLayer && Lipstick.compositor.topMenuLayer.exposed) {
                Lipstick.compositor.topMenuLayer.hide()
            }
            androidApps.typedCall("InvokeAppDBus", [
                { "type": "s", "value": String(service) },
                { "type": "s", "value": String(path) },
                { "type": "s", "value": String(iface) },
                { "type": "s", "value": String(method) },
                { "type": "av", "value": arguments || [] }
            ])
            return
        }
        launchManager.invokeDBusMethod(service, path, iface, method, arguments || [])
    })qml");
    replace(home + "launcher/LauncherGrid.qml", "id: launcherIcon\n",
            "id: launcherIcon\n            size: Math.min(Theme.iconSizeLauncher, Math.floor(gridview.cellWidth * 0.7))\n");
    // Silica resolves dotted page names to system paths. Qt probes their sibling types outside the file engine.
    const auto rootUrl = QUrl::fromLocalFile(dir.absolutePath()).toEncoded();
    const QString stack = "usr/lib64/qt5/qml/Sailfish/Silica/PageStack.qml";
    replace(stack, "source = root.resolveImportPage(source)",
            "source = root.resolveImportPage(source)\n"
            "var pageUrl = String(source), base = '/usr/lib64/qt5/qml/'\n"
            "if (pageUrl.indexOf('file://' + base) === 0 || pageUrl.indexOf(base) === 0)\n"
            "    source = '" + rootUrl + "' + pageUrl.slice(pageUrl.indexOf(base))");
    if (qEnvironmentVariableIsSet("SFOS_TRACE_TIMERS")) {
        // Timestamp actual Silica blink and wall-clock signals, not an assumed idle cutoff.
        replace("usr/lib64/qt5/qml/Sailfish/Silica/private/Cursor.qml", "onTriggered: toggled = !toggled",
                R"qml(onTriggered: { toggled = !toggled; console.warn("\nSFOS_CURSOR_TICK") })qml");
        replace("usr/share/jolla-clock/pages/main/Clock.qml", "time: wallClock.time",
                R"qml(time: wallClock.time
    onTimeChanged: if (Qt.application.active) console.warn("\nSFOS_CLOCK_TICK"))qml");
        replace(home + "statusarea/StatusArea.qml", "id: clock\n",
                R"qml(id: clock
                onTextChanged: if (visible && updatesEnabled) console.warn("\nSFOS_STATUS_TICK")
)qml");
    }
    if (qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS")) {
        const QString web = "usr/share/sailfish-browser/shared/WebView.qml";
        replace(web, "onLoadedChanged: {", R"qml(onLoadedChanged: {
                if (loaded) console.warn("\nSFOS_WEB_LOADED", domContentLoaded, painted, throttlePainting))qml");
        replace(web, "onAfterRendering: {", R"qml(onAfterRendering: {
                if (frameCounter < 3) console.warn("\nSFOS_WEB_COMPOSITE", frameCounter, painted))qml");
    }
    // Fade in alongside Silica's 200 ms panel resize, rather than leaving the keyboard invisible until it ends.
    replace("usr/lib64/maliit/plugins/jolla-keyboard.qml", "PauseAnimation { duration: 200 }", "");
    // Compile both pages without creating a contact. Silica prepares the post-save page at the end of the slide.
    const auto contacts = rootUrl + "/usr/lib64/qt5/qml/Sailfish/Contacts/";
    replace("usr/share/jolla-contacts/pages/ContactsListPage.qml", "property Person selectedContact",
            "property Person selectedContact\n"
            "    readonly property var editorType: Qt.createComponent('" + contacts + "ContactEditorDialog.qml', Component.Asynchronous)\n"
            "    readonly property var cardType: Qt.createComponent('" + contacts + "ContactCardPostSavePage.qml', Component.Asynchronous)");
    // Incubate a new editor during the transition. Only the loaded, bound page can receive keyboard focus.
    replace(stack, "focus: status === PageStatus.Active && pageLoader.status === Private.AnimatedLoader.Ready", R"qml(
            readonly property bool creatingContact: asyncLoad && source === 'Sailfish.Contacts.ContactEditorDialog'
                && properties && properties.subject && properties.subject.id === 0
            focus: pageLoader.status === Private.AnimatedLoader.Ready && (status === PageStatus.Active
                || (creatingContact && status === PageStatus.Activating && page && !!page.subject)))qml");
    replace(stack, "pageLoader.load(source, \"\", properties)",
            "if (container.creatingContact) pageLoader.asynchronous = true\n                pageLoader.load(source, \"\", properties)");
    // Dim as soon as a pull-down is fully open, unless an action is selected for release.
    replace("usr/lib64/qt5/qml/Sailfish/Silica/private/PulleyMenuBase.qml",
            "when: active && _atFinalPosition && !flickable.dragging && !_quickSelected",
            "when: active && _atFinalPosition && (!flickable.dragging || (_isPullDownMenu && !menuItem)) && !_quickSelected");
    replace("usr/share/jolla-clock/pages/MainPage.qml", "model: [timerView, alarmView, stopwatchView]",
            "cacheSize: 3\n        model: [timerView, alarmView, stopwatchView]");
    // Fade the passive scroll indicator continuously over the same 300 + 400 ms. Keep explicit holds for interactive scrollbars.
    const QString scroll = "usr/lib64/qt5/qml/Sailfish/Silica/private/VerticalScrollBase.qml";
    replace(scroll, "property int hideInterval: 300", "property int hideInterval: 0");
    replace(scroll, "Behavior on opacity { FadeAnimation { duration: 400 } }", R"qml(Behavior on opacity {
        FadeAnimation {
            readonly property bool fadingOut: root.hideInterval === 0 && !timer.moving && !root.highlighted
            duration: fadingOut ? 700 : 400
            easing.type: fadingOut ? Easing.Linear : Easing.InOutQuad
        }
    })qml");
    // Camera2 publishes the final file itself. Never ask Jolla's storage manager to move it a second time.
    // Without an in-call proxy the main window, not an inactive call cover, must own the launcher entry.
    replace("usr/share/voicecall-ui-jolla/main.qml", "_coverIsPrimaryWindow: true", "_coverIsPrimaryWindow: false");
    // The guest has no transport, even for emergencies. Never suggest dialing through it.
    replace("usr/share/voicecall-ui-jolla/pages/MainPage.qml", "return qsTrId(\"voicecall-la-no_user_permission\")",
            "return '此处无法拨打电话，紧急呼叫请使用 Android 电话应用'");
    const QString capture = "usr/lib64/qt5/qml/com/jolla/camera/capture/CaptureView.qml";
    replace(capture, "videoRecorder.outputLocation = Settings.videoCapturePath(\"mp4\")", "videoRecorder.outputLocation = ''");
    replace(capture, "Settings.completeCapture(videoRecorder.outputLocation)", "videoRecorder.actualLocation");
    const QString overlay = "usr/lib64/qt5/qml/com/jolla/camera/capture/CaptureOverlay.qml";
    replace(overlay, "import QtMultimedia 5.4", "import QtMultimedia 5.4\nimport Sailfish.Native 1.0");
    replace(overlay, "id: settingsOverlay", R"qml(id: settingsOverlay
    CameraStorage { id: recordingStorage }
    property real maxVideoBytes: recordingStorage.available())qml");
    replace(overlay, "Settings.storageMaxFileSize", "maxVideoBytes");
    replace(overlay, "Settings.refreshMaxFileSize()", "maxVideoBytes = recordingStorage.available()");
    replace(overlay, "_startTime = clock.time", "_startTime = clock.time\n                maxVideoBytes = recordingStorage.available()");
    // Give only the thumbnail delegates a session-local JPEG. Playback and file actions keep the original URL.
    const QByteArray cameraVideo = R"qml(/^file:.*\/Videos\/Camera\/[0-9]{8}_[0-9]{6}_[0-9]{3}\.mp4$/)qml";
    auto poster = [&](const QString &path, const QByteArray &item) {
        const QByteArray url = item + (item == "model" ? ".url" : ".source");
        const QByteArray type = item + ".mimeType";
        replace(path, "source: " + url + "\n" + (item == "model" ? "            " : "        ") + "mimeType: " + type,
                "readonly property bool localVideo: " + type + " === 'video/mp4' && " + cameraVideo + ".test(String(" + url + "))\n"
                "        source: localVideo ? '" + rootUrl + "/' + String(" + url + ").split('/').pop() + '.jpg' : " + url + "\n"
                "        mimeType: localVideo ? 'image/jpeg' : " + type);
    };
    poster("usr/share/jolla-gallery/pages/GalleryMediaIcon.qml", "model");
    poster("usr/lib64/qt5/qml/Sailfish/Gallery/ThumbnailImage.qml", "thumbnailBase");
    poster("usr/lib64/qt5/qml/Sailfish/Gallery/VideoPoster.qml", "root");
    // Prepare only the selected full-screen clip. Keep its poster until playback, without starting audio.
    const QString viewer = "usr/share/jolla-gallery/pages/FlickableImageView.qml";
    replace(viewer, "property bool autoPlay", "property bool autoPlay\n"
            "    readonly property bool privateVideo: !!currentItem && !currentItem.isImage && "
            + cameraVideo + ".test(String(currentItem.source))");
    replace(viewer, "active: false", "active: root.privateVideo && !root.moving && Qt.application.active");
    replace(viewer, "autoPlay: root.autoPlay", "autoPlay: root.autoPlay\n                autoLoad: root.privateVideo");
    replace(viewer, "loaded: player && player.loaded",
            "loaded: player && player.loaded && player.playbackState !== MediaPlayer.StoppedState");
    // The Android device has no Sailfish hardware profile. Let the real battery reading determine visibility.
    replace("usr/lib64/qt5/qml/Sailfish/Lipstick/BatteryStatusIndicator.qml",
            "visible: deviceInfo.hasFeature(DeviceInfo.FeatureBattery)", "visible: batteryStatus.chargePercentage >= 0");
    const QByteArray hostRadio = R"qml(
    DBusInterface {
        id: hostRadio
        service: "org.sailfishos.NativeQuick"
        path: "/apps"
        iface: "org.sailfishos.NativeQuick"
    })qml";
    const QString bluetooth = "usr/share/jolla-settings/pages/bluetooth/bluetoothSettings.qml";
    replace(bluetooth, "id: root", "id: root" + hostRadio + R"qml(
    readonly property bool _zh: Qt.locale().name.indexOf("zh") === 0)qml");
    replace(bluetooth, "id: bluetoothSwitch", R"qml(id: bluetoothSwitch
                description: root._bluetoothManager.adapters.length
                    ? (root._zh ? "由 Android 系统管理" : "Managed by Android")
                    : (root._zh ? "点击以授权 Android 附近设备权限" : "Tap to allow Nearby devices in Android"))qml");
    replace(bluetooth, "btTech.powered = !btTech.powered\n                    busy = true", "hostRadio.call('Bluetooth', [])");
    // Android owns discovery, pairing, visibility and profile connections. Keep the original picker read-only.
    replace(bluetooth, "            IconTextSwitch {", R"qml(            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                text: root._zh ? "在 Android 中配对或管理" : "Pair or manage in Android"
                enabled: !disabledByMdmBanner.active
                onClicked: hostRadio.call('ManageBluetooth', [])
            }
            IconTextSwitch {)qml");
    replace(bluetooth, "id: deviceNameField", "id: deviceNameField\n                visible: false\n                height: 0\n                enabled: false");
    replace(bluetooth, "text: adapter ? (adapter.name ? adapter.name\n                                              : adapter.name = deviceInfo.prettyName)\n                              : \"\"", "text: ''");
    replace(bluetooth, "id: discoverableCombo", "id: discoverableCombo\n                visible: false\n                height: 0");
    replace(bluetooth, "            BluetoothDevicePicker {", R"qml(            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                text: root._zh ? "显示已配对设备" : "Show paired devices"
                enabled: !disabledByMdmBanner.active
                onClicked: hostRadio.call('PairedDevices', [])
            }
            BluetoothDevicePicker {)qml");
    replace(bluetooth, "id: devicePicker", "id: devicePicker\n                openMenuOnPressAndHold: false");
    replace(bluetooth, "                        adapter.startDiscovery()", "                        hostRadio.call('ManageBluetooth', [])");
    replace(bluetooth, "deviceObj.disconnectFromDevice()", "hostRadio.call('ManageBluetooth', [])");
    replace(bluetooth, "root._connectToDevice(deviceObj)", "hostRadio.call('ManageBluetooth', [])");
    replace("usr/lib64/qt5/qml/Sailfish/Bluetooth/BluetoothDeviceColumnView.qml", "text: model.FriendlyName",
            "textFormat: Text.PlainText\n                text: model.FriendlyName");
    // Settings hides its built-in mobile path without an oFono modem. Keep the page, toggle and links together.
    const QByteArray mobileKey = "system_settings/connectivity/mobile", androidKey = "system_settings/connectivity/androidcellular";
    replace("usr/share/jolla-settings/entries/mobile.json", mobileKey, androidKey, 3);
    replace(home + "statusarea/MobileDataStatus.qml", mobileKey, androidKey);
    replace("usr/lib64/qt5/qml/Sailfish/Settings/Networking/SimDependentSettingsToggle.qml", mobileKey, androidKey);
    // Android owns the SIMs. Report the real data route instead of claiming that no SIM is installed.
    const QString mobile = "usr/share/jolla-settings/pages/mobile/mainpage.qml";
    replace(mobile, "import Connman 0.2", "import Connman 0.2\nimport Nemo.DBus 2.0");
    replace(mobile, ": undefined", ": null");
    replace(mobile, "id: root", "id: root" + hostRadio + R"qml(
    NetworkManager { id: androidNetwork }
    NetworkTechnology { id: cell; path: Connman.cellularTechnologyPath }
    readonly property bool hostModems: !modemManager.availableModems || modemManager.availableModems.length === 0
    readonly property bool mobileDefault: !!androidNetwork.defaultRoute && androidNetwork.defaultRoute.type === 'cellular'
    readonly property bool _zh: Qt.locale().name.indexOf("zh") === 0)qml");
    replace(mobile, "contentHeight: content.height", "contentHeight: root.hostModems ? mobileStatus.height : content.height");
    replace(mobile, "visible: true", "visible: !root.hostModems");
    replace(mobile, "id: mainPlaceholder", "id: mainPlaceholder\n            visible: !root.hostModems");
    replace(mobile, "id: content", "id: content\n            visible: !root.hostModems");
    replace(mobile, "        SimViewPlaceholder {", R"qml(        Column {
            id: mobileStatus
            visible: root.hostModems
            width: parent.width
            spacing: Theme.paddingLarge
            PageHeader { title: qsTrId("settings_network-he-mobile_network") }
            InfoLabel {
                text: root.mobileDefault ? (androidNetwork.globalState === NetworkManager.OnlineState
                    ? (root._zh ? "当前默认通过移动数据连接互联网" : "Mobile data is the default Internet connection")
                    : (root._zh ? "移动数据为默认路由，尚未验证互联网连通性" : "Mobile data is the default route, Internet access not validated"))
                    : cell.available && cell.connected
                    ? (root._zh ? "移动数据可用，当前未作为默认连接" : "Mobile data available, not the default connection")
                    : (root._zh ? "Android 宿主未报告已连接的移动数据网络" : "No validated mobile data connection reported by Android")
            }
            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                text: root._zh ? "打开 Android 网络设置" : "Internet settings in Android"
                enabled: AccessPolicy.mobileNetworkSettingsEnabled
                onClicked: hostRadio.call('Internet', [])
            }
        }
        SimViewPlaceholder {)qml");
    const QString wlan = "usr/share/jolla-settings/pages/wlan/mainpage.qml";
    replace(wlan, "id: mainPage", "id: mainPage\n    NetworkManager { id: androidNetwork }" + hostRadio);
    replace(wlan, "wifiTechnology.powered = !wifiTechnology.powered", "hostRadio.call('Wifi', [])");
    replace(wlan, "call('openConnectionNow', 'wifi')", "hostRadio.call('Wifi', [])");
    // The current route is not a saved Sailfish credential. Show it instead of the empty-list connection hint.
    replace(wlan, "text: qsTrId(\"settings_network-ph-connect\")", R"qml(text: {
                var route = androidNetwork.connectedWifi
                if (!route) return qsTrId("settings_network-ph-connect")
                var label = route.serviceState === NetworkService.OnlineState
                        ? qsTrId("settings_network-la-connected_state") : qsTrId("settings_network-la-limited_state")
                return label + "\n" + route.name
            })qml");
    // Link TopMenu quick toggles & sliders directly to Android system settings and bridges.
    const QString wlanSw = "usr/share/jolla-settings/pages/wlan/WlanSwitch.qml";
    replace(wlanSw, "id: wifiSwitch", "id: wifiSwitch" + hostRadio);
    replace(wlanSw,
            "var powered = !checked\n            wifiTechnology.powered = powered\n\n"
            "            if (powered && connDialogConfig.rise) {\n"
            "                selectorTimer.restart()\n            } else {\n"
            "                selectorTimer.stop()\n            }",
            "hostRadio.call('Wifi', [])");
    replace(wlanSw, "onClicked: connectionSelector.openConnection()", "onClicked: hostRadio.call('Internet', [])");

    const QString btSw = "usr/share/jolla-settings/pages/bluetooth/EnableSwitch.qml";
    replace(btSw, "id: pwrSwitch", "id: pwrSwitch" + hostRadio);
    replace(btSw, "btTech.powered = !btTech.powered\n        busy = true", "hostRadio.call('Bluetooth', [])");
    replace(btSw, "onClicked: settingsApp.call(\"findBluetoothDevices\")", "onClicked: hostRadio.call('ManageBluetooth', [])");

    const QString flightSw = "usr/share/jolla-settings/pages/flight/EnableSwitch.qml";
    replace(flightSw, "import com.jolla.settings 1.0", "import com.jolla.settings 1.0\nimport Nemo.DBus 2.0");
    replace(flightSw, "id: root", "id: root" + hostRadio);
    replace(flightSw, "busy = true\n            flightMode.setActive(!checked)", "hostRadio.call('Airplane', [])");

    const QString flightPg = "usr/share/jolla-settings/pages/flight/flightpage.qml";
    replace(flightPg, "import com.jolla.settings 1.0", "import com.jolla.settings 1.0\nimport Nemo.DBus 2.0");
    replace(flightPg, "id: root", "id: root" + hostRadio);
    replace(flightPg, "busy = true\n                flightMode.setActive(!flightSwitch.checked)", "hostRadio.call('Airplane', [])");

    const QString locSw = "usr/share/jolla-settings/pages/gps_and_location/LocationSwitch.qml";
    replace(locSw, "import com.jolla.settings.system 1.0",
            "import com.jolla.settings.system 1.0\nimport Connman 0.2\nimport Nemo.DBus 2.0");
    replace(locSw, "checked: locationSettings.locationEnabled",
            "checked: gpsTech.powered" + hostRadio + "\n    NetworkTechnology { id: gpsTech; path: '/net/connman/technology/gps' }");
    replace(locSw,
            "var newState = !checked\n            locationSettings.locationEnabled = newState\n\n"
            "            // allow to exit gps flight mode if location is explicitly enabled, see location.qml\n"
            "            if (newState && locationSettings.gpsEnabled) {\n"
            "                locationSettings.gpsFlightMode = false\n            }",
            "hostRadio.call('Location', [])");

    const QString locPg = "usr/share/jolla-settings/pages/gps_and_location/location.qml";
    replace(locPg, "import com.jolla.settings 1.0",
            "import com.jolla.settings 1.0\nimport Connman 0.2\nimport Nemo.DBus 2.0");
    replace(locPg, "id: root",
            "id: root" + hostRadio + "\n    NetworkTechnology { id: gpsTech; path: '/net/connman/technology/gps' }");
    replace(locPg, "checked: locationSettings.locationEnabled", "checked: gpsTech.powered");
    replace(locPg,
            "var newState = !checked\n                    locationSettings.locationEnabled = newState\n"
            "                    root.checkFlightMode()",
            "hostRadio.call('Location', [])");

    const QString brightSw = "usr/share/jolla-settings/pages/display/BrightnessSettingsSlider.qml";
    replace(brightSw, "import org.nemomobile.systemsettings 1.0",
            "import org.nemomobile.systemsettings 1.0\nimport Nemo.DBus 2.0");
    replace(brightSw, "id: root", "id: root" + hostRadio + R"qml(
    readonly property bool _zh: Qt.locale().name.indexOf("zh") === 0
    menu: ContextMenu {
        MenuItem {
            text: displaySettings.autoBrightnessEnabled
                ? (root._zh ? "关闭自动调整亮度" : "Disable adaptive brightness")
                : (root._zh ? "开启自动调整亮度" : "Enable adaptive brightness")
            onClicked: displaySettings.autoBrightnessEnabled = !displaySettings.autoBrightnessEnabled
        }
        MenuItem {
            text: root._zh ? "打开 Android 显示设置" : "Android display settings"
            onClicked: hostRadio.call('Display', [])
        }
        SettingsMenuItem {
            onClicked: root.goToSettings()
        }
    })qml");

    const QString orientSw = "usr/share/jolla-settings/pages/display/OrientationLock.qml";
    replace(orientSw, "import org.nemomobile.systemsettings 1.0",
            "import org.nemomobile.systemsettings 1.0\nimport Nemo.DBus 2.0");
    replace(orientSw, "DisplaySettings { id: displaySettings }",
            "DisplaySettings { id: displaySettings }" + hostRadio + R"qml(
    menu: ContextMenu {
        MenuItem {
            text: Qt.locale().name.indexOf("zh") === 0 ? "打开 Android 自动旋转设置" : "Android display & rotation settings"
            onClicked: hostRadio.call('Display', [])
        }
        SettingsMenuItem {
            onClicked: goToSettings()
        }
    })qml");

    const QString displayPg = "usr/share/jolla-settings/pages/display/display.qml";
    replace(displayPg,
            "visible: deviceInfo.hasFeature(DeviceInfo.FeatureLightSensor)\n                         && deviceInfo.hasFeature(DeviceInfo.FeatureDisplayBacklight)",
            "visible: true");
    replace(displayPg, "visible: deviceInfo.hasFeature(DeviceInfo.FeatureDisplayBacklight)", "visible: true", 2);
    // Compile the two multi-service pages off the UI thread, without opening them or starting discovery.
    const auto pages = rootUrl + "/usr/share/jolla-settings/pages/";
    replace("usr/share/jolla-settings/pages/MainPage.qml", "id: mainPage", "id: mainPage\n"
            "    readonly property var mobileType: Qt.createComponent('" + pages + "mobile/mainpage.qml', Component.Asynchronous)\n"
            "    readonly property var bluetoothType: Qt.createComponent('" + pages + "bluetooth/bluetoothSettings.qml', Component.Asynchronous)");
    // Expose Sailfish Developer tools (including direct Developer mode, SSH server with custom port & converted address, and FPS display).
    replace("usr/share/jolla-settings/entries/developermode.json", "    \"required_group\": \"sailfish-system\",\n", "");
    {
        QFile df("usr/share/jolla-settings/pages/developermode/developermode.qml");
        const QByteArray devModeQml = R"qml(import QtQuick 2.6
import Sailfish.Silica 1.0
import Nemo.DBus 2.0
import Nemo.Configuration 1.0

Page {
    id: root

    property bool devModeEnabled: false
    property bool sshEnabled: false
    property bool sshRunning: false
    property int sshPort: 2222
    property bool hasPassword: false
    property string username: "defaultuser"
    property string wlanIp: ""
    property string sshAddress: "127.0.0.1:2222"
    property string sshCommand: "ssh -p 2222 defaultuser@127.0.0.1"
    property string usbAddress: "127.0.0.1:2222"
    property string usbForward: "adb forward tcp:2222 tcp:2222"
    property string copyHint: ""

    DBusInterface {
        id: devBackend
        service: "org.sailfishos.NativeQuick"
        path: "/apps"
        iface: "org.sailfishos.NativeQuick"
    }

    ConfigurationValue {
        id: devModeDconf
        key: "/sailfish/developermode/enabled"
        defaultValue: false
    }

    function applyState(res) {
        if (!res) return
        devModeEnabled = !!res.devModeEnabled
        sshEnabled = !!res.sshEnabled
        sshRunning = !!res.sshRunning
        sshPort = Number(res.sshPort || 2222)
        hasPassword = !!res.hasPassword
        username = String(res.username || "defaultuser")
        wlanIp = String(res.wlanIp || "")
        sshAddress = String(res.sshAddress || ("127.0.0.1:" + sshPort))
        sshCommand = String(res.sshCommand || ("ssh -p " + sshPort + " " + username + "@127.0.0.1"))
        usbAddress = String(res.usbAddress || ("127.0.0.1:" + sshPort))
        usbForward = String(res.usbForward || ("adb forward tcp:" + sshPort + " tcp:" + sshPort))
        if (!portField.activeFocus) portField.text = String(sshPort)
        if (res.generatedPassword !== undefined && String(res.generatedPassword).length > 0) {
            passwordField.text = String(res.generatedPassword)
            passwordField.storedByManager = true
            passwordField._usePasswordEchoMode = false
        } else if (!passwordField.activeFocus && hasPassword) {
            passwordField.storedByManager = true
        }
        devModeDconf.value = devModeEnabled
    }

    function refresh() {
        devBackend.typedCall("GetDevMode", [], function(res) { applyState(res) })
    }

    function savePort() {
        var p = parseInt(portField.text, 10)
        if (isNaN(p) || p < 1025 || p > 65535) {
            portField.text = String(sshPort)
            return
        }
        if (p !== sshPort) {
            devBackend.typedCall("SetSshPort", [{ "type": "i", "value": p }], function(res) { applyState(res) })
        }
    }

    function savePassword() {
        var pw = passwordField.text
        devBackend.typedCall("SetSshPassword", [{ "type": "s", "value": pw }], function(res) {
            passwordField.text = ""
            passwordField.storedByManager = pw.length > 0
            passwordField.focus = false
            applyState(res)
        })
    }

    function clearPassword() {
        devBackend.typedCall("SetSshPassword", [{ "type": "s", "value": "" }], function(res) {
            passwordField.text = ""
            passwordField.storedByManager = false
            passwordField.focus = false
            applyState(res)
        })
    }

    Component.onCompleted: refresh()
    onStatusChanged: if (status === PageStatus.Active) refresh()

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        PullDownMenu {
            MenuItem {
                text: "刷新网络地址"
                onClicked: root.refresh()
            }
        }

        Column {
            id: column
            width: parent.width
            bottomPadding: Theme.paddingLarge

            PageHeader {
                title: qsTrId("settings_developermode-he-developer_tools")
            }

            TextSwitch {
                id: devModeSwitch
                automaticCheck: false
                checked: root.devModeEnabled
                text: qsTrId("settings_developermode-bu-enable_developer_mode")
                onClicked: {
                    devBackend.typedCall("SetDevMode", [{ "type": "b", "value": !root.devModeEnabled }], function(res) {
                        applyState(res)
                    })
                }
            }

            Column {
                width: parent.width
                visible: root.devModeEnabled

                TextSwitch {
                    id: remoteLoginSwitch
                    automaticCheck: false
                    checked: root.sshEnabled
                    text: qsTrId("settings_developermode-bu-enable_remote_connection")
                    description: root.sshRunning
                        ? qsTrId("settings_developermode-la-allow_login_via_ssh_username").arg(root.username) + "（支持 root / devel-su · 端口 " + root.sshPort + "）"
                        : (root.hasPassword
                            ? qsTrId("settings_developermode-la-allow_login_via_ssh_username").arg(root.username)
                            : qsTrId("settings_developermode-la-allow_login_via_ssh_username").arg(root.username) + "（请先设置或生成密码）")
                    onClicked: {
                        devBackend.typedCall("SetSshEnabled", [{ "type": "b", "value": !root.sshEnabled }], function(res) {
                            applyState(res)
                        })
                    }
                }

                PasswordField {
                    id: passwordField
                    property bool storedByManager: false
                    readonly property bool usePlaceholderPassword: root.hasPassword && !activeFocus && text.length === 0
                    width: parent.width
                    placeholderText: usePlaceholderPassword ? "\u2022\u2022\u2022\u2022\u2022\u2022\u2022\u2022" : qsTrId("settings_developermode-ph-enter_password")
                    label: qsTrId("settings_developermode-la-password")
                    onTextChanged: if (activeFocus) storedByManager = false
                    EnterKey.iconSource: "image://theme/icon-m-enter-accept"
                    EnterKey.onClicked: root.savePassword()
                }

                ButtonLayout {
                    Button {
                        text: qsTrId("settings_developermode-bu-generate_password")
                        onClicked: {
                            devBackend.typedCall("GenerateSshPassword", [], function(res) {
                                applyState(res)
                            })
                        }
                    }

                    Button {
                        readonly property bool clear: root.hasPassword && passwordField.text.length === 0
                        enabled: clear || passwordField.text.length > 0
                        text: clear ? qsTrId("settings_developermode-bu-clear_password") : qsTrId("settings_developermode-bu-set_password")
                        onClicked: clear ? root.clearPassword() : root.savePassword()
                    }
                }

                SectionHeader {
                    text: qsTrId("settings_developermode-la-network")
                }

                BackgroundItem {
                    width: parent.width
                    height: Math.max(Theme.itemSizeMedium, wlanCol.height + Theme.paddingMedium * 2)
                    onClicked: {
                        Clipboard.text = root.sshCommand
                        root.copyHint = "已复制: " + root.sshCommand
                    }
                    Row {
                        x: Theme.horizontalPageMargin
                        width: parent.width - 2 * x
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.paddingMedium
                        Image {
                            source: "image://theme/icon-m-wlan"
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Column {
                            id: wlanCol
                            width: parent.width - Theme.iconSizeMedium - Theme.paddingMedium
                            Label {
                                width: parent.width
                                text: root.wlanIp.length > 0 ? root.sshAddress : "未连接 WLAN"
                                color: Theme.primaryColor
                                truncationMode: TruncationMode.Fade
                            }
                            Label {
                                width: parent.width
                                text: root.wlanIp.length > 0
                                    ? ("WLAN SSH 地址 · 点击复制: " + root.sshCommand)
                                    : qsTrId("settings_developermode-la-wlan_ip_address")
                                color: Theme.secondaryHighlightColor
                                font.pixelSize: Theme.fontSizeExtraSmall
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }

                BackgroundItem {
                    width: parent.width
                    height: Math.max(Theme.itemSizeMedium, usbCol.height + Theme.paddingMedium * 2)
                    onClicked: {
                        Clipboard.text = root.usbForward + " && ssh -p " + root.sshPort + " " + root.username + "@127.0.0.1"
                        root.copyHint = "已复制 USB 转发与连接命令"
                    }
                    Row {
                        x: Theme.horizontalPageMargin
                        width: parent.width - 2 * x
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Theme.paddingMedium
                        Image {
                            source: "image://theme/icon-m-usb"
                            anchors.verticalCenter: parent.verticalCenter
                        }
                        Column {
                            id: usbCol
                            width: parent.width - Theme.iconSizeMedium - Theme.paddingMedium
                            Label {
                                width: parent.width
                                text: root.usbAddress
                                color: Theme.primaryColor
                            }
                            Label {
                                width: parent.width
                                text: "USB 本机地址 · 先执行 " + root.usbForward
                                color: Theme.secondaryHighlightColor
                                font.pixelSize: Theme.fontSizeExtraSmall
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }

                TextField {
                    id: portField
                    width: parent.width
                    text: String(root.sshPort)
                    label: "SSH 端口（1025–65535，默认 2222）"
                    placeholderText: "2222"
                    inputMethodHints: Qt.ImhDigitsOnly
                    EnterKey.iconSource: "image://theme/icon-m-enter-accept"
                    EnterKey.onClicked: {
                        root.savePort()
                        focus = false
                    }
                    onActiveFocusChanged: if (!activeFocus) root.savePort()
                }

                Label {
                    x: Theme.horizontalPageMargin
                    width: parent.width - 2 * x
                    visible: root.copyHint.length > 0
                    text: root.copyHint
                    color: Theme.highlightColor
                    font.pixelSize: Theme.fontSizeExtraSmall
                    wrapMode: Text.Wrap
                }
            }

            SectionHeader {
                text: qsTrId("settings_developermode-he-tools")
            }

            ComboBox {
                id: frameRateCombo
                readonly property var values: [
                    "",
                    "simple",
                    "detailed",
                    "simple-compositor",
                    "detailed-compositor",
                    "simple-application",
                    "detailed-application"
                ]
                label: qsTrId("settings_developermode-cb-framerate_display")
                menu: ContextMenu {
                    MenuItem { text: qsTrId("settings_developermode-va-off") }
                    MenuItem { text: qsTrId("settings_developermode-va-simple") }
                    MenuItem { text: qsTrId("settings_developermode-va-detailed") }
                    MenuItem { text: qsTrId("settings_developermode-va-simple_compositor") }
                    MenuItem { text: qsTrId("settings_developermode-va-detailed_compositor") }
                    MenuItem { text: qsTrId("settings_developermode-va-simple_application") }
                    MenuItem { text: qsTrId("settings_developermode-va-detailed_capplication") }
                }
                onCurrentIndexChanged: frameRateConfig.value = values[currentIndex] || ""
                ConfigurationValue {
                    id: frameRateConfig
                    key: "/desktop/jolla/silica_framerate"
                    onValueChanged: syncValue()
                    Component.onCompleted: syncValue()
                    function syncValue() {
                        frameRateCombo.currentIndex = Math.max(0, frameRateCombo.values.indexOf(value))
                    }
                }
            }

            TextSwitch {
                text: qsTrId("settings_developermode-bu-show_reboot_action")
                automaticCheck: false
                checked: rebootActionConfig.value
                onClicked: rebootActionConfig.value = !rebootActionConfig.value
                ConfigurationValue {
                    id: rebootActionConfig
                    key: "/desktop/jolla/reboot_action_enabled"
                    defaultValue: false
                }
            }
        }
        VerticalScrollDecorator {}
    }
}
)qml";
        if (df.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            df.write(devModeQml);
            df.flush();
        }
    }
    const auto wallpaper = QUrl::fromLocalFile(dir.absoluteFilePath("usr/share/ambience/sailfish5-2/images/ambience_sailfish5-2.jpg")).toEncoded();
    replace(home + "backgrounds/HomeWallpaperLoader.qml", "return Lipstick.compositor.wallpaper.ambience.wallpaperUrl",
            "return String(Lipstick.compositor.wallpaper.ambience.wallpaperUrl) || '" + wallpaper + "'");
    // Enable alpha blending on Wayland client surfaces that request Lipstick's Ambience underlay.
    replace(home + "windowwrappers/WindowWrapper.qml", "        property: \"visibility\"",
            "        property: \"useTextureAlpha\"\n"
            "        value: wrapper.renderBackground || wrapper.renderDialogBackground\n"
            "    }\n\n"
            "    Binding {\n"
            "        target: wrapper.window && wrapper.window.surface\n"
            "        property: \"visibility\"");
    // Show real Android host internal storage (via statvfs(HOME)) in Settings -> Storage and About.
    {
        QFile sf("usr/share/jolla-settings/pages/storage/storage.qml");
        const QString storageDir = QUrl::fromLocalFile(dir.absoluteFilePath("usr/share/jolla-settings/pages/storage")).toEncoded();
        const QByteArray hostStorageQml =
            "import \"" + storageDir.toUtf8() + "\"\n"
            "import QtQuick 2.0\n"
            "import Sailfish.Silica 1.0\n"
            "import Sailfish.FileManager 1.0 as FileManager\n"
            "import Nemo.DBus 2.0\n"
            "Page {\n"
            "    id: storagePage\n"
            "    property double totalBytes: 0\n"
            "    property double freeBytes: 0\n"
            "    property double usedBytes: 0\n"
            "    property double appsBytes: 0\n"
            "    property double cacheBytes: 0\n"
            "    property string homePath: ''\n"
            "    DBusInterface {\n"
            "        id: hostStorage\n"
            "        service: 'org.sailfishos.NativeQuick'\n"
            "        path: '/apps'\n"
            "        iface: 'org.sailfishos.NativeQuick'\n"
            "    }\n"
            "    function refresh() {\n"
            "        hostStorage.typedCall('GetStorage', [], function(res) {\n"
            "            if (!res) return\n"
            "            totalBytes = Number(res.totalBytes || 0)\n"
            "            freeBytes = Number(res.freeBytes || 0)\n"
            "            usedBytes = Number(res.usedBytes || 0)\n"
            "            appsBytes = Number(res.appsBytes || 0)\n"
            "            cacheBytes = Number(res.cacheBytes || 0)\n"
            "            homePath = String(res.homePath || '')\n"
            "        })\n"
            "    }\n"
            "    function fmt(bytes) {\n"
            "        if (bytes >= 1000000000) return (bytes / 1000000000).toFixed(1) + ' GB'\n"
            "        if (bytes >= 1000000) return (bytes / 1000000).toFixed(1) + ' MB'\n"
            "        if (bytes >= 1000) return (bytes / 1000).toFixed(0) + ' KB'\n"
            "        return Math.round(bytes) + ' B'\n"
            "    }\n"
            "    Component.onCompleted: refresh()\n"
            "    onStatusChanged: if (status === PageStatus.Activating) refresh()\n"
            "    SilicaFlickable {\n"
            "        anchors.fill: parent\n"
            "        contentHeight: col.height + Theme.paddingLarge\n"
            "        PullDownMenu {\n"
            "            MenuItem {\n"
            "                text: qsTrId('settings_storage-me-update')\n"
            "                onClicked: storagePage.refresh()\n"
            "            }\n"
            "        }\n"
            "        Column {\n"
            "            id: col\n"
            "            width: parent.width\n"
            "            spacing: Theme.paddingMedium\n"
            "            PageHeader { title: qsTrId('settings_storage-he-storage') }\n"
            "            Item {\n"
            "                width: parent.width\n"
            "                height: Math.max(circle.height, summaryCol.height) + Theme.paddingLarge\n"
            "                DiskUsageCircle {\n"
            "                    id: circle\n"
            "                    x: Theme.horizontalPageMargin\n"
            "                    anchors.verticalCenter: parent.verticalCenter\n"
            "                    value: storagePage.totalBytes > 0 ? storagePage.usedBytes / storagePage.totalBytes : 0\n"
            "                }\n"
            "                Column {\n"
            "                    id: summaryCol\n"
            "                    anchors { left: circle.right; leftMargin: Theme.paddingLarge; right: parent.right; rightMargin: Theme.horizontalPageMargin; verticalCenter: parent.verticalCenter }\n"
            "                    spacing: Theme.paddingSmall / 2\n"
            "                    Label {\n"
            "                        width: parent.width\n"
            "                        text: qsTrId('settings_about-la-user_data')\n"
            "                        color: Theme.highlightColor\n"
            "                        font.pixelSize: Theme.fontSizeLarge\n"
            "                    }\n"
            "                    Label {\n"
            "                        width: parent.width\n"
            "                        text: storagePage.totalBytes > 0 ? (fmt(storagePage.usedBytes) + ' / ' + fmt(storagePage.totalBytes)) : '—'\n"
            "                        color: Theme.primaryColor\n"
            "                        font.pixelSize: Theme.fontSizeSmall\n"
            "                        truncationMode: TruncationMode.Fade\n"
            "                    }\n"
            "                    Label {\n"
            "                        width: parent.width\n"
            "                        text: storagePage.totalBytes > 0 ? ('可用 ' + fmt(storagePage.freeBytes)) : ''\n"
            "                        color: Theme.secondaryColor\n"
            "                        font.pixelSize: Theme.fontSizeSmall\n"
            "                    }\n"
            "                }\n"
            "            }\n"
            "            SectionHeader { text: '旗鱼沙箱占用' }\n"
            "            DetailItem { label: '已安装应用'; value: fmt(storagePage.appsBytes) }\n"
            "            DetailItem { label: '运行与下载缓存'; value: fmt(storagePage.cacheBytes) }\n"
            "            DetailItem { label: '宿主总容量'; value: fmt(storagePage.totalBytes) }\n"
            "            DetailItem { label: '宿主可用空间'; value: fmt(storagePage.freeBytes) }\n"
            "            BackgroundItem {\n"
            "                width: parent.width\n"
            "                enabled: storagePage.homePath.length > 0\n"
            "                onClicked: pageStack.animatorPush(homeDirPage)\n"
            "                Label {\n"
            "                    x: Theme.horizontalPageMargin\n"
            "                    anchors.verticalCenter: parent.verticalCenter\n"
            "                    text: '浏览旗鱼用户目录'\n"
            "                    color: parent.highlighted ? Theme.highlightColor : Theme.primaryColor\n"
            "                }\n"
            "            }\n"
            "        }\n"
            "        VerticalScrollDecorator {}\n"
            "    }\n"
            "    Component {\n"
            "        id: homeDirPage\n"
            "        FileManager.DirectoryPage {\n"
            "            path: storagePage.homePath\n"
            "            title: qsTrId('settings_about-la-user_data')\n"
            "        }\n"
            "    }\n"
            "}\n";
        if (sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) sf.write(hostStorageQml);
    }
    const QString memInfo = "usr/share/jolla-settings/pages/about/components/MemInfoItem.qml";
    replace(memInfo, "import QtQuick 2.6", "import QtQuick 2.6\nimport Nemo.DBus 2.0");
    replace(memInfo, "property real systemFree",
            "property real systemFree\n"
            "    property real hostTotalGB: 0\n"
            "    property real hostFreeGB: 0\n"
            "    readonly property bool _zh: Qt.locale().name.indexOf('zh') === 0\n"
            "    DBusInterface {\n"
            "        id: hostMemStorage\n"
            "        service: 'org.sailfishos.NativeQuick'\n"
            "        path: '/apps'\n"
            "        iface: 'org.sailfishos.NativeQuick'\n"
            "    }\n"
            "    function refreshHostStorage() {\n"
            "        hostMemStorage.typedCall('GetStorage', [], function(res) {\n"
            "            if (!res) return\n"
            "            hostTotalGB = Number(res.totalBytes || 0) / 1000000000\n"
            "            hostFreeGB = Number(res.freeBytes || 0) / 1000000000\n"
            "        })\n"
            "    }\n"
            "    Component.onCompleted: refreshHostStorage()");
    replace(memInfo,
            "        label: qsTrId(\"settings_storage-la-memory_available\")",
            "        label: root._zh && qsTrId(\"settings_storage-la-memory_available\") === \"Memory\" ? \"内存\" : qsTrId(\"settings_storage-la-memory_available\")");
    replace(memInfo,
            "        value: qsTrId(\"settings_about-la-gb_total_and_free\")\n"
            "                    .arg(kiBToGB(memSizeInfo.ramSize).toFixed(0))\n"
            "                    .arg(kiBToGB(memSizeInfo.ramAvailable).toFixed(1))",
            "        value: (root._zh && qsTrId(\"settings_about-la-gb_total_and_free\").indexOf(\"free\") >= 0 ? \"%1GB（可用 %2GB）\" : qsTrId(\"settings_about-la-gb_total_and_free\"))\n"
            "                    .arg(kiBToGB(memSizeInfo.ramSize).toFixed(0))\n"
            "                    .arg(kiBToGB(memSizeInfo.ramAvailable).toFixed(1))");
    replace(memInfo,
            "        value: qsTrId(\"settings_about-la-gb_total_and_free\")\n"
            "                    .arg(kiBToGB(memSizeInfo.flashSize).toFixed(0))\n"
            "                    .arg(kiBToGB(userFree + systemFree).toFixed(1))",
            "        value: (root._zh && qsTrId(\"settings_about-la-gb_total_and_free\").indexOf(\"free\") >= 0 ? \"%1GB（可用 %2GB）\" : qsTrId(\"settings_about-la-gb_total_and_free\"))\n"
            "                    .arg((hostTotalGB > 0 ? hostTotalGB : kiBToGB(memSizeInfo.flashSize)).toFixed(0))\n"
            "                    .arg((hostTotalGB > 0 ? hostFreeGB : kiBToGB(userFree + systemFree)).toFixed(1))");
    // Provide real local sandbox backup & restore instead of hanging forever on absent org.sailfishos.backup.
    {
        QFile bf("usr/share/jolla-settings/pages/backup/MainPage.qml");
        const QByteArray backupQml = R"qml(import QtQuick 2.6
import Sailfish.Silica 1.0
import Nemo.DBus 2.0

Page {
    id: backupPage

    property bool busy: false
    property string statusText: ""
    property string backupDir: ""
    property double totalBytes: 0
    readonly property bool _zh: Qt.locale().name.indexOf("zh") === 0

    ListModel { id: backupModel }

    DBusInterface {
        id: hostBackup
        service: "org.sailfishos.NativeQuick"
        path: "/apps"
        iface: "org.sailfishos.NativeQuick"
    }

    function fmt(bytes) {
        if (bytes >= 1000000000) return (bytes / 1000000000).toFixed(2) + " GB"
        if (bytes >= 1000000) return (bytes / 1000000).toFixed(1) + " MB"
        if (bytes >= 1000) return (bytes / 1000).toFixed(0) + " KB"
        return Math.round(bytes) + " B"
    }

    function applyResult(res) {
        if (!res) return
        backupDir = String(res.backupDir || "")
        totalBytes = Number(res.totalBytes || 0)
        backupModel.clear()
        var items = res.items || []
        for (var i = 0; i < items.length; ++i) {
            var parts = String(items[i]).split("\t")
            if (parts.length >= 3) {
                backupModel.append({
                    "fileName": parts[0],
                    "fileSize": Number(parts[1] || 0),
                    "fileDate": parts[2]
                })
            }
        }
    }

    function refresh() {
        hostBackup.typedCall("GetBackups", [], function(res) {
            applyResult(res)
        })
    }

    function createBackup() {
        if (busy) return
        busy = true
        statusText = _zh ? "正在打包用户配置与数据…" : "Creating local backup…"
        hostBackup.typedCall("CreateBackup", [], function(res) {
            busy = false
            applyResult(res)
            if (res && res.ok) {
                statusText = (_zh ? "备份完成：" : "Backup created: ") + String(res.fileName || "")
            } else {
                statusText = (_zh ? "备份失败：" : "Backup failed: ") + String(res && res.error ? res.error : "")
            }
        }, function() {
            busy = false
            statusText = _zh ? "备份服务调用失败" : "Backup request failed"
        })
    }

    function restoreBackup(name) {
        if (busy) return
        busy = true
        statusText = (_zh ? "正在恢复：" : "Restoring: ") + name
        hostBackup.typedCall("RestoreBackup", [{ "type": "s", "value": name }], function(res) {
            busy = false
            applyResult(res)
            if (res && res.ok) {
                statusText = _zh ? "恢复完成，请重新启动凤尾鱼使全部配置生效。" : "Restored. Restart Sailfish to apply all settings."
            } else {
                statusText = (_zh ? "恢复失败：" : "Restore failed: ") + String(res && res.error ? res.error : "")
            }
        }, function() {
            busy = false
            statusText = _zh ? "恢复请求失败" : "Restore request failed"
        })
    }

    function deleteBackup(name) {
        if (busy) return
        hostBackup.typedCall("DeleteBackup", [{ "type": "s", "value": name }], function(res) {
            applyResult(res)
            statusText = (_zh ? "已删除：" : "Deleted: ") + name
        })
    }

    Component.onCompleted: refresh()
    onStatusChanged: if (status === PageStatus.Active) refresh()

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: col.height + Theme.paddingLarge

        PullDownMenu {
            MenuItem {
                text: backupPage._zh ? "刷新列表" : "Refresh"
                enabled: !backupPage.busy
                onClicked: backupPage.refresh()
            }
        }

        Column {
            id: col
            width: parent.width
            spacing: Theme.paddingMedium

            PageHeader {
                title: backupPage._zh ? "备份" : "Backup"
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                wrapMode: Text.Wrap
                color: Theme.highlightColor
                font.pixelSize: Theme.fontSizeSmall
                text: backupPage._zh
                    ? "将旗鱼个人配置、应用数据、联系人及用户文档打包为本地压缩备份（.tar.gz），随时可一键恢复。"
                    : "Create a local archive (.tar.gz) of your Sailfish configuration, app data, and personal files."
            }

            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                enabled: !backupPage.busy
                text: backupPage.busy
                    ? (backupPage._zh ? "正在处理…" : "Working…")
                    : (backupPage._zh ? "立即备份" : "Back up now")
                onClicked: backupPage.createBackup()
            }

            BusyIndicator {
                anchors.horizontalCenter: parent.horizontalCenter
                size: BusyIndicatorSize.Medium
                running: backupPage.busy
                visible: backupPage.busy
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                visible: backupPage.statusText.length > 0
                wrapMode: Text.Wrap
                color: Theme.secondaryHighlightColor
                font.pixelSize: Theme.fontSizeExtraSmall
                text: backupPage.statusText
            }

            DetailItem {
                label: backupPage._zh ? "备份位置" : "Backup folder"
                value: backupPage.backupDir.length > 0 ? backupPage.backupDir : "—"
            }

            DetailItem {
                label: backupPage._zh ? "历史备份占用" : "Backup storage"
                value: backupModel.count > 0
                    ? (backupModel.count + (backupPage._zh ? " 份 · " : " files · ") + backupPage.fmt(backupPage.totalBytes))
                    : (backupPage._zh ? "暂无备份" : "None")
            }

            SectionHeader {
                text: backupPage._zh ? "本地备份记录（长按恢复或删除）" : "Local backups (press & hold to restore/delete)"
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                visible: backupModel.count === 0
                wrapMode: Text.Wrap
                color: Theme.secondaryColor
                font.pixelSize: Theme.fontSizeSmall
                text: backupPage._zh ? "尚未创建本地备份，点击上方「立即备份」即可生成。" : "No backups yet."
            }

            Repeater {
                model: backupModel
                delegate: ListItem {
                    width: parent.width
                    contentHeight: Theme.itemSizeMedium
                    enabled: !backupPage.busy
                    menu: ContextMenu {
                        MenuItem {
                            text: backupPage._zh ? "恢复此备份" : "Restore backup"
                            onClicked: backupPage.restoreBackup(model.fileName)
                        }
                        MenuItem {
                            text: backupPage._zh ? "删除备份" : "Delete backup"
                            onClicked: backupPage.deleteBackup(model.fileName)
                        }
                    }
                    onClicked: openMenu()
                    Column {
                        x: Theme.horizontalPageMargin
                        width: parent.width - 2 * x
                        anchors.verticalCenter: parent.verticalCenter
                        Label {
                            width: parent.width
                            text: model.fileName
                            color: highlighted ? Theme.highlightColor : Theme.primaryColor
                            truncationMode: TruncationMode.Fade
                        }
                        Label {
                            width: parent.width
                            text: model.fileDate + "  ·  " + backupPage.fmt(model.fileSize)
                            color: Theme.secondaryColor
                            font.pixelSize: Theme.fontSizeExtraSmall
                        }
                    }
                }
            }
        }
        VerticalScrollDecorator {}
    }
}
)qml";
        if (bf.open(QIODevice::WriteOnly | QIODevice::Truncate)) bf.write(backupQml);
    }
    // Wire Settings -> Utilities to real Android-sandbox maintenance actions instead of failing systemd1 calls.
    if (QFileInfo("usr/share/sailfish-utilities/MainPage.qml").isFile()) {
        QFile uf("usr/share/sailfish-utilities/MainPage.qml");
        const QByteArray utilQml = R"qml(import QtQuick 2.6
import Sailfish.Silica 1.0
import Nemo.DBus 2.0

Page {
    id: utilPage

    property bool busy: false
    property string hint: ""
    readonly property bool _zh: Qt.locale().name.indexOf("zh") === 0

    DBusInterface {
        id: hostUtil
        service: "org.sailfishos.NativeQuick"
        path: "/apps"
        iface: "org.sailfishos.NativeQuick"
    }

    function fmt(bytes) {
        if (bytes >= 1000000000) return (bytes / 1000000000).toFixed(2) + " GB"
        if (bytes >= 1000000) return (bytes / 1000000).toFixed(1) + " MB"
        if (bytes >= 1000) return (bytes / 1000).toFixed(0) + " KB"
        return Math.round(bytes) + " B"
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: col.height + Theme.paddingLarge

        Column {
            id: col
            width: parent.width
            spacing: Theme.paddingMedium

            PageHeader {
                title: utilPage._zh ? "实用工具" : "Utilities"
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                visible: utilPage.hint.length > 0
                wrapMode: Text.Wrap
                color: Theme.highlightColor
                font.pixelSize: Theme.fontSizeSmall
                text: utilPage.hint
            }

            SectionHeader { text: utilPage._zh ? "虚拟键盘" : "Keyboard" }
            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                wrapMode: Text.Wrap
                color: Theme.secondaryColor
                font.pixelSize: Theme.fontSizeExtraSmall
                text: utilPage._zh ? "若输入法（含墨羽拼音等插件）无响应、候选异常或无法弹出，可立即重启键盘服务。"
                                   : "Restart the Maliit keyboard service if input stops responding."
            }
            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                enabled: !utilPage.busy
                text: utilPage._zh ? "重启键盘服务" : "Restart keyboard"
                onClicked: {
                    utilPage.busy = true
                    hostUtil.typedCall("RestartKeyboard", [], function() {
                        utilPage.busy = false
                        utilPage.hint = utilPage._zh ? "已重启虚拟键盘服务。" : "Keyboard service restarted."
                    }, function() { utilPage.busy = false })
                }
            }

            SectionHeader { text: utilPage._zh ? "下载与临时缓存" : "Package & temporary cache" }
            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                wrapMode: Text.Wrap
                color: Theme.secondaryColor
                font.pixelSize: Theme.fontSizeExtraSmall
                text: utilPage._zh ? "清理商店下载缓存与历史临时目录（保留当前会话及 GPU 着色器缓存）。"
                                   : "Clear temporary and download caches while preserving the active session and GPU shader cache."
            }
            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                enabled: !utilPage.busy
                text: utilPage._zh ? "清理缓存" : "Clean cache"
                onClicked: {
                    utilPage.busy = true
                    hostUtil.typedCall("CleanCache", [], function(res) {
                        utilPage.busy = false
                        var freed = res ? Number(res.freedBytes || 0) : 0
                        utilPage.hint = (utilPage._zh ? "缓存已清理，释放 " : "Cache cleaned, freed ") + utilPage.fmt(freed)
                    }, function() { utilPage.busy = false })
                }
            }

            SectionHeader { text: utilPage._zh ? "网络与无线连接" : "Connectivity" }
            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                wrapMode: Text.Wrap
                color: Theme.secondaryColor
                font.pixelSize: Theme.fontSizeExtraSmall
                text: utilPage._zh ? "WLAN、移动数据与蓝牙由 Android 系统统一托管，可快速跳转宿主面板排查连接。"
                                   : "WLAN, cellular, and Bluetooth are managed by Android."
            }
            ButtonLayout {
                Button {
                    text: utilPage._zh ? "Android 网络面板" : "Android Internet"
                    onClicked: hostUtil.call("Internet", [])
                }
                Button {
                    text: utilPage._zh ? "Android 蓝牙设置" : "Android Bluetooth"
                    onClicked: hostUtil.call("ManageBluetooth", [])
                }
            }
        }
        VerticalScrollDecorator {}
    }
}
)qml";
        if (uf.open(QIODevice::WriteOnly | QIODevice::Truncate)) uf.write(utilQml);
    }
    // Adapt Settings -> Reset device for Android sandbox (no com.nokia.dsme factory reset).
    if (QFileInfo("usr/share/jolla-settings/pages/reset/reset.qml").isFile()) {
        QFile rf("usr/share/jolla-settings/pages/reset/reset.qml");
        const QByteArray resetQml = R"qml(import QtQuick 2.6
import Sailfish.Silica 1.0
import Nemo.DBus 2.0

Page {
    id: resetPage
    property string statusText: ""
    readonly property bool _zh: Qt.locale().name.indexOf("zh") === 0

    DBusInterface {
        id: hostReset
        service: "org.sailfishos.NativeQuick"
        path: "/apps"
        iface: "org.sailfishos.NativeQuick"
    }

    RemorsePopup { id: remorse }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: col.height + Theme.paddingLarge

        Column {
            id: col
            width: parent.width
            spacing: Theme.paddingLarge

            PageHeader { title: qsTrId("settings_reset-he-reset") }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                wrapMode: Text.Wrap
                color: Theme.highlightColor
                font.pixelSize: Theme.fontSizeSmall
                text: resetPage._zh
                    ? "在 Android 沙箱中可安全重置旗鱼桌面布局、氛围、语言与界面偏好设置（不会删除照片、备份及已安装应用）。如需彻底恢复出厂，请在 Android「应用信息 → 存储」中清除应用数据。"
                    : "Reset Sailfish UI preferences (dconf, launcher order, locale) without removing backups or photos. For a full wipe, clear app storage in Android Settings."
            }

            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                text: resetPage._zh ? "重置旗鱼界面与偏好设置" : "Reset Sailfish UI preferences"
                onClicked: {
                    remorse.execute(resetPage._zh ? "即将重置旗鱼界面偏好" : "Resetting Sailfish preferences", function() {
                        hostReset.typedCall("ResetUserConfig", [], function() {
                            resetPage.statusText = resetPage._zh
                                ? "已重置旗鱼偏好设置，重新启动凤尾鱼后生效。"
                                : "Preferences reset. Restart Sailfish to apply."
                        })
                    })
                }
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                visible: resetPage.statusText.length > 0
                wrapMode: Text.Wrap
                color: Theme.secondaryHighlightColor
                font.pixelSize: Theme.fontSizeSmall
                text: resetPage.statusText
            }
        }
        VerticalScrollDecorator {}
    }
}
)qml";
        if (rf.open(QIODevice::WriteOnly | QIODevice::Truncate)) rf.write(resetQml);
    }
    // Adapt Settings -> Users for single-user Android sandbox (no sailfish-usermanagerd).
    if (QFileInfo("usr/share/jolla-settings/pages/users/users.qml").isFile()) {
        QFile uf("usr/share/jolla-settings/pages/users/users.qml");
        const QByteArray usersQml = R"qml(import QtQuick 2.6
import Sailfish.Silica 1.0

Page {
    id: usersPage
    readonly property bool _zh: Qt.locale().name.indexOf("zh") === 0

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: col.height + Theme.paddingLarge

        Column {
            id: col
            width: parent.width
            spacing: Theme.paddingMedium

            PageHeader {
                title: usersPage._zh ? "用户" : "Users"
            }

            SectionHeader {
                text: usersPage._zh ? "当前账户" : "Current user"
            }

            DetailItem {
                label: usersPage._zh ? "用户名" : "Username"
                value: "defaultuser"
            }

            DetailItem {
                label: usersPage._zh ? "角色" : "Role"
                value: usersPage._zh ? "设备所有者（沙箱管理员）" : "Device owner (sandbox admin)"
            }

            DetailItem {
                label: usersPage._zh ? "主目录" : "Home directory"
                value: "/home/defaultuser"
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                wrapMode: Text.Wrap
                color: Theme.secondaryColor
                font.pixelSize: Theme.fontSizeExtraSmall
                text: usersPage._zh
                    ? "凤尾鱼运行在当前 Android 用户的独立应用沙箱中，默认使用单用户模式。如需多用户隔离，请在 Android 系统多用户或应用双开空间中独立运行。"
                    : "Sailfish runs inside your Android user sandbox in single-user mode. Use Android multiple users for separate profiles."
            }
        }
        VerticalScrollDecorator {}
    }
}
)qml";
        if (uf.open(QIODevice::WriteOnly | QIODevice::Truncate)) uf.write(usersQml);
    }
    // Add host display note in Settings -> Display and fill missing Chinese labels on Settings entries.
    if (QFileInfo("usr/share/jolla-settings/pages/display/display.qml").isFile()) {
        QFile df("usr/share/jolla-settings/pages/display/display.qml");
        if (df.open(QIODevice::ReadOnly)) {
            QByteArray b = df.readAll();
            df.close();
            const QByteArray anchor = "title: qsTrId(\"settings_display-he-display\")\n            }";
            if (b.contains(anchor)) {
                b.replace(anchor, anchor + R"qml(

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                wrapMode: Text.Wrap
                color: Theme.secondaryColor
                font.pixelSize: Theme.fontSizeExtraSmall
                text: Qt.locale().name.indexOf("zh") === 0
                    ? "屏幕亮度、息屏超时与高刷新率由 Android 系统和「凤尾鱼显示设置」统一控制。"
                    : "Display brightness, timeout, and refresh rate are managed by Android."
            })qml");
                if (df.open(QIODevice::WriteOnly | QIODevice::Truncate)) df.write(b);
            }
        }
    }
    if (qgetenv("LANG").startsWith("zh")) {
        auto patchEntryTitle = [](const QString &path, const QByteArray &fromTitle, const QByteArray &toTitle, const QByteArray &trIdLine) {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) return;
            QByteArray b = f.readAll();
            f.close();
            bool changed = false;
            if (b.contains(fromTitle)) { b.replace(fromTitle, toTitle); changed = true; }
            if (!trIdLine.isEmpty() && b.contains(trIdLine)) { b.replace(trIdLine, ""); changed = true; }
            if (changed && f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(b);
        };
        patchEntryTitle("usr/share/jolla-settings/entries/emergency.json",
                        "\"title\": \"Emergency\"", "\"title\": \"紧急警报\"",
                        "        \"translation_id\": \"settings_system-emergency\",\n");
        patchEntryTitle("usr/share/jolla-settings/entries/crash-reporter.json",
                        "\"title\": \"Crash reporter\"", "\"title\": \"崩溃报告\"",
                        "        \"translation_id\": \"settings_crash-reporter\",\n");
    }
    // Persist system language inside the Android sandbox instead of blocking on a dsme device reboot.
    const QString langPage = "usr/share/jolla-settings/pages/language/language.qml";
    replace(langPage, "import QtQuick 2.0", "import QtQuick 2.0\nimport Nemo.DBus 2.0");
    replace(langPage, "id: root", "id: root" + hostRadio);
    replace(langPage,
            "script: root.languageModel.setSystemLocale(updateAndRebootAnimation.locale, LanguageModel.UpdateAndReboot)",
            "script: { hostRadio.call('SetLocale', [updateAndRebootAnimation.locale]); fadeOutRectangle.opacity = 0; pageStack.pop(); }");
    // MDesktopEntry (GLib g_key_file) reads .desktop files outside Qt's file engine; supply real session paths
    // and route Store / Sailfish Club "Open" directly through org.sailfishos.NativeQuick.Open.
    replace("usr/share/store-client/pages/AppLauncher.qml", "import QtQuick 2.0",
            "import QtQuick 2.0\nimport Nemo.DBus 2.0");
    replace("usr/share/store-client/pages/AppLauncher.qml", "LauncherItem {",
            "LauncherItem {\n"
            "    property DBusInterface sfosOpen: DBusInterface { service: 'org.sailfishos.NativeQuick'; path: '/apps'; iface: 'org.sailfishos.NativeQuick' }\n"
            "    function openDirect() { if (filePath.length > 0) sfosOpen.call('Open', [filePath.split('/').pop()]) }");
    // Load Applications and Accounts tabs asynchronously in Settings so tab switching never stalls the GUI thread.
    replace("usr/lib64/qt5/qml/com/jolla/settings/SettingsTabItem.qml", "anchors.fill: parent",
            "anchors.fill: parent\n        asynchronous: type === 'view'");
    replace("usr/share/store-client/pages/AppLauncher.qml", "filePath = files[i]",
            "filePath = '" + dir.absolutePath().toUtf8() + "' + files[i]");
    replace("usr/share/store-client/pages/AppPage.qml", "launcher.launchApplication()", "launcher.openDirect()");
    replace("usr/share/store-client/pages/SearchPage.qml", "launcher.launchApplication()", "launcher.openDirect()");
    const QString clubDetail = "usr/share/harbour-sailfishclub-repo/qml/pages/DetailPage.qml";
    if (QFileInfo(clubDetail).isFile()) {
        QFile f(clubDetail);
        if (f.open(QIODevice::ReadOnly)) {
            QByteArray b = f.readAll();
            f.close();
            if (!b.contains("Nemo.DBus"))
                b.replace("import Sailfish.Silica 1.0", "import Sailfish.Silica 1.0\nimport Nemo.DBus 2.0");
            const QByteArray fromPath = "filePath: page.desktopFile";
            const QByteArray toPath = "filePath: page.desktopFile.indexOf('/usr/share/applications/') === 0 ? '"
                + dir.absolutePath().toUtf8() + "' + page.desktopFile : page.desktopFile";
            b.replace(fromPath, toPath);
            const QByteArray fromLaunch = "else if (launcher.isValid && !launcher.isLaunching && !launcher.isUpdating) launcher.launchApplication()";
            const QByteArray toLaunch = "else if (page.desktopFile.length > 0) sfosClubOpen.call('Open', [page.desktopFile.split('/').pop()])";
            if (b.contains(fromLaunch)) {
                b.replace(fromLaunch, toLaunch);
                b.replace("Lipstick.LauncherItem { id: launcher;",
                          "DBusInterface { id: sfosClubOpen; service: 'org.sailfishos.NativeQuick'; path: '/apps'; iface: 'org.sailfishos.NativeQuick' }\n"
                          "    Lipstick.LauncherItem { id: launcher;");
            }
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(b);
        }
    }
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

#ifdef SFOS_SESSION
int runXdgOpen(const QString &target) {
    const QString arg = target.trimmed();
    if (arg.isEmpty()) return 1;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return 2;
    if (arg.endsWith(".desktop")) {
        const QString entry = QFileInfo(arg).fileName();
        auto call = QDBusMessage::createMethodCall("org.sailfishos.NativeQuick", "/apps",
                                                   "org.sailfishos.NativeQuick", "Open");
        call << entry;
        const auto reply = bus.call(call, QDBus::Block, 3000);
        fprintf(stderr, "SFOS_XDG_OPEN=%s ok=%d\n", qPrintable(entry), int(reply.type() == QDBusMessage::ReplyMessage));
        return reply.type() == QDBusMessage::ReplyMessage ? 0 : 3;
    }
    if (arg.startsWith("http://", Qt::CaseInsensitive) || arg.startsWith("https://", Qt::CaseInsensitive)
            || arg.startsWith("mailto:", Qt::CaseInsensitive) || arg.startsWith("tel:", Qt::CaseInsensitive)
            || arg.startsWith("file://", Qt::CaseInsensitive)) {
        auto call = QDBusMessage::createMethodCall("org.sailfishos.NativeQuick", "/apps",
                                                   "org.sailfishos.NativeQuick", "OpenUrl");
        call << arg;
        const auto reply = bus.call(call, QDBus::Block, 3000);
        fprintf(stderr, "SFOS_XDG_OPEN_URL=%s ok=%d\n", qPrintable(arg), int(reply.type() == QDBusMessage::ReplyMessage));
        return reply.type() == QDBusMessage::ReplyMessage ? 0 : 3;
    }
    return 0;
}

int runQmlApp(QGuiApplication &app, const QString &name, const QString &qmlRelPath) {
    const QRegularExpression idRe("\\A[A-Za-z0-9_+.-]+\\z");
    if (name.startsWith('.') || !idRe.match(name).hasMatch()) return 15;
    const QString rel = qmlRelPath.isEmpty() ? ("usr/share/" + name + "/qml/" + name + ".qml") : qmlRelPath;
    if (!rel.startsWith("usr/share/") || !rel.endsWith(".qml") || rel.contains("..") || rel.contains('\\')) return 15;
    app.setApplicationName(name);
    app.setOrganizationName(name);
    const QString mainQml = QDir::current().absoluteFilePath(rel);
    if (!QFileInfo(mainQml).isFile()) return 16;
    QQuickView view;
    view.setTitle(name);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    QObject::connect(view.engine(), &QQmlEngine::quit, &app, &QCoreApplication::quit);
    view.setSource(QUrl::fromLocalFile(mainQml));
    if (view.status() == QQuickView::Error) {
        for (const auto &err : view.errors())
            fprintf(stderr, "SFOS_QML_ERR=%s %s\n", qPrintable(name), qPrintable(err.toString()));
        return 17;
    }
    view.showFullScreen();
    fprintf(stderr, "SFOS_QML_APP=%s pid=%lld\n", qPrintable(name), (long long)QCoreApplication::applicationPid());
    return app.exec();
}

std::function<void(const QString &, const QStringList &, std::function<void()>)> &repairHandler() {
    static std::function<void(const QString &, const QStringList &, std::function<void()>)> h;
    return h;
}

QStringList elfNeededSonames(const QString &filePath) {
    QStringList needed;
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) return needed;
    Elf64_Ehdr eh{};
    if (f.read(reinterpret_cast<char *>(&eh), sizeof(eh)) != qint64(sizeof(eh))) return needed;
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_ident[EI_CLASS] != ELFCLASS64
            || eh.e_ident[EI_DATA] != ELFDATA2LSB || eh.e_phentsize != sizeof(Elf64_Phdr)
            || eh.e_phnum == 0 || eh.e_phnum > 128) return needed;
    if (!f.seek(qint64(eh.e_phoff))) return needed;
    QVector<Elf64_Phdr> phdrs(eh.e_phnum);
    const qint64 phBytes = qint64(eh.e_phnum) * qint64(sizeof(Elf64_Phdr));
    if (f.read(reinterpret_cast<char *>(phdrs.data()), phBytes) != phBytes) return needed;
    Elf64_Phdr dynPh{};
    bool hasDyn = false;
    for (const auto &ph : phdrs) {
        if (ph.p_type == PT_DYNAMIC) { dynPh = ph; hasDyn = true; break; }
    }
    if (!hasDyn || dynPh.p_filesz < sizeof(Elf64_Dyn) || dynPh.p_filesz > 4 * 1024 * 1024) return needed;
    if (!f.seek(qint64(dynPh.p_offset))) return needed;
    const int dynCount = int(dynPh.p_filesz / sizeof(Elf64_Dyn));
    QVector<Elf64_Dyn> dyns(dynCount);
    if (f.read(reinterpret_cast<char *>(dyns.data()), qint64(dynCount) * qint64(sizeof(Elf64_Dyn)))
            != qint64(dynCount) * qint64(sizeof(Elf64_Dyn))) return needed;
    Elf64_Addr strtabVaddr = 0;
    quint64 strtabSize = 0;
    QVector<quint64> neededOffs;
    for (const auto &d : dyns) {
        if (d.d_tag == DT_NULL) break;
        if (d.d_tag == DT_STRTAB) strtabVaddr = d.d_un.d_ptr;
        else if (d.d_tag == DT_STRSZ) strtabSize = d.d_un.d_val;
        else if (d.d_tag == DT_NEEDED) neededOffs.append(d.d_un.d_val);
    }
    if (!strtabVaddr || neededOffs.isEmpty()) return needed;
    qint64 strOff = -1;
    quint64 maxAvail = 0;
    for (const auto &ph : phdrs) {
        if (ph.p_type == PT_LOAD && strtabVaddr >= ph.p_vaddr && strtabVaddr < ph.p_vaddr + ph.p_filesz) {
            strOff = qint64(ph.p_offset + (strtabVaddr - ph.p_vaddr));
            maxAvail = ph.p_filesz - (strtabVaddr - ph.p_vaddr);
            break;
        }
    }
    if (strOff < 0) return needed;
    const quint64 toRead = qMin<quint64>(strtabSize ? qMin(strtabSize, maxAvail) : maxAvail, 4 * 1024 * 1024);
    if (toRead == 0 || !f.seek(strOff)) return needed;
    const QByteArray strtab = f.read(qint64(toRead));
    for (quint64 off : neededOffs) {
        if (off >= quint64(strtab.size())) continue;
        const int end = strtab.indexOf('\0', int(off));
        if (end > int(off)) needed.append(QString::fromLatin1(strtab.constData() + off, end - int(off)));
    }
    return needed;
}

QStringList elfRunpathDirs(const QString &filePath, const QDir &workDir) {
    QStringList dirs;
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly)) return dirs;
    Elf64_Ehdr eh{};
    if (f.read(reinterpret_cast<char *>(&eh), sizeof(eh)) != qint64(sizeof(eh))) return dirs;
    if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_ident[EI_CLASS] != ELFCLASS64
            || eh.e_ident[EI_DATA] != ELFDATA2LSB || eh.e_phentsize != sizeof(Elf64_Phdr)
            || eh.e_phnum == 0 || eh.e_phnum > 128) return dirs;
    if (!f.seek(qint64(eh.e_phoff))) return dirs;
    QVector<Elf64_Phdr> phdrs(eh.e_phnum);
    const qint64 phBytes = qint64(eh.e_phnum) * qint64(sizeof(Elf64_Phdr));
    if (f.read(reinterpret_cast<char *>(phdrs.data()), phBytes) != phBytes) return dirs;
    Elf64_Phdr dynPh{};
    bool hasDyn = false;
    for (const auto &ph : phdrs) {
        if (ph.p_type == PT_DYNAMIC) { dynPh = ph; hasDyn = true; break; }
    }
    if (!hasDyn || dynPh.p_filesz < sizeof(Elf64_Dyn) || dynPh.p_filesz > 4 * 1024 * 1024) return dirs;
    if (!f.seek(qint64(dynPh.p_offset))) return dirs;
    const int dynCount = int(dynPh.p_filesz / sizeof(Elf64_Dyn));
    QVector<Elf64_Dyn> dyns(dynCount);
    if (f.read(reinterpret_cast<char *>(dyns.data()), qint64(dynCount) * qint64(sizeof(Elf64_Dyn)))
            != qint64(dynCount) * qint64(sizeof(Elf64_Dyn))) return dirs;
    Elf64_Addr strtabVaddr = 0;
    quint64 strtabSize = 0;
    QVector<quint64> rpOffs;
    for (const auto &d : dyns) {
        if (d.d_tag == DT_NULL) break;
        if (d.d_tag == DT_STRTAB) strtabVaddr = d.d_un.d_ptr;
        else if (d.d_tag == DT_STRSZ) strtabSize = d.d_un.d_val;
        else if (d.d_tag == DT_RPATH || d.d_tag == DT_RUNPATH) rpOffs.append(d.d_un.d_val);
    }
    if (!strtabVaddr || rpOffs.isEmpty()) return dirs;
    qint64 strOff = -1;
    quint64 maxAvail = 0;
    for (const auto &ph : phdrs) {
        if (ph.p_type == PT_LOAD && strtabVaddr >= ph.p_vaddr && strtabVaddr < ph.p_vaddr + ph.p_filesz) {
            strOff = qint64(ph.p_offset + (strtabVaddr - ph.p_vaddr));
            maxAvail = ph.p_filesz - (strtabVaddr - ph.p_vaddr);
            break;
        }
    }
    if (strOff < 0) return dirs;
    const quint64 toRead = qMin<quint64>(strtabSize ? qMin(strtabSize, maxAvail) : maxAvail, 4 * 1024 * 1024);
    if (toRead == 0 || !f.seek(strOff)) return dirs;
    const QByteArray strtab = f.read(qint64(toRead));
    const QString canonBin = QFileInfo(filePath).canonicalFilePath();
    const QString originDir = QFileInfo(canonBin.isEmpty() ? filePath : canonBin).absolutePath();
    for (quint64 off : rpOffs) {
        if (off >= quint64(strtab.size())) continue;
        const int end = strtab.indexOf('\0', int(off));
        if (end <= int(off)) continue;
        const QString val = QString::fromLatin1(strtab.constData() + off, end - int(off));
        for (QString item : val.split(':', QString::SkipEmptyParts)) {
            item = item.trimmed();
            if (item.isEmpty()) continue;
            if (item.contains("$ORIGIN") || item.contains("${ORIGIN}")) {
                item.replace("${ORIGIN}", originDir);
                item.replace("$ORIGIN", originDir);
                const QString clean = QDir::cleanPath(item);
                if (QDir(clean).exists() && !dirs.contains(clean)) dirs.append(clean);
                continue;
            }
            if (item.startsWith("/usr/") || item.startsWith("/opt/") || item.startsWith("/lib64/") || item.startsWith("/lib/")) {
                QString mapped = QDir::cleanPath(workDir.absoluteFilePath(item.mid(1)));
                if (!QDir(mapped).exists() && (item.startsWith("/lib64/") || item.startsWith("/lib/")))
                    mapped = QDir::cleanPath(workDir.absoluteFilePath("usr" + item));
                if (QDir(mapped).exists() && !dirs.contains(mapped)) dirs.append(mapped);
            }
        }
    }
    return dirs;
}

QStringList scanElfMissingLibs(const QString &absBin, const QProcessEnvironment &env) {
    QStringList searchDirs = env.value("LD_LIBRARY_PATH").split(':', QString::SkipEmptyParts);
    const QString cwd = QDir::currentPath();
    if (!searchDirs.contains(cwd)) searchDirs.append(cwd);
    QStringList queue{absBin};
    QSet<QString> visited{absBin};
    QStringList missing;
    int scanned = 0;
    while (!queue.isEmpty() && scanned < 256) {
        const QString cur = queue.takeFirst();
        ++scanned;
        for (const QString &so : elfNeededSonames(cur)) {
            if (so.isEmpty() || so.startsWith("ld-linux") || so.startsWith("linux-vdso")) continue;
            QString found;
            for (const QString &d : searchDirs) {
                const QString cand = d + "/" + so;
                if (QFileInfo::exists(cand)) { found = cand; break; }
            }
            if (found.isEmpty()) {
                missing.append(so);
            } else if (!visited.contains(found)) {
                visited.insert(found);
                queue.append(found);
            }
        }
    }
    missing.removeDuplicates();
    return missing;
}

QStringList findMissingLibs(const QString &binary, const QProcessEnvironment &env) {
    static QHash<QString, qint64> verifiedMtime;
    const auto dir = QDir::current();
    const QString absBin = dir.absoluteFilePath(binary);
    const qint64 mtime = QFileInfo(absBin).lastModified().toMSecsSinceEpoch();
    if (mtime > 0 && verifiedMtime.value(binary, -1) == mtime) return {};
    auto probeEnv = env;
    probeEnv.remove("LD_PRELOAD");
    QProcess probe;
    probe.setProcessEnvironment(probeEnv);
    probe.setProcessChannelMode(QProcess::MergedChannels);
    probe.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                {"--inhibit-cache", "--list", absBin});
    if (!probe.waitForFinished(3000)) return {};
    const QString out = QString::fromUtf8(probe.readAllStandardOutput());
    QStringList missing;
    static const QRegularExpression reNotFound("(?m)^\\s*([A-Za-z0-9_+.-]+\\.so[0-9.]*)\\s+=>\\s+not found");
    auto it = reNotFound.globalMatch(out);
    while (it.hasNext()) missing.append(it.next().captured(1));
    static const QRegularExpression reLoadErr("(?m)error while loading shared libraries:\\s*([A-Za-z0-9_+.-]+\\.so[0-9.]*):");
    auto it2 = reLoadErr.globalMatch(out);
    while (it2.hasNext()) missing.append(it2.next().captured(1));
    if (probe.exitCode() != 0 || !missing.isEmpty()) {
        for (const QString &so : scanElfMissingLibs(absBin, env)) missing.append(so);
    }
    missing.removeDuplicates();
    fprintf(stderr, "SFOS_LDD_CHECK=%s exit=%d missing=%d\n", qPrintable(binary), probe.exitCode(), missing.size());
    if (probe.exitCode() != 0 && missing.isEmpty()) {
        fprintf(stderr, "SFOS_LDD_OUT=%s\n", qPrintable(out.simplified().left(240)));
    }
    if (probe.exitCode() == 0 && missing.isEmpty() && mtime > 0) verifiedMtime.insert(binary, mtime);
    return missing;
}

void setMissingLibRepairHandler(std::function<void(const QString &, const QStringList &, std::function<void()>)> handler) {
    repairHandler() = std::move(handler);
}

bool registerHotLocalApp(const QString &app, const QString &mode, const QString &target) {
    const QRegularExpression idRe("\\A[A-Za-z0-9_+.-]+\\z");
    if (app.startsWith('.') || !idRe.match(app).hasMatch()) return false;
    if (mode != "elf" && mode != "qml") return false;
    if (target.contains("..") || target.contains('\\')) return false;
    localApps()[app] = {mode, target};
    const auto dir = QDir::current();
    const auto command = commandFor(app);
    if (!QFileInfo::exists(command.first()))
        QFile::link(dir.absoluteFilePath("ld-linux-aarch64.so.1"), command.first());
    const QString desktop = QString("usr/share/applications/%1.desktop").arg(app);
    QFile file(desktop);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QString text = QString::fromUtf8(file.readAll());
    file.close();
    const QRegularExpression execRe("(?m)^Exec=[^\\r\\n]*");
    if (!execRe.match(text).hasMatch()) return false;
    text.replace(execRe, "Exec=" + command.join(' '));
    const QByteArray out = text.toUtf8();
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(out) == out.size() && file.flush();
}

// Minimal session-bus org.freedesktop.systemd1 bridge so native Sailfish apps,
// Utilities plugins and third-party input methods can restart maliit-server.service.
class SystemdUserManager final : public QDBusVirtualObject {
    quint32 nextJob = 0;

    static QString escapeUnit(const QString &unit) {
        QString out;
        out.reserve(unit.size() * 2);
        for (const char c : unit.toUtf8()) {
            const uchar uc = uchar(c);
            if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9'))
                out.append(QLatin1Char(c));
            else
                out.append(QStringLiteral("_%1").arg(uc, 2, 16, QLatin1Char('0')));
        }
        return out;
    }

    static bool isMaliitUnit(const QString &nameOrPath) {
        const QString lower = nameOrPath.toLower();
        return lower.contains("maliit") && (lower.contains("server") || lower.endsWith("maliit"));
    }

    QString emitCompletedJob(const QDBusConnection &bus, const QString &unitName) {
        const quint32 id = ++nextJob;
        const QString jobPath = QStringLiteral("/org/freedesktop/systemd1/job/%1").arg(id);
        QTimer::singleShot(50, this, [bus, id, jobPath, unitName]() {
            auto sig = QDBusMessage::createSignal(
                QStringLiteral("/org/freedesktop/systemd1"),
                QStringLiteral("org.freedesktop.systemd1.Manager"),
                QStringLiteral("JobRemoved"));
            sig << id << QVariant::fromValue(QDBusObjectPath(jobPath)) << unitName << QStringLiteral("done");
            bus.send(sig);
        });
        return jobPath;
    }

public:
    explicit SystemdUserManager(QObject *parent) : QDBusVirtualObject(parent) {}

    QString introspect(const QString &path) const override {
        if (path == "/org/freedesktop/systemd1") {
            return QStringLiteral(
                "<interface name=\"org.freedesktop.systemd1.Manager\">"
                "<method name=\"StartUnit\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                "<method name=\"StopUnit\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                "<method name=\"RestartUnit\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                "<method name=\"ReloadUnit\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                "<method name=\"ReloadOrRestartUnit\"><arg type=\"s\" direction=\"in\"/><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                "<method name=\"GetUnit\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                "<method name=\"LoadUnit\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
                "<signal name=\"JobRemoved\"><arg type=\"u\"/><arg type=\"o\"/><arg type=\"s\"/><arg type=\"s\"/></signal>"
                "</interface>");
        }
        return QStringLiteral(
            "<interface name=\"org.freedesktop.systemd1.Unit\">"
            "<method name=\"Start\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
            "<method name=\"Stop\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
            "<method name=\"Restart\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
            "<method name=\"Reload\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
            "<method name=\"ReloadOrRestart\"><arg type=\"s\" direction=\"in\"/><arg type=\"o\" direction=\"out\"/></method>"
            "</interface>");
    }

    bool handleMessage(const QDBusMessage &message, const QDBusConnection &bus) override {
        const QString path = message.path();
        const QString iface = message.interface();
        const QString method = message.member();

        if (iface == "org.freedesktop.DBus.Properties") {
            if (method == "Get" && message.signature() == "ss") {
                const QString prop = message.arguments().at(1).toString();
                QVariant val = (prop == "ActiveState") ? QVariant(QStringLiteral("active"))
                             : (prop == "SubState") ? QVariant(QStringLiteral("running"))
                             : (prop == "LoadState") ? QVariant(QStringLiteral("loaded"))
                             : QVariant(QString());
                return bus.send(message.createReply(QVariant::fromValue(QDBusVariant(val))));
            }
            if (method == "GetAll" && message.signature() == "s") {
                QVariantMap props;
                props.insert("ActiveState", QStringLiteral("active"));
                props.insert("SubState", QStringLiteral("running"));
                props.insert("LoadState", QStringLiteral("loaded"));
                return bus.send(message.createReply(QVariant::fromValue(props)));
            }
            return false;
        }

        if (path == "/org/freedesktop/systemd1" && iface == "org.freedesktop.systemd1.Manager") {
            if ((method == "GetUnit" || method == "LoadUnit") && message.signature() == "s") {
                const QString unit = message.arguments().first().toString().trimmed();
                const QString uPath = QStringLiteral("/org/freedesktop/systemd1/unit/") + escapeUnit(unit);
                return bus.send(message.createReply(QVariant::fromValue(QDBusObjectPath(uPath))));
            }
            if ((method == "RestartUnit" || method == "StartUnit" || method == "ReloadUnit"
                    || method == "ReloadOrRestartUnit" || method == "StopUnit") && message.signature() == "ss") {
                const QString unit = message.arguments().first().toString().trimmed();
                if (isMaliitUnit(unit) && method != "StopUnit") restartMaliitKeyboard();
                const QString job = emitCompletedJob(bus, unit);
                return bus.send(message.createReply(QVariant::fromValue(QDBusObjectPath(job))));
            }
        }

        if (path.startsWith("/org/freedesktop/systemd1/unit/") && iface == "org.freedesktop.systemd1.Unit") {
            if ((method == "Restart" || method == "Start" || method == "Reload"
                    || method == "ReloadOrRestart" || method == "Stop") && message.signature() == "s") {
                const QString unit = isMaliitUnit(path) ? QStringLiteral("maliit-server.service") : path.section('/', -1);
                if (isMaliitUnit(path) && method != "Stop") restartMaliitKeyboard();
                const QString job = emitCompletedJob(bus, unit);
                return bus.send(message.createReply(QVariant::fromValue(QDBusObjectPath(job))));
            }
        }
        return false;
    }
};

static Session *g_activeSession = nullptr;

static void appendPreload(QProcessEnvironment &env, const QString &libPath) {
    if (libPath.isEmpty()) return;
    QStringList parts = env.value("LD_PRELOAD").split(':', QString::SkipEmptyParts);
    if (!parts.contains(libPath)) parts.append(libPath);
    env.insert("LD_PRELOAD", parts.join(':'));
}

void unregisterHotLocalApp(const QString &app) {
    localApps().remove(app);
}

void restartMaliitKeyboard() {
    if (!g_activeSession) return;
    QTimer::singleShot(0, QCoreApplication::instance(), [] {
        if (g_activeSession) g_activeSession->restartKeyboard();
    });
}
#endif

Session::Session(QWindow *window) : QWaylandCompositor("sfos-0", ExtensionFlags()),
    output(this, window, "Sailfish", "Native Quick"), desktopSize(window->size()),
    frameBytes(desktopSize.width() * desktopSize.height() * 4) {
#ifdef SFOS_SESSION
    g_activeSession = this;
#endif
    addDefaultShell();
    const int envRefresh = qgetenv("SFOS_REFRESH_MHZ").toInt();
    const int refreshMhz = envRefresh >= 60000 ? qMin(envRefresh, 144000) : 120000;
    minCallbackNs = 500000000000LL / refreshMhz;
    output.setMode({window->size(), refreshMhz});
    output.setPhysicalSize({68, window->height() * 68 / window->width()});
    setPrimaryOutput(&output);
    desktop = qEnvironmentVariableIsSet("SFOS_DESKTOP");
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("WAYLAND_DISPLAY", "sfos-0");
#ifdef SFOS_SESSION
    env.insert("QT_QPA_PLATFORM", "wayland");
    env.insert("QT_WAYLAND_CLIENT_BUFFER_INTEGRATION", "wayland-egl");
    env.insert("EGL_PLATFORM", "wayland");
    if (desktop && env.value("SFOS_GPU") == "1")
        env.insert("LD_LIBRARY_PATH", QDir::current().absoluteFilePath("gpu") + ":" + QDir::currentPath());
    else env.insert("LIBGL_ALWAYS_SOFTWARE", "1");
    env.insert("LIBGL_DRIVERS_PATH", QDir::currentPath());
    const int cores = qMax(2, QThread::idealThreadCount());
    env.insert("LP_NUM_THREADS", QByteArray::number(desktop ? qBound(4, cores - 2, 6) : qBound(2, cores / 2, 4)));
    const bool gpuThreaded = desktop && env.value("SFOS_GPU") == "1";
    env.insert("QSG_RENDER_LOOP", gpuThreaded ? "threaded" : "basic");
    // Keep QSGAnimationDriver permanently in real wall-clock timer mode (libsfosdata.so clears consistentTiming)
    // so animations and tab transitions always run at exact 1.0x speed across VRR / 60-120 FPS.
    if (gpuThreaded) env.insert("QSG_FIXED_ANIMATION_STEP", "1");
    if (desktop) env.insert("QT_QPA_UPDATE_IDLE_TIME", "0");
#else
    env.insert("QT_QPA_PLATFORM", "wayland");
#endif
    if (desktop) {
        frames.setFileName("frames");
        if (!frames.open(QIODevice::ReadWrite) || frames.size() != 2 * frameBytes
                || !(pixels = frames.map(0, frames.size()))) qFatal("Invalid Android frame mapping");
        // Both processes now own mappings. A crash must not leave a readable screen cache behind.
        if (::unlink("frames") != 0) qFatal("Could not unlink desktop buffers");
        if (const QByteArray ahbSock = qgetenv("SFOS_AHB_SOCKET"); !ahbSock.isEmpty()
                && size_t(ahbSock.size()) < sizeof(sockaddr_un::sun_path)) {
            int sfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (sfd >= 0) {
                struct sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                std::memcpy(addr.sun_path, ahbSock.constData(), size_t(ahbSock.size()) + 1);
                if (::connect(sfd, reinterpret_cast<struct sockaddr *>(&addr),
                              socklen_t(sizeof(addr.sun_family) + ahbSock.size() + 1)) == 0) {
                    AhbWireInfo info{};
                    struct iovec iov{ &info, sizeof(info) };
                    alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * SFOS_AHB_TOTAL_SLOTS)]{};
                    struct msghdr msg{};
                    msg.msg_iov = &iov;
                    msg.msg_iovlen = 1;
                    msg.msg_control = cbuf;
                    msg.msg_controllen = sizeof(cbuf);
                    ssize_t nr;
                    do { nr = ::recvmsg(sfd, &msg, MSG_CMSG_CLOEXEC); } while (nr < 0 && errno == EINTR);
                    int recFds[SFOS_AHB_TOTAL_SLOTS];
                    for (int i = 0; i < SFOS_AHB_TOTAL_SLOTS; ++i) recFds[i] = -1;
                    int gotFds = 0;
                    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
                        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                            const int cnt = int((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                            for (int i = 0; i < cnt && gotFds < SFOS_AHB_TOTAL_SLOTS; ++i)
                                std::memcpy(&recFds[gotFds++], CMSG_DATA(cm) + size_t(i) * sizeof(int), sizeof(int));
                        }
                    }
                    // Close direct slots [0..2] (owned by Lipstick); keep desktop slots [3..4].
                    for (int i = 0; i < SFOS_AHB_DIRECT_SLOTS && i < gotFds; ++i) {
                        if (recFds[i] >= 0) ::close(recFds[i]);
                    }
                    if (nr == ssize_t(sizeof(info)) && info.magic == SFOS_AHB_MAGIC
                            && int(info.width) == desktopSize.width() && int(info.height) == desktopSize.height()
                            && (info.flags & 2u) != 0 && gotFds >= SFOS_AHB_TOTAL_SLOTS
                            && int(info.desktopStridePx) >= desktopSize.width()
                            && size_t(info.desktopBytes) >= size_t(info.desktopStridePx) * 4u * size_t(desktopSize.height())) {
                        bool ok = true;
                        for (int i = 0; i < SFOS_AHB_DESKTOP_SLOTS; ++i) {
                            const int fd = recFds[SFOS_AHB_DIRECT_SLOTS + i];
                            void *p = ::mmap(nullptr, size_t(info.desktopBytes), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                            if (p == MAP_FAILED) { ok = false; break; }
                            ahbDesktopFds[i] = fd;
                            ahbDesktopPtr[i] = static_cast<uchar *>(p);
                        }
                        if (ok) {
                            ahbDesktopStride = int(info.desktopStridePx) * 4;
                            ahbDesktopBytes = size_t(info.desktopBytes);
                            ahbDesktopReady = true;
                            fprintf(stderr, "SFOS_DESKTOP_AHB=ready stride=%u bytes=%zu\n", info.desktopStridePx, ahbDesktopBytes);
                        } else {
                            for (int i = 0; i < SFOS_AHB_DESKTOP_SLOTS; ++i) {
                                if (ahbDesktopPtr[i]) { ::munmap(ahbDesktopPtr[i], size_t(info.desktopBytes)); ahbDesktopPtr[i] = nullptr; }
                                if (ahbDesktopFds[i] >= 0) { ::close(ahbDesktopFds[i]); ahbDesktopFds[i] = -1; }
                                else if (recFds[SFOS_AHB_DIRECT_SLOTS + i] >= 0) ::close(recFds[SFOS_AHB_DIRECT_SLOTS + i]);
                            }
                        }
                    } else {
                        for (int i = SFOS_AHB_DIRECT_SLOTS; i < gotFds; ++i)
                            if (recFds[i] >= 0) ::close(recFds[i]);
                    }
                }
                ::close(sfd);
            }
        }
        configureCommands();
#ifdef SFOS_SESSION
        auto *launcher = new Launcher(&client);
        launcher->open = [this](const QString &entry) { return openApplication(entry); };
        launcher->appPid = [this](const QString &entry) -> qint64 {
            auto it = applications.find(entry);
            if (it != applications.end() && it->second.state() != QProcess::NotRunning)
                return it->second.processId();
            return 0;
        };
        launcher->radio = [this](uint pid, int action) {
            auto it = applications.find("jolla-settings.desktop");
            const bool isSettings = (it != applications.end() && it->second.processId() == pid);
            const bool isLipstick = (client.state() != QProcess::NotRunning && client.processId() == pid);
            if (!pid || (!isSettings && !isLipstick) || !focus) return false;
            radioRequest = action;
            fputs("SFOS_FRAME_READY\n", stderr);
            fflush(stderr);
            return true;
        };
        launcher->initDevMode();
        if (!QDBusConnection::sessionBus().registerVirtualObject("/apps", launcher)) qFatal("Could not register launcher");
        auto *systemdUser = new SystemdUserManager(&client);
        if (!QDBusConnection::sessionBus().registerVirtualObject("/org/freedesktop/systemd1", systemdUser, QDBusConnection::SubPath)
                || !QDBusConnection::sessionBus().registerService("org.freedesktop.systemd1")) {
            fprintf(stderr, "SFOS_SYSTEMD_USER=unavailable\n");
        }
#endif
        // Android already paces the outer compositor and dispatches Wayland callbacks on each display tick.
        env.insert("vblank_mode", "0");
        // Disable Sailfish Silica's built-in 2-digit (max 99) DeclarativeFrameRate overlay ("0" skips MDConfItem);
        // libsfosdata.so renders a 3-digit (0-999) VRR-friendly overlay from /desktop/jolla/silica_framerate.
        env.insert("SILICA_FRAMERATE", "0");
        env.insert("QT_QPA_GENERIC_PLUGINS", "sfosdata");
        env.insert("QT_WAYLAND_HARDWARE_INTEGRATION", "wayland-egl");
        if (QDir::current().exists("libsfoscomp.so")) {
            appendPreload(env, QDir::current().absoluteFilePath("libsfoscomp.so"));
        }
        if (env.value("SFOS_GPU_DRIVER") == "panvk" && QDir::current().exists("libsfoskbase.so")) {
            appendPreload(env, QDir::current().absoluteFilePath("libsfoskbase.so"));
        }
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

void Session::startKeyboard() {
    if (shuttingDown || keyboard.state() != QProcess::NotRunning) return;
    auto input = client.processEnvironment();
    input.remove("LD_PRELOAD");
    input.remove("SFOS_DIRECT_SHM");
    input.remove("SFOS_AHB_SOCKET");
    input.remove("SFOS_DIRECT_WAKE");
    input.remove("SFOS_ORIENT_BRIDGE");
    input.remove("SFOS_CLIP_BRIDGE");
    input.insert("WAYLAND_DISPLAY", "sfos-desktop");
    input.insert("QT_WAYLAND_HARDWARE_INTEGRATION", "wayland-egl");
    const auto dir = QDir::current();
    const QString sockPath = dir.absoluteFilePath("text-input");
    QFile::remove(sockPath);
    const auto address = "unix:path=" + sockPath;
    // Run maliit-server on Turnip hardware GPU when available (libsfoscomp.so preserves alpha
    // on Turnip wl_shm buffers so the transparent region above the keyboard composites cleanly).
    if (input.value("SFOS_GPU") == "1") {
        input.insert("QSG_RENDER_LOOP", "threaded");
    } else {
        input.insert("QSG_RENDER_LOOP", "basic");
    }
    input.insert("QSG_FIXED_ANIMATION_STEP", "1");
    input.insert("QML2_IMPORT_PATH", dir.absoluteFilePath("usr/share/maliit/plugins") + ":" + input.value("QML2_IMPORT_PATH"));
    if (dir.exists("libsfosfs.so")) appendPreload(input, dir.absoluteFilePath("libsfosfs.so"));
    if (input.value("SFOS_GPU_DRIVER") == "panvk" && dir.exists("libsfoskbase.so"))
        appendPreload(input, dir.absoluteFilePath("libsfoskbase.so"));
    QObject::disconnect(&keyboard, nullptr, nullptr, nullptr);
    QObject::connect(&keyboard, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
        &keyboard, [this](int code, QProcess::ExitStatus status) {
            if (shuttingDown) return;
            fprintf(stderr, "SFOS_MALIIT_EXIT code=%d status=%d (respawning)\n", code, int(status));
            QTimer::singleShot(300, &keyboard, [this] { startKeyboard(); });
        });
    keyboard.setProcessEnvironment(input);
    keyboard.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    keyboard.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                   {"--inhibit-cache", dir.absoluteFilePath("maliit-server"), "-override-address", address});
}

void Session::restartKeyboard() {
    if (shuttingDown || !desktop) return;
    QObject::disconnect(&keyboard, nullptr, nullptr, nullptr);
    if (keyboard.state() != QProcess::NotRunning) {
        keyboard.terminate();
        if (!keyboard.waitForFinished(800)) {
            keyboard.kill();
            keyboard.waitForFinished(400);
        }
    }
    QFile::remove(QDir::current().absoluteFilePath("text-input"));
    startKeyboard();
    fprintf(stderr, "SFOS_MALIIT=restarted pid=%lld\n", (long long)keyboard.processId());
}

void Session::launch(QProcess &process, const QString &binary) {
    auto env = client.processEnvironment();
    env.remove("LD_PRELOAD");
    env.remove("SFOS_DIRECT_SHM");
    env.remove("SFOS_AHB_SOCKET");
    env.remove("SFOS_DIRECT_WAKE");
    env.remove("SFOS_ORIENT_BRIDGE");
    env.remove("SFOS_CLIP_BRIDGE");
    env.insert("WAYLAND_DISPLAY", "sfos-desktop");
    env.insert("QT_WAYLAND_HARDWARE_INTEGRATION", "wayland-egl");
    const auto dir = QDir::current();
    const auto address = "unix:path=" + dir.absoluteFilePath("text-input");
    if (keyboard.state() == QProcess::NotRunning) startKeyboard();
    if (usesContacts(binary)) {
        // Keep the executable in the same argv position for Lipstick's window matcher.
        env.insert("LD_PRELOAD", dir.absoluteFilePath("libsfoscontacts.so"));
        env.insert("SFOS_CONTACTS_IPC", "1");
    }
    if (binary == "store-client") {
        // Keep QuickRuntime's persistent ACCOUNTS in daily builds; fallback to isolated store-data if unset.
        if (!env.contains("ACCOUNTS")) env.insert("ACCOUNTS", dir.absoluteFilePath("store-data"));
        env.insert("AG_PROVIDERS", dir.absoluteFilePath("usr/share/accounts/providers"));
        env.insert("AG_SERVICES", dir.absoluteFilePath("usr/share/accounts/services"));
        env.insert("AG_SERVICE_TYPES", dir.absoluteFilePath("usr/share/accounts/service_types"));
        env.insert("QT_LOGGING_RULES", "org.sailfishos.store.*=true;qt.network.ssl.*=true");
    }
    auto usesWebView = [&dir](const QString &app) -> bool {
        if (app == "sailfish-browser" || app == "jolla-email") return true;
        const QString reqPath = QDir::homePath() + "/local-apps/" + app + "/reqs.txt";
        QFile rf(reqPath);
        if (rf.open(QIODevice::ReadOnly)) {
            const QByteArray reqs = rf.readAll();
            if (reqs.contains("webview") || reqs.contains("embedlite")
                    || reqs.contains("libqt5embedwidget") || reqs.contains("libxul")
                    || reqs.contains("qtmozembed")) return true;
        }
        // Only treat an app as WebView-primary if its entry QML pages directly instantiate WebView
        // (avoid downgrading native Silica GPU apps like harbour-sailfishclub that only keep an optional WebViewLogin component).
        const QString qmlDir = dir.absoluteFilePath("usr/share/" + app + "/qml");
        auto fileUsesWebView = [](const QString &path) -> bool {
            QFile qf(path);
            if (!qf.open(QIODevice::ReadOnly)) return false;
            const QByteArray head = qf.read(4096);
            return head.contains("Sailfish.WebView") || head.contains("Qt5Mozilla")
                    || head.contains("Sailfish.WebEngine") || head.contains("WebView {");
        };
        if (QDir(qmlDir).exists()) {
            const QStringList entryCandidates = {
                qmlDir + "/" + app + ".qml",
                qmlDir + "/pages/FirstPage.qml",
                qmlDir + "/pages/MainPage.qml",
                qmlDir + "/pages/StartPage.qml"
            };
            for (const QString &cand : entryCandidates) {
                if (fileUsesWebView(cand)) return true;
            }
        }
        return false;
    };
    const bool webApp = usesWebView(binary);
    env.insert("GRE_HOME", dir.absolutePath());
    env.insert("MOZILLA_FIVE_HOME", dir.absolutePath());
    env.insert("XRE_LIBXPCOM_PATH", dir.absoluteFilePath("libxul.so"));
    if (webApp) {
        const int envRefresh = env.value("SFOS_REFRESH_MHZ").toInt();
        const int refreshMhz = envRefresh >= 60000 ? qMin(envRefresh, 144000) : 120000;
        const int dispHz = qBound(60, (refreshMhz + 500) / 1000, 144);
        // Pace Gecko's SoftwareVsyncThread slightly ahead of unsynced Android Choreographer VSync
        // (62 Hz on 60 Hz panels, 125 Hz on 120 Hz panels) so WebRender always has a fresh frame
        // ready before each VSync instead of phase-beating down to half refresh rate (30/60 FPS).
        const int geckoHz = dispHz + (dispHz >= 100 ? 5 : 2);
        const QByteArray perfBlock =
            "\n// SFOS_PERF_BEGIN\n"
            "user_pref(\"layout.frame_rate\", " + QByteArray::number(geckoHz) + ");\n"
            "user_pref(\"gfx.webrender.all\", true);\n"
            "user_pref(\"gfx.webrender.enabled\", true);\n"
            "user_pref(\"gfx.webrender.software\", false);\n"
            "user_pref(\"gfx.webrender.pbo-uploads\", true);\n"
            "user_pref(\"gfx.webrender.precache-shaders\", true);\n"
            "user_pref(\"gfx.webrender.program-binary-disk\", true);\n"
            "user_pref(\"gfx.webrender.allow-partial-present-buffer-age\", true);\n"
            "user_pref(\"layers.acceleration.force-enabled\", true);\n"
            "user_pref(\"gfx.vsync.compositor.unobserve-count\", 10);\n"
            "user_pref(\"nglayout.initialpaint.delay\", 0);\n"
            "// SFOS_PERF_END\n";
        auto upsertGeckoPerf = [&](const QString &filePath, bool createDir) {
            if (createDir) QDir().mkpath(QFileInfo(filePath).absolutePath());
            QByteArray existing;
            QFileInfo fi(filePath);
            if (fi.exists()) {
                QFile rf(filePath);
                if (rf.open(QIODevice::ReadOnly)) existing = rf.readAll();
            }
            const int beginIdx = existing.indexOf("\n// SFOS_PERF_BEGIN\n");
            const int beginIdx0 = beginIdx >= 0 ? beginIdx : existing.indexOf("// SFOS_PERF_BEGIN\n");
            const int endIdx = existing.indexOf("// SFOS_PERF_END\n");
            if (beginIdx0 >= 0 && endIdx > beginIdx0) {
                existing.remove(beginIdx0, (endIdx + int(sizeof("// SFOS_PERF_END\n") - 1)) - beginIdx0);
            }
            const QByteArray updated = existing + perfBlock;
            if (fi.isSymLink()) QFile::remove(filePath);
            QFile wf(filePath);
            if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                wf.write(updated);
                wf.flush();
            }
        };
        const QString sysPrefs = dir.absoluteFilePath("usr/share/sailfish-browser/data/prefs.js");
        if (QFileInfo::exists(sysPrefs)) upsertGeckoPerf(sysPrefs, false);
        const QString homeDir = env.value("HOME", QDir::homePath());
        upsertGeckoPerf(homeDir + "/.local/share/org.sailfishos/browser/.mozilla/user.js", true);
        fprintf(stderr, "SFOS_BROWSER_PERF=gecko_hz:%d disp_hz:%d\n", geckoHz, dispHz);
    }
    if (webApp && binary == "sailfish-browser" && dir.exists("networkcheck")) {
        if (!dir.mkpath("browser-test")) return;
        const auto root = dir.absoluteFilePath("browser-test");
        env.insert("HOME", root);
        env.insert("XDG_CONFIG_HOME", root + "/.config");
        env.insert("XDG_CACHE_HOME", root + "/.cache");
        env.insert("XDG_DATA_HOME", root + "/.local/share");
    }
    if (binary == "jolla-gallery" && env.contains("SFOS_DEVICE_TESTS"))
        env.insert("HOME", dir.absoluteFilePath("gallery-test"));
    {
        const QStringList rpathDirs = elfRunpathDirs(dir.absoluteFilePath(binary), dir);
        QStringList ldParts;
        const QString gpuDir = dir.absoluteFilePath("gpu");
        const QStringList curLd = env.value("LD_LIBRARY_PATH").split(':', QString::SkipEmptyParts);
        if (curLd.contains(gpuDir)) ldParts.append(gpuDir);
        // Relocated ELF DT_RPATH/DT_RUNPATH dirs (e.g. /usr/lib64/<app>) take precedence over session work root
        // while keeping gpu/ first so Turnip/PanVK/ANGLE libEGL/libGLESv2 always win.
        for (const QString &rp : rpathDirs) {
            if (!ldParts.contains(rp)) ldParts.append(rp);
        }
        if (!rpathDirs.isEmpty()) {
            fprintf(stderr, "SFOS_APP_RPATH=%s dirs=%s\n", qPrintable(binary), qPrintable(rpathDirs.join(",")));
        }
        for (const QString &p : curLd) {
            if (!ldParts.contains(p)) ldParts.append(p);
        }
        if (dir.exists("local-libs/" + binary)) {
            const QString p = dir.absoluteFilePath("local-libs/" + binary);
            if (!ldParts.contains(p)) ldParts.append(p);
        }
        if (dir.exists("usr/share/" + binary + "/lib")) {
            const QString p = dir.absoluteFilePath("usr/share/" + binary + "/lib");
            if (!ldParts.contains(p)) ldParts.append(p);
        }
        if (!ldParts.isEmpty()) env.insert("LD_LIBRARY_PATH", ldParts.join(':'));
    }
    if (dir.exists("libsfosfs.so") && !env.contains("LD_PRELOAD"))
        appendPreload(env, dir.absoluteFilePath("libsfosfs.so"));
    if (env.value("SFOS_GPU_DRIVER") == "panvk" && dir.exists("libsfoskbase.so"))
        appendPreload(env, dir.absoluteFilePath("libsfoskbase.so"));
    if (binary == "harbour-musicfox" && dir.exists("usr/libexec/musicfox-daemon"))
        env.insert("MUSICFOX_DAEMON", dir.absoluteFilePath("usr/libexec/musicfox-daemon"));
    if (binary == "organicmaps" && dir.exists("usr/share/organicmaps/data"))
        env.insert("MWM_RESOURCES_DIR", dir.absoluteFilePath("usr/share/organicmaps/data"));
    // Apps embedding libmpv / Sailfish droidmedia (e.g. hongguo-native, silisili-native) share one
    // persistent offscreen GL video texture across Main, Cover, and PiP windows. Force their built-in
    // libmpv software-decode GL pipeline and Qt's basic scenegraph loop so concurrent per-window
    // QSGRenderThreads never race on ANGLE Vulkan's ImageHelper shared texture updates.
    const bool usesMpv = (binary == "io.github.hongguo.native" || binary == "cn.silisili.native"
                          || elfNeededSonames(dir.absoluteFilePath(binary)).contains("libmpv.so.2"));
    if (usesMpv) {
        env.insert("SILISILI_NATIVE_TEST_SOFTWARE_VIDEO", "1");
    }
    // Allow Sailfish GPU apps to run QML + Vulkan rendering in parallel on Qt's threaded render loop.
    // Sailfish Browser, Sailfish.WebView, and libmpv shared-texture apps keep Qt's basic scenegraph
    // loop so Gecko EmbedLite / offscreen GL textures stay crash-free across Adreno/PanVK (while
    // angle-wayland.c disables GUI-thread swap sleeps and Lipstick engages 2-layer Direct Scanout).
    // Always keep QSG_FIXED_ANIMATION_STEP=1 so QSGAnimationDriver stays in wall-clock TimerMode.
    if (env.value("SFOS_GPU") == "1" && !webApp && !usesMpv) {
        env.insert("QSG_RENDER_LOOP", "threaded");
    } else {
        env.insert("QSG_RENDER_LOOP", "basic");
    }
    env.insert("QSG_FIXED_ANIMATION_STEP", "1");
    env.insert("QT_IM_MODULE", "Maliit");
    env.insert("MALIIT_SERVER_ADDRESS", address);
    process.setProcessEnvironment(env);
    process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    static QSet<QString> repairing;
    if (repairing.contains(binary)) {
        fprintf(stderr, "SFOS_AUTO_LIBS=%s in-progress\n", qPrintable(binary));
        return;
    }
    auto hasPendingReqs = [](const QString &app) -> bool {
        const QString base = QDir::homePath() + "/local-apps/" + app;
        return QFileInfo(base + "/reqs.txt").isFile() && !QFileInfo(base + "/reqs-verified").isFile();
    };
    auto tryLaunch = std::make_shared<std::function<void(int)>>();
    QPointer<QProcess> proc(&process);
    *tryLaunch = [proc, binary, env, tryLaunch, hasPendingReqs](int pass) {
        if (!proc || proc->state() != QProcess::NotRunning) return;
        if (pass < 3 && localApps().contains(binary) && repairHandler()) {
            const QString mode = localApps().value(binary).mode;
            const QStringList missing = (mode == "elf") ? findMissingLibs(binary, env) : QStringList{};
            const bool pendingReqs = (pass == 0) && hasPendingReqs(binary);
            if (!missing.isEmpty() || pendingReqs) {
                fprintf(stderr, "SFOS_AUTO_LIBS=%s pass=%d mode=%s pendingReqs=%d missing=%s\n",
                        qPrintable(binary), pass, qPrintable(mode), int(pendingReqs), qPrintable(missing.join(",")));
                repairing.insert(binary);
                repairHandler()(binary, missing, [binary, tryLaunch, pass]() {
                    repairing.remove(binary);
                    (*tryLaunch)(pass + 1);
                });
                return;
            }
        }
        auto command = commandFor(binary);
        const auto executable = command.takeFirst();
        proc->start(executable, command);
        fprintf(stderr, "SFOS_APP_START=%s\n", qPrintable(binary));
    };
    (*tryLaunch)(0);
}

bool Session::openApplication(const QString &entry) {
    if (!focus || wizard.state() != QProcess::NotRunning) return false;
    QString binary;
    for (const auto &app : bundled) {
        if (entry == QString(app.binary) + ".desktop") { binary = app.binary; break; }
    }
    if (binary.isEmpty()) {
        for (const auto &app : optionalApps) {
            if (entry == QString(app.binary) + ".desktop"
                    && QFileInfo("usr/share/applications/" + entry).isFile()
                    && QFileInfo(app.binary).isFile()) {
                binary = app.binary;
                break;
            }
        }
    }
    if (binary.isEmpty()) {
        for (auto it = localApps().cbegin(); it != localApps().cend(); ++it) {
            if (entry == it.key() + ".desktop"
                    && QFileInfo("usr/share/applications/" + entry).isFile()
                    && QFileInfo(it.key()).isFile()) {
                binary = it.key();
                break;
            }
        }
    }
    if (binary.isEmpty()) return false;
    const bool first = applications.count(entry) == 0;
    auto &process = applications[entry];
    if (first) {
        const QString pidFile = entry == "jolla-camera.desktop" ? "camera.pid" : entry == "jolla-gallery.desktop" ? "gallery.pid" : "";
        if (!pidFile.isEmpty()) {
            QObject::connect(&process, &QProcess::started, &process, [&process, pidFile] {
                QFile pid(pidFile);
                if (pid.open(QIODevice::WriteOnly)) pid.write(QByteArray::number(process.processId()));
            });
        }
        QObject::connect(&process, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished),
            [entry, pidFile](int code, QProcess::ExitStatus status) {
                if (!pidFile.isEmpty()) QFile::remove(pidFile);
                fprintf(stderr, "SFOS_APP_EXIT=%s code=%d crashed=%d\n", qPrintable(entry), code, status == QProcess::CrashExit);
            });
    }
    // Lipstick's switcher activates existing windows; emit activatePid so apps opened from
    // Store / Sailfish Club / OpenUrl also come to the foreground when already running.
    if (process.state() == QProcess::NotRunning) {
        launch(process, binary);
    } else if (process.processId() > 0) {
#ifdef SFOS_SESSION
        auto sig = QDBusMessage::createSignal(QStringLiteral("/apps"),
                                              QStringLiteral("org.sailfishos.NativeQuick"),
                                              QStringLiteral("activatePid"));
        sig << int(process.processId());
        QDBusConnection::sessionBus().send(sig);
#endif
    }
    return true;
}

void Session::surfaceCreated(QWaylandSurface *surface) {
    fprintf(stderr, "SFOS_WAYLAND_SURFACE=created\n");
    surface->setBufferAttacher(new Layer(this, surface));
}

Session::~Session() {
    shuttingDown = true;
#ifdef SFOS_SESSION
    if (g_activeSession == this) g_activeSession = nullptr;
#endif
    auto stop = [](Child &p) {
        QObject::disconnect(&p, nullptr, nullptr, nullptr);
        if (p.state() == QProcess::NotRunning) return;
        p.terminate();
        if (!p.waitForFinished(500)) { p.kill(); p.waitForFinished(300); }
    };
    for (auto &app : applications) stop(app.second);
    stop(wizard);
    stop(keyboard);
    stop(client);
    focus.reset();
    for (int i = 0; i < 2; ++i) {
        if (ahbDesktopPtr[i]) { ::munmap(ahbDesktopPtr[i], ahbDesktopBytes); ahbDesktopPtr[i] = nullptr; }
        if (ahbDesktopFds[i] >= 0) { ::close(ahbDesktopFds[i]); ahbDesktopFds[i] = -1; }
    }
}

void Session::present(QWaylandSurface *surface, const QImage &image) {
    if (!surface->client() || surface->client()->processId() != client.processId()) return;
    if (image.size() != desktopSize) {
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
        QObject::connect(surface, &QWaylandSurface::redraw, surface, [this] {
            if (missedVsync && (!frameCallbackTimer.isValid() || frameCallbackTimer.nsecsElapsed() >= minCallbackNs)) {
                missedVsync = false;
                frameCallbackTimer.restart();
                frameStarted();
                sendFrameCallbacks(surfaces());
                if (auto *dpy = waylandDisplay()) wl_display_flush_clients(dpy);
                cleanupGraphicsResources();
            }
        });
        fprintf(stderr, "SFOS_LIPSTICK_SURFACE pid=%lld size=%dx%d\n", (long long)client.processId(), image.width(), image.height());
    }
    // The renderer owns the last published slot until its next request. Coalesce intervening commits.
    // Preserve the native little-endian raster layout. GLES handles RGB565 and the BGRA swizzle.
    QImage source = image;
    packing = 0;
    if (image.format() == QImage::Format_RGB16) packing = 2;
    else if (image.format() == QImage::Format_RGB32 || image.format() == QImage::Format_ARGB32
             || image.format() == QImage::Format_ARGB32_Premultiplied) packing = 1;
    else if (image.format() != QImage::Format_RGBA8888) source = image.convertToFormat(QImage::Format_RGBA8888);
    const int stride = desktopSize.width() * (packing == 2 ? 2 : 4);
    if (source.bytesPerLine() < stride) qFatal("Invalid desktop stride");
    // Compare to the published slot, not a pending commit: A -> B -> A before the tick needs no upload.
    const auto *published = pixels + (writing ^ 1) * frameBytes;
    const bool useAhb = ahbDesktopReady && packing != 2;
    const bool pending = changed;
    if (useAhb) {
        if (ahbDesktopFds[writing] >= 0) {
            sfos_dma_buf_sync s{ SFOS_DMA_BUF_SYNC_START | SFOS_DMA_BUF_SYNC_WRITE };
            ::ioctl(ahbDesktopFds[writing], SFOS_DMA_BUF_IOCTL_SYNC, &s);
        }
        changed = rows.copy(ahbDesktopPtr[writing], published, source.constBits(), stride, source.bytesPerLine(),
                            source.height(), packing == publishedPacking && writingAhb,
                            ahbDesktopStride, pixels + writing * frameBytes);
        if (ahbDesktopFds[writing] >= 0) {
            sfos_dma_buf_sync s{ SFOS_DMA_BUF_SYNC_END | SFOS_DMA_BUF_SYNC_WRITE };
            ::ioctl(ahbDesktopFds[writing], SFOS_DMA_BUF_IOCTL_SYNC, &s);
        }
        writingAhb = true;
    } else {
        auto *dest = pixels + writing * frameBytes;
        changed = rows.copy(dest, published, source.constBits(), stride, source.bytesPerLine(),
                            source.height(), packing == publishedPacking && !writingAhb);
        writingAhb = false;
    }
    // A presentation-only request consumes a ready buffer without issuing another animation callback.
    if (changed && !pending) fputs("SFOS_FRAME_READY\n", stderr);
    // If Lipstick finished slightly after the previous VSync, immediately release its next frame callback
    // instead of stalling an entire 8.3 ms VSync cycle (eliminates the 120 -> 60 FPS cliff drop).
    if (missedVsync) {
        missedVsync = false;
        frameCallbackTimer.restart();
        frameStarted();
        sendFrameCallbacks(surfaces());
        if (auto *dpy = waylandDisplay()) wl_display_flush_clients(dpy);
        cleanupGraphicsResources();
    }
}

void Session::goToSwitcher() {
    if (!desktop) return;
    fprintf(stderr, "SFOS_GO_TO_SWITCHER\n");
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return;
    auto sig = QDBusMessage::createSignal(QStringLiteral("/apps"),
                                          QStringLiteral("org.sailfishos.NativeQuick"),
                                          QStringLiteral("goToSwitcher"));
    bus.send(sig);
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
    if (op == 4) radioRequest = 0;
    if (radioRequest) {
        const int request = radioRequest;
        radioRequest = 0;
        return request;
    }
    if (!changed) return -1;
    int slot = rows.message(writing, packing, writingAhb);
    publishedPacking = packing;
    writing ^= 1;
    changed = false;
    return slot;
}
