#include "network.h"
#include <QtCore/qcoreapplication.h>
#include <QtCore/qdatetime.h>
#include <QtCore/qdir.h>
#include <QtCore/qeventloop.h>
#include <QtCore/qfile.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qmetatype.h>
#include <QtCore/qprocess.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qstringlist.h>
#include <QtCore/qtimer.h>
#include <QtCore/qurl.h>
#include <QtDBus/qdbusargument.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusextratypes.h>
#include <QtDBus/qdbusmessage.h>
#include <QtNetwork/qnetworkaccessmanager.h>
#include <QtNetwork/qnetworkreply.h>
#include <QtNetwork/qnetworkrequest.h>
#include <QtNetwork/qsslcertificate.h>
#include <QtNetwork/qsslconfiguration.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <unistd.h>

/* Hand-written Qt 5.6.3 QMetaObject for PkRunner::onSignal(QDBusMessage) so sfos-cli needs no external moc. */
class PkRunner final : public QObject {
public:
    static const QMetaObject staticMetaObject;
    const QMetaObject *metaObject() const override { return &staticMetaObject; }
    void *qt_metacast(const char *_clname) override {
        if (!_clname) return nullptr;
        if (std::strcmp(_clname, "PkRunner") == 0) return static_cast<void *>(this);
        return QObject::qt_metacast(_clname);
    }
    int qt_metacall(QMetaObject::Call _c, int _id, void **_a) override {
        _id = QObject::qt_metacall(_c, _id, _a);
        if (_id < 0) return _id;
        if (_c == QMetaObject::InvokeMetaMethod) {
            if (_id == 0) onSignal(*reinterpret_cast<const QDBusMessage *>(_a[1]));
            _id -= 1;
        }
        return _id;
    }
    static void qt_static_metacall(QObject *_o, QMetaObject::Call _c, int _id, void **_a) {
        if (_c == QMetaObject::InvokeMetaMethod && _id == 0)
            static_cast<PkRunner *>(_o)->onSignal(*reinterpret_cast<const QDBusMessage *>(_a[1]));
    }

    struct PkgItem {
        quint32 info = 0;
        QString id;
        QString summary;
    };
    struct RepoItem {
        QString id;
        QString description;
        bool enabled = true;
    };
    QList<PkgItem> pkgs;
    QList<RepoItem> repos;
    QList<QPair<QString, QStringList>> filesList;
    QList<QVariantMap> detailsList;
    bool done = false;
    bool ok = false;
    bool showProgress = false;
    QString errorText;
    QEventLoop loop;

    void onSignal(const QDBusMessage &msg) {
        const QString m = msg.member();
        const auto args = msg.arguments();
        if (m == "Package" && args.size() >= 3) {
            pkgs.append({args[0].toUInt(), args[1].toString(), args[2].toString()});
        } else if (m == "RepoDetail" && args.size() >= 3) {
            repos.append({args[0].toString(), args[1].toString(), args[2].toBool()});
        } else if (m == "Files" && args.size() >= 2) {
            filesList.append({args[0].toString(), args[1].toStringList()});
        } else if (m == "Details" && args.size() >= 1) {
            QVariantMap map;
            if (args[0].canConvert<QVariantMap>()) {
                map = args[0].toMap();
            } else if (args[0].canConvert<QDBusArgument>()) {
                args[0].value<QDBusArgument>() >> map;
            }
            detailsList.append(map);
        } else if (m == "ItemProgress" && args.size() >= 3 && showProgress) {
            const QString pkg = args[0].toString().section(';', 0, 0);
            const quint32 pct = args[2].toUInt();
            std::fprintf(stdout, "  [%3u%%] %s\n", pct, qPrintable(pkg));
            std::fflush(stdout);
        } else if (m == "ErrorCode" && args.size() >= 2) {
            errorText = args[1].toString();
        } else if (m == "Finished" && args.size() >= 1) {
            ok = (args[0].toUInt() == 1);
            done = true;
            loop.quit();
        }
    }

    bool exec(const QDBusConnection &bus, const QString &method, const QVariantList &args, int timeoutMs = 600000) {
        pkgs.clear();
        repos.clear();
        filesList.clear();
        detailsList.clear();
        done = false;
        ok = false;
        errorText.clear();

        QDBusMessage create = QDBusMessage::createMethodCall(
            "org.freedesktop.PackageKit", "/org/freedesktop/PackageKit",
            "org.freedesktop.PackageKit", "CreateTransaction");
        QDBusMessage reply = bus.call(create, QDBus::Block, 10000);
        if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
            errorText = "无法连接 PackageKit 服务: " + reply.errorMessage();
            return false;
        }
        const QString txPath = reply.arguments().first().value<QDBusObjectPath>().path();
        if (txPath.isEmpty()) {
            errorText = "无效的 PackageKit 事务路径";
            return false;
        }
        QDBusConnection conn = bus;
        for (const char *sig : {"Package", "RepoDetail", "Files", "Details", "ItemProgress", "ErrorCode", "Finished"}) {
            conn.connect("org.freedesktop.PackageKit", txPath, "org.freedesktop.PackageKit.Transaction",
                         sig, this, SLOT(onSignal(QDBusMessage)));
        }
        QDBusMessage call = QDBusMessage::createMethodCall(
            "org.freedesktop.PackageKit", txPath,
            "org.freedesktop.PackageKit.Transaction", method);
        call.setArguments(args);
        QDBusMessage callReply = bus.call(call, QDBus::Block, 15000);
        if (callReply.type() == QDBusMessage::ErrorMessage) {
            errorText = callReply.errorMessage();
            return false;
        }
        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
        timer.start(timeoutMs);
        if (!done) loop.exec();
        if (!done) {
            errorText = "PackageKit 事务超时";
            return false;
        }
        return ok;
    }
};

struct qt_meta_stringdata_PkRunner_t {
    QByteArrayData data[5];
    char stringdata0[36];
};
#define SFOS_MOC_LIT(idx, ofs, len) \
    Q_STATIC_BYTE_ARRAY_DATA_HEADER_INITIALIZER_WITH_OFFSET(len, \
    qptrdiff(offsetof(qt_meta_stringdata_PkRunner_t, stringdata0) + ofs - idx * sizeof(QByteArrayData)))
static const qt_meta_stringdata_PkRunner_t qt_meta_stringdata_PkRunner = {
    {
        SFOS_MOC_LIT(0, 0, 8),   // "PkRunner"
        SFOS_MOC_LIT(1, 9, 8),   // "onSignal"
        SFOS_MOC_LIT(2, 18, 0),  // ""
        SFOS_MOC_LIT(3, 19, 12), // "QDBusMessage"
        SFOS_MOC_LIT(4, 32, 3)   // "msg"
    },
    "PkRunner\0onSignal\0\0QDBusMessage\0msg"
};
#undef SFOS_MOC_LIT
static const uint qt_meta_data_PkRunner[] = {
    7, 0, 0, 0, 1, 14, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 19, 2, 0x0a,
    QMetaType::Void, 0x80000000 | 3, 4,
    0
};
const QMetaObject PkRunner::staticMetaObject = {
    { &QObject::staticMetaObject, qt_meta_stringdata_PkRunner.data,
      qt_meta_data_PkRunner, PkRunner::qt_static_metacall, nullptr, nullptr }
};

namespace {

QString runtimeDir() {
    QByteArray rt = qgetenv("SFOS_RUNTIME");
    if (rt.isEmpty()) rt = qgetenv("XDG_RUNTIME_DIR");
    return QString::fromUtf8(rt);
}

QString realHomeDir() {
    QByteArray h = qgetenv("SFOS_REAL_HOME");
    if (!h.isEmpty()) return QString::fromUtf8(h);
    return QDir::homePath();
}

QString resolveRealPath(const QString &input) {
    QString p = input;
    if (p.startsWith("~/")) p = QDir::homePath() + p.mid(1);
    if (!p.startsWith('/')) p = QDir::currentPath() + "/" + p;
    p = QDir::cleanPath(p);
    if (p.startsWith("/data/")) return p;
    const QString home = realHomeDir();
    const QString rt = runtimeDir();
    if (p == "/home/defaultuser" || p.startsWith("/home/defaultuser/"))
        return home + p.mid(17);
    if (p == "/root" || p.startsWith("/root/"))
        return home + "/.local/share/sailfish-native/root-home" + p.mid(5);
    if (!rt.isEmpty() && (p == "/opt" || p.startsWith("/opt/")))
        return rt + p;
    if (p == "/sdcard" || p.startsWith("/sdcard/"))
        return p;
    if (!rt.isEmpty() && (p.startsWith("/etc/") || p.startsWith("/usr/") || p.startsWith("/var/") || p.startsWith("/tmp/")))
        return rt + p;
    return p;
}

QDBusConnection systemBus() {
    QString addr = QString::fromUtf8(qgetenv("DBUS_SYSTEM_BUS_ADDRESS"));
    if (addr.isEmpty() && !runtimeDir().isEmpty()) addr = "unix:path=" + runtimeDir() + "/device-bus";
    if (!addr.isEmpty()) return QDBusConnection::connectToBus(addr, "sfos-cli-sys");
    return QDBusConnection::systemBus();
}

QDBusConnection sessionBus() {
    QString addr = QString::fromUtf8(qgetenv("DBUS_SESSION_BUS_ADDRESS"));
    if (addr.isEmpty() && !runtimeDir().isEmpty()) addr = "unix:path=" + runtimeDir() + "/user-bus";
    if (!addr.isEmpty()) return QDBusConnection::connectToBus(addr, "sfos-cli-ses");
    return QDBusConnection::sessionBus();
}

QString readKeyVal(const QString &path, const QString &key) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    while (!f.atEnd()) {
        const QString l = QString::fromUtf8(f.readLine()).trimmed();
        if (l.startsWith(key + "=")) {
            QString v = l.mid(key.size() + 1).trimmed();
            if (v.size() >= 2 && v.startsWith('"') && v.endsWith('"')) v = v.mid(1, v.size() - 2);
            return v;
        }
    }
    return {};
}

struct RepoInfo {
    QString name;
    QString url;
    bool enabled = true;
    bool isSystem = false;
};

QList<RepoInfo> loadRepos() {
    QList<RepoInfo> list;
    list.append({"jolla", "https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/", true, true});
    list.append({"apps", "https://releases.jolla.com/jolla-apps/5.2.0.22/aarch64/", true, true});
    list.append({"store", "https://store-repository.jolla.com/ginkgo/aarch64/?version=5.2.0.22", true, true});
    const QString rt = runtimeDir();
    QDir d(rt.isEmpty() ? "/etc/zypp/repos.d" : rt + "/etc/zypp/repos.d");
    for (const auto &fi : d.entryInfoList({"*.repo"}, QDir::Files, QDir::Name)) {
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly)) continue;
        RepoInfo r;
        r.name = fi.completeBaseName();
        while (!f.atEnd()) {
            const QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (line.startsWith("baseurl=")) r.url = line.mid(8).trimmed();
            else if (line.startsWith("enabled=")) r.enabled = (line.mid(8).trimmed() != "0");
        }
        if (!r.url.isEmpty()) list.append(r);
    }
    return list;
}

/* ================= SSU ================= */
int runSsu(const QStringList &args) {
    const QString cmd = args.isEmpty() ? QStringLiteral("status") : args.first();
    const QString rt = runtimeDir();
    const QString hwFile = rt.isEmpty() ? "/etc/hw-release" : rt + "/etc/hw-release";
    const QString uidFile = rt.isEmpty() ? "/etc/unique-id" : rt + "/etc/unique-id";

    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        std::printf(
            "Usage: ssu <command> [args...]\n\n"
            "Commands:\n"
            "  status, s                Display device & registration status\n"
            "  listrepos, lr            List configured repositories\n"
            "  addrepo, ar <name> <url> Add a custom repository\n"
            "  removerepo, rr <name>    Remove a custom repository\n"
            "  enablerepo, er <name>    Enable a repository\n"
            "  disablerepo, dr <name>   Disable a repository\n"
            "  updaterepos, ur          Update repository configuration\n"
            "  release, re              Display Sailfish OS release version\n"
            "  model, mo                Display device model\n"
            "  domain, do               Display SSU domain\n");
        return 0;
    }
    if (cmd == "status" || cmd == "s") {
        QString model = readKeyVal(hwFile, "PRETTY_NAME");
        if (model.isEmpty()) model = "SailfishNative";
        QString uid;
        QFile uf(uidFile);
        if (uf.open(QIODevice::ReadOnly)) uid = QString::fromUtf8(uf.readAll()).trimmed();
        std::printf("Device registration status: registered (Sailfish Native)\n");
        std::printf("Device model: %s (%s)\n", qPrintable(model), qPrintable(readKeyVal(hwFile, "ID")));
        std::printf("Device UID: %s\n", qPrintable(uid.isEmpty() ? "N/A" : uid));
        std::printf("Release: 5.2.0.22 (Finlayson)\n");
        std::printf("Architecture: aarch64\n");
        std::printf("Domain: sales\n");
        return 0;
    }
    if (cmd == "re" || cmd == "release") {
        std::printf("Device release is currently: 5.2.0.22\n");
        return 0;
    }
    if (cmd == "mo" || cmd == "model") {
        QString model = readKeyVal(hwFile, "PRETTY_NAME");
        std::printf("Device model: %s\n", qPrintable(model.isEmpty() ? "SailfishNative" : model));
        return 0;
    }
    if (cmd == "do" || cmd == "domain") {
        std::printf("Device domain is currently: sales\n");
        return 0;
    }
    if (cmd == "lr" || cmd == "listrepos" || cmd == "repos") {
        const auto repos = loadRepos();
        std::printf("Enabled repositories (global):\n");
        for (const auto &r : repos)
            if (r.isSystem && r.enabled) std::printf(" - %-24s ... %s\n", qPrintable(r.name), qPrintable(r.url));
        std::printf("\nEnabled repositories (user):\n");
        bool anyUser = false;
        for (const auto &r : repos) {
            if (!r.isSystem && r.enabled) {
                std::printf(" - %-24s ... %s\n", qPrintable(r.name), qPrintable(r.url));
                anyUser = true;
            }
        }
        if (!anyUser) std::printf(" (none)\n");
        bool anyDis = false;
        for (const auto &r : repos) {
            if (!r.enabled) {
                if (!anyDis) { std::printf("\nDisabled repositories:\n"); anyDis = true; }
                std::printf(" - %-24s ... %s\n", qPrintable(r.name), qPrintable(r.url));
            }
        }
        return 0;
    }
    auto bus = systemBus();
    auto callSsu = [&](const QString &member, const QVariantList &callArgs) -> int {
        QDBusMessage m = QDBusMessage::createMethodCall("org.nemo.ssu", "/org/nemo/ssu", "org.nemo.ssu", member);
        m.setArguments(callArgs);
        QDBusMessage rep = bus.call(m, QDBus::Block, 10000);
        if (rep.type() == QDBusMessage::ErrorMessage) {
            std::fprintf(stderr, "ssu: %s\n", qPrintable(rep.errorMessage()));
            return 1;
        }
        return 0;
    };
    if ((cmd == "ar" || cmd == "addrepo") && args.size() >= 3) {
        int rc = callSsu("addRepo", {args[1], args[2]});
        if (rc == 0) std::printf("Added repository '%s' -> %s\n", qPrintable(args[1]), qPrintable(args[2]));
        return rc;
    }
    if ((cmd == "rr" || cmd == "removerepo") && args.size() >= 2) {
        int rc = callSsu("removeRepo", {args[1]});
        if (rc == 0) std::printf("Removed repository '%s'\n", qPrintable(args[1]));
        return rc;
    }
    if ((cmd == "er" || cmd == "enablerepo") && args.size() >= 2) {
        int rc = callSsu("modifyRepo", {0, args[1]});
        if (rc == 0) std::printf("Enabled repository '%s'\n", qPrintable(args[1]));
        return rc;
    }
    if ((cmd == "dr" || cmd == "disablerepo") && args.size() >= 2) {
        int rc = callSsu("modifyRepo", {1, args[1]});
        if (rc == 0) std::printf("Disabled repository '%s'\n", qPrintable(args[1]));
        return rc;
    }
    if (cmd == "ur" || cmd == "updaterepos") {
        int rc = callSsu("updateRepos", {});
        if (rc == 0) std::printf("Updated repositories.\n");
        return rc;
    }
    std::fprintf(stderr, "ssu: unknown or incomplete command '%s' (try 'ssu --help')\n", qPrintable(cmd));
    return 1;
}

/* ================= PKCON ================= */
int runPkcon(const QStringList &rawArgs) {
    QStringList args;
    for (const auto &a : rawArgs) {
        if (a == "-y" || a == "--noninteractive" || a == "-p" || a == "--plain" || a == "-v") continue;
        args.append(a);
    }
    if (args.isEmpty() || args[0] == "-h" || args[0] == "--help") {
        std::printf(
            "Usage: pkcon [options] <command> [args...]\n\n"
            "Commands:\n"
            "  refresh [force]                  Refresh cached repository metadata\n"
            "  search [name|details] <query>    Search packages by name or details\n"
            "  resolve <pkg...>                 Resolve package names\n"
            "  install <pkg...>                 Download and install packages\n"
            "  install-local <file.rpm...>      Install local RPM packages\n"
            "  remove <pkg...>                  Remove installed packages\n"
            "  get-packages                     List installed packages\n"
            "  get-details <pkg...>             Show package details\n"
            "  get-files <pkg...>               Show files belonging to package\n"
            "  repo-list                        List repositories\n"
            "  repo-enable / repo-disable <id>  Enable or disable repository\n");
        return 0;
    }

    const QString cmd = args[0];
    auto bus = systemBus();
    PkRunner pk;
    pk.showProgress = true;

    if (cmd == "refresh") {
        bool force = args.contains("force") || rawArgs.contains("--force");
        std::printf("Refreshing cache...\n");
        std::fflush(stdout);
        if (!pk.exec(bus, "RefreshCache", {force})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        std::printf("Cache refreshed.\n");
        return 0;
    }
    if (cmd == "get-packages" || cmd == "get-updates") {
        quint64 filter = (1ULL << 2); // installed
        if (!pk.exec(bus, "GetPackages", {filter})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        if (cmd == "get-updates") {
            std::printf("No updates available (%d packages installed).\n", pk.pkgs.size());
            return 0;
        }
        for (const auto &p : pk.pkgs) {
            const auto parts = p.id.split(';');
            const QString name = parts.value(0), ver = parts.value(1), arch = parts.value(2);
            std::printf("Installed   %-36s %-22s %s\n",
                        qPrintable(name + "-" + ver + "." + arch), qPrintable(parts.value(3)), qPrintable(p.summary));
        }
        return 0;
    }
    if (cmd == "repo-list") {
        if (!pk.exec(bus, "GetRepoList", {quint64(0)})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        const auto allRepos = loadRepos();
        for (const auto &r : allRepos)
            std::printf("%-10s %-24s %s\n", r.enabled ? "Enabled" : "Disabled", qPrintable(r.name), qPrintable(r.url));
        return 0;
    }
    if ((cmd == "repo-enable" || cmd == "repo-disable") && args.size() >= 2) {
        if (!pk.exec(bus, "RepoEnable", {args[1], cmd == "repo-enable"})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        std::printf("%s repository %s\n", cmd == "repo-enable" ? "Enabled" : "Disabled", qPrintable(args[1]));
        return 0;
    }
    if (cmd == "search") {
        QString method = "SearchNames";
        int idx = 1;
        if (idx < args.size() && (args[idx] == "name" || args[idx] == "details" || args[idx] == "file")) {
            if (args[idx] == "details") method = "SearchDetails";
            idx++;
        }
        QStringList terms = args.mid(idx);
        if (terms.isEmpty()) { std::fprintf(stderr, "Usage: pkcon search [name|details] <query>\n"); return 1; }
        std::printf("Searching...\n");
        std::fflush(stdout);
        if (!pk.exec(bus, method, {quint64(0), terms})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        if (pk.pkgs.isEmpty()) { std::printf("No matching packages found.\n"); return 0; }
        for (const auto &p : pk.pkgs) {
            const auto parts = p.id.split(';');
            std::printf("%-11s %-34s %s\n",
                        p.info == 1 ? "Installed" : "Available",
                        qPrintable(parts.value(0) + "-" + parts.value(1) + "." + parts.value(2)),
                        qPrintable(p.summary));
        }
        return 0;
    }
    if (cmd == "resolve" && args.size() >= 2) {
        if (!pk.exec(bus, "Resolve", {quint64(0), QStringList(args.mid(1))})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        for (const auto &p : pk.pkgs)
            std::printf("%-11s %s\n", p.info == 1 ? "Installed" : "Available", qPrintable(p.id));
        return pk.pkgs.isEmpty() ? 1 : 0;
    }
    if (cmd == "get-details" && args.size() >= 2) {
        if (!pk.exec(bus, "Resolve", {quint64(0), QStringList(args.mid(1))}) || pk.pkgs.isEmpty()) {
            std::fprintf(stderr, "Package not found: %s\n", qPrintable(args.mid(1).join(" ")));
            return 1;
        }
        QStringList ids;
        for (const auto &p : pk.pkgs) ids.append(p.id);
        if (!pk.exec(bus, "GetDetails", {ids})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        for (const auto &d : pk.detailsList) {
            std::printf("Package:     %s\n", qPrintable(d.value("package-id").toString()));
            std::printf("Summary:     %s\n", qPrintable(d.value("summary").toString()));
            if (!d.value("url").toString().isEmpty())
                std::printf("URL:         %s\n", qPrintable(d.value("url").toString()));
            std::printf("Description: %s\n\n", qPrintable(d.value("description").toString()));
        }
        return 0;
    }
    if (cmd == "get-files" && args.size() >= 2) {
        if (!pk.exec(bus, "Resolve", {quint64(1ULL << 2), QStringList(args.mid(1))}) || pk.pkgs.isEmpty()) {
            std::fprintf(stderr, "Installed package not found: %s\n", qPrintable(args.mid(1).join(" ")));
            return 1;
        }
        QStringList ids;
        for (const auto &p : pk.pkgs) ids.append(p.id);
        if (!pk.exec(bus, "GetFiles", {ids})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        for (const auto &entry : pk.filesList) {
            std::printf("Package files (%s):\n", qPrintable(entry.first));
            for (const auto &f : entry.second) std::printf("  %s\n", qPrintable(f));
        }
        return 0;
    }
    if (cmd == "install-local" && args.size() >= 2) {
        QStringList realPaths;
        for (const auto &p : args.mid(1)) {
            const QString rp = resolveRealPath(p);
            if (!QFileInfo::exists(rp)) {
                std::fprintf(stderr, "File not found: %s\n", qPrintable(p));
                return 1;
            }
            realPaths.append(rp);
        }
        std::printf("Installing local package(s)...\n");
        std::fflush(stdout);
        if (!pk.exec(bus, "InstallFiles", {quint64(0), realPaths})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        std::printf("Installed successfully.\n");
        return 0;
    }
    if (cmd == "install" && args.size() >= 2) {
        QStringList names = args.mid(1);
        std::printf("Resolving %s...\n", qPrintable(names.join(", ")));
        std::fflush(stdout);
        if (!pk.exec(bus, "Resolve", {quint64(0), names}) || pk.pkgs.isEmpty()) {
            std::fprintf(stderr, "Package not found: %s\n", qPrintable(names.join(", ")));
            return 1;
        }
        QStringList toInstall;
        for (const auto &p : pk.pkgs) {
            if (p.info == 1) std::printf("Already installed: %s\n", qPrintable(p.id));
            else toInstall.append(p.id);
        }
        if (toInstall.isEmpty()) return 0;
        std::printf("Installing %s...\n", qPrintable(toInstall.join(", ")));
        std::fflush(stdout);
        if (!pk.exec(bus, "InstallPackages", {quint64(0), toInstall})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        std::printf("Installed successfully.\n");
        return 0;
    }
    if (cmd == "remove" && args.size() >= 2) {
        QStringList names = args.mid(1);
        if (!pk.exec(bus, "Resolve", {quint64(1ULL << 2), names}) || pk.pkgs.isEmpty()) {
            std::fprintf(stderr, "Installed package not found: %s\n", qPrintable(names.join(", ")));
            return 1;
        }
        QStringList ids;
        for (const auto &p : pk.pkgs) ids.append(p.id);
        std::printf("Removing %s...\n", qPrintable(ids.join(", ")));
        std::fflush(stdout);
        if (!pk.exec(bus, "RemovePackages", {quint64(0), ids, false, false})) {
            std::fprintf(stderr, "Fatal error: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        std::printf("Removed successfully.\n");
        return 0;
    }

    std::fprintf(stderr, "pkcon: unsupported command '%s' (try 'pkcon --help')\n", qPrintable(cmd));
    return 1;
}

/* ================= ZYPPER ================= */
int runZypper(const QStringList &rawArgs) {
    QStringList args;
    for (const auto &a : rawArgs) {
        if (a == "-y" || a == "-n" || a == "--non-interactive" || a == "--no-gpg-checks"
                || a == "-u" || a == "-d" || a == "-i") continue;
        args.append(a);
    }
    if (args.isEmpty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
        std::printf(
            "Usage: zypper [options] <command> [args...]\n\n"
            "Commands:\n"
            "  repos, lr                List all defined repositories\n"
            "  addrepo, ar <url> <name> Add a new repository\n"
            "  removerepo, rr <name>    Remove a repository\n"
            "  refresh, ref             Refresh all repositories\n"
            "  search, se <query>       Search for packages\n"
            "  install, in <pkg|rpm>    Install packages or local RPM files\n"
            "  remove, rm <pkg>         Remove installed packages\n"
            "  info, if <pkg>           Show package information\n"
            "  packages, pa             List installed packages\n");
        return 0;
    }
    const QString cmd = args[0];
    if (cmd == "lr" || cmd == "repos") {
        const auto repos = loadRepos();
        std::printf("# | Alias                    | Enabled | URI\n");
        std::printf("--+--------------------------+---------+-----------------------------------------------\n");
        int i = 1;
        for (const auto &r : repos)
            std::printf("%d | %-24s | %-7s | %s\n", i++, qPrintable(r.name), r.enabled ? "Yes" : "No", qPrintable(r.url));
        return 0;
    }
    if ((cmd == "ar" || cmd == "addrepo") && args.size() >= 3) {
        // zypper ar <URI> <alias>
        QString url = args[1], alias = args[2];
        if (!url.startsWith("http://") && !url.startsWith("https://")
                && (alias.startsWith("http://") || alias.startsWith("https://"))) {
            std::swap(url, alias);
        }
        return runSsu({"ar", alias, url});
    }
    if ((cmd == "rr" || cmd == "removerepo") && args.size() >= 2)
        return runSsu({"rr", args[1]});
    if (cmd == "ref" || cmd == "refresh")
        return runPkcon({"refresh", "force"});
    if ((cmd == "se" || cmd == "search") && args.size() >= 2) {
        auto bus = systemBus();
        PkRunner pk;
        if (!pk.exec(bus, "SearchNames", {quint64(0), QStringList(args.mid(1))})) {
            std::fprintf(stderr, "zypper: %s\n", qPrintable(pk.errorText));
            return 1;
        }
        std::printf("S | Name                           | Version              | Summary\n");
        std::printf("--+--------------------------------+----------------------+------------------------------\n");
        for (const auto &p : pk.pkgs) {
            const auto parts = p.id.split(';');
            std::printf("%c | %-30s | %-20s | %s\n",
                        p.info == 1 ? 'i' : ' ',
                        qPrintable(parts.value(0)), qPrintable(parts.value(1)), qPrintable(p.summary));
        }
        return 0;
    }
    if ((cmd == "in" || cmd == "install") && args.size() >= 2) {
        QStringList rpms, pkgs;
        for (const auto &item : args.mid(1)) {
            if (item.endsWith(".rpm", Qt::CaseInsensitive) || QFileInfo::exists(resolveRealPath(item)))
                rpms.append(item);
            else
                pkgs.append(item);
        }
        int rc = 0;
        if (!rpms.isEmpty()) rc |= runPkcon(QStringList{"install-local"} + rpms);
        if (!pkgs.isEmpty()) rc |= runPkcon(QStringList{"install"} + pkgs);
        return rc;
    }
    if ((cmd == "rm" || cmd == "remove") && args.size() >= 2)
        return runPkcon(QStringList{"remove"} + args.mid(1));
    if ((cmd == "info" || cmd == "if") && args.size() >= 2)
        return runPkcon(QStringList{"get-details"} + args.mid(1));
    if (cmd == "pa" || cmd == "packages")
        return runPkcon({"get-packages"});
    if (cmd == "up" || cmd == "update")
        return runPkcon({"get-updates"});

    std::fprintf(stderr, "zypper: unknown command '%s' (try 'zypper --help')\n", qPrintable(cmd));
    return 1;
}

/* ================= SYSTEMCTL ================= */
struct ProcEntry {
    int pid;
    QString cmdline;
};

QList<ProcEntry> scanSailfishProcs() {
    QList<ProcEntry> out;
    QDir proc("/proc");
    for (const auto &name : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool ok = false;
        int pid = name.toInt(&ok);
        if (!ok || pid <= 0) continue;
        QFile f("/proc/" + name + "/cmdline");
        if (!f.open(QIODevice::ReadOnly)) continue;
        QByteArray raw = f.readAll();
        if (raw.isEmpty()) continue;
        raw.replace('\0', ' ');
        out.append({pid, QString::fromUtf8(raw).trimmed()});
    }
    return out;
}

int runSystemctl(const QStringList &rawArgs) {
    QStringList args;
    for (const auto &a : rawArgs) {
        if (a == "--user" || a == "--system" || a == "--no-pager" || a == "-l") continue;
        args.append(a);
    }
    const QString cmd = args.isEmpty() ? QStringLiteral("list-units") : args[0];
    const QString unit = args.size() >= 2 ? args[1] : QString();
    struct SvcDef { const char *unit; const char *match; const char *desc; };
    static const SvcDef svcs[] = {
        {"lipstick.service", "/lipstick ", "Lipstick Wayland Compositor"},
        {"dbus.service", "/dbus-daemon ", "D-Bus Session & Device Message Bus"},
        {"dconf.service", "/dconf-service", "DConf User Preferences Daemon"},
        {"timed.service", "/timed", "Sailfish Time & Alarm Daemon"},
        {"profiled.service", "/profiled", "Sailfish Profile Settings Daemon"},
        {"ambienced.service", "/ambienced", "Sailfish Ambience Theme Daemon"},
        {"ofono.service", "/ofonod ", "oFono Telephony Access Daemon"},
        {"maliit-server.service", "/maliit-server", "Maliit On-Screen Keyboard"},
        {"pulseaudio.service", "/pulseaudio ", "PulseAudio Android Audio Bridge"},
        {"sshd.service", "sfos-sshd", "Dropbear SSH Remote Access Server"},
        {"commhistoryd.service", "/commhistoryd", "Communication History Daemon"},
        {"voicecall-manager.service", "/voicecall-manager", "Voicecall Manager Daemon"},
        {"mission-control-5.service", "/mission-control-5", "Telepathy Mission Control"},
    };
    const auto procs = scanSailfishProcs();
    auto findPid = [&](const char *match) -> int {
        for (const auto &p : procs)
            if (p.cmdline.contains(match)) return p.pid;
        return 0;
    };

    if (cmd == "list-units" || (cmd == "status" && unit.isEmpty())) {
        std::printf("%-30s %-10s %-8s %s\n", "UNIT", "ACTIVE", "PID", "DESCRIPTION");
        for (const auto &s : svcs) {
            int pid = findPid(s.match);
            std::printf("%-30s %-10s %-8s %s\n", s.unit, pid ? "active" : "inactive",
                        pid ? qPrintable(QString::number(pid)) : "-", s.desc);
        }
        return 0;
    }
    const QString normUnit = unit.endsWith(".service") ? unit : unit + ".service";
    for (const auto &s : svcs) {
        const QString uStr = QString::fromLatin1(s.unit);
        if (normUnit == uStr || unit == uStr.left(uStr.size() - 8)) {
            int pid = findPid(s.match);
            if (cmd == "is-active") {
                std::printf("%s\n", pid ? "active" : "inactive");
                return pid ? 0 : 3;
            }
            if (cmd == "status") {
                std::printf("● %s - %s\n", s.unit, s.desc);
                std::printf("   Loaded: loaded (Sailfish Native Session)\n");
                std::printf("   Active: %s\n", pid ? "active (running)" : "inactive (dead)");
                if (pid) std::printf(" Main PID: %d\n", pid);
                return pid ? 0 : 3;
            }
            if (cmd == "start" || cmd == "stop" || cmd == "restart" || cmd == "reload" || cmd == "reload-or-restart") {
                if (uStr == "maliit-server.service" && cmd != "stop") {
                    auto bus = sessionBus();
                    QDBusMessage req = QDBusMessage::createMethodCall(
                        "org.sailfishos.NativeQuick", "/apps",
                        "org.sailfishos.NativeQuick", "RestartKeyboard");
                    QDBusMessage rep = bus.call(req, QDBus::Block, 5000);
                    if (rep.type() == QDBusMessage::ReplyMessage) {
                        std::printf("Restarted %s.\n", s.unit);
                        return 0;
                    }
                    std::fprintf(stderr, "Failed to restart %s: %s\n", s.unit, qPrintable(rep.errorMessage()));
                    return 1;
                }
                std::printf("Service '%s' is managed by Sailfish Native session supervisor (PID %d).\n",
                            s.unit, pid);
                return 0;
            }
        }
    }
    std::fprintf(stderr, "Unit %s could not be found.\n", qPrintable(normUnit));
    return 4;
}

/* ================= MCETOOL ================= */
int runMcetool(const QStringList &) {
    auto bus = systemBus();
    auto query = [&](const QString &member) -> QString {
        QDBusMessage m = QDBusMessage::createMethodCall(
            "com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request", member);
        QDBusMessage r = bus.call(m, QDBus::Block, 3000);
        if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty())
            return r.arguments().first().toString();
        return "unavailable";
    };
    std::printf("Display status:       %s\n", qPrintable(query("get_display_status")));
    std::printf("Touch screen lock:    %s\n", qPrintable(query("get_tklock_mode")));
    std::printf("Battery level:        %s%%\n", qPrintable(query("get_battery_level")));
    std::printf("Charger state:        %s\n", qPrintable(query("get_charger_state")));
    std::printf("Power saving mode:    %s\n", qPrintable(query("get_psm_state")));
    return 0;
}

/* ================= TIMEDCLIENT ================= */
int runTimedClient(const QStringList &) {
    QString tz = QString::fromUtf8(qgetenv("TZ"));
    if (tz.isEmpty() && !runtimeDir().isEmpty()) {
        QFile f(runtimeDir() + "/timed-defaults");
        if (f.open(QIODevice::ReadOnly)) {
            const QString s = QString::fromUtf8(f.readAll());
            int q1 = s.indexOf('"'), q2 = s.indexOf('"', q1 + 1);
            if (q1 >= 0 && q2 > q1) tz = s.mid(q1 + 1, q2 - q1 - 1);
        }
    }
    const QDateTime now = QDateTime::currentDateTime();
    std::printf("Local time: %s\n", qPrintable(now.toString(Qt::ISODate)));
    std::printf("Timezone:   %s\n", qPrintable(tz.isEmpty() ? "UTC" : tz));
    auto bus = sessionBus();
    QDBusMessage m = QDBusMessage::createMethodCall(
        "com.nokia.time", "/com/nokia/time", "com.nokia.time", "get_wall_clock_info");
    QDBusMessage r = bus.call(m, QDBus::Block, 3000);
    std::printf("timed D-Bus: %s\n", r.type() == QDBusMessage::ReplyMessage ? "connected" : "unavailable");
    return 0;
}

/* ================= DBUS-SEND ================= */
int runDbusSend(const QStringList &args) {
    bool useSystem = false;
    bool printReply = false;
    QString dest;
    QStringList pos;
    for (const auto &a : args) {
        if (a == "--system") useSystem = true;
        else if (a == "--session") useSystem = false;
        else if (a.startsWith("--print-reply")) printReply = true;
        else if (a.startsWith("--type=")) continue;
        else if (a.startsWith("--dest=")) dest = a.mid(7);
        else pos.append(a);
    }
    if (dest.isEmpty() || pos.size() < 2) {
        std::fprintf(stderr, "Usage: dbus-send [--system|--session] [--print-reply] --dest=<svc> <path> <iface.member> [type:val...]\n");
        return 1;
    }
    const QString path = pos[0];
    const QString fullMember = pos[1];
    const int dot = fullMember.lastIndexOf('.');
    const QString iface = dot > 0 ? fullMember.left(dot) : QString();
    const QString member = dot > 0 ? fullMember.mid(dot + 1) : fullMember;

    QVariantList callArgs;
    for (int i = 2; i < pos.size(); ++i) {
        const QString &tok = pos[i];
        if (tok.startsWith("string:")) callArgs.append(tok.mid(7));
        else if (tok.startsWith("int32:")) callArgs.append(tok.mid(6).toInt());
        else if (tok.startsWith("uint32:")) callArgs.append(tok.mid(7).toUInt());
        else if (tok.startsWith("int64:")) callArgs.append(tok.mid(6).toLongLong());
        else if (tok.startsWith("uint64:")) callArgs.append(tok.mid(7).toULongLong());
        else if (tok.startsWith("boolean:")) callArgs.append(tok.mid(8) == "true" || tok.mid(8) == "1");
        else if (tok.startsWith("double:")) callArgs.append(tok.mid(7).toDouble());
        else callArgs.append(tok);
    }
    auto bus = useSystem ? systemBus() : sessionBus();
    QDBusMessage msg = QDBusMessage::createMethodCall(dest, path, iface, member);
    msg.setArguments(callArgs);
    if (!printReply) {
        return bus.send(msg) ? 0 : 1;
    }
    QDBusMessage reply = bus.call(msg, QDBus::Block, 10000);
    if (reply.type() == QDBusMessage::ErrorMessage) {
        std::fprintf(stderr, "Error %s: %s\n", qPrintable(reply.errorName()), qPrintable(reply.errorMessage()));
        return 1;
    }
    for (const auto &v : reply.arguments()) {
        if (v.type() == QVariant::StringList) {
            for (const auto &s : v.toStringList()) std::printf("   string \"%s\"\n", qPrintable(s));
        } else {
            std::printf("   %s\n", qPrintable(v.toString()));
        }
    }
    return 0;
}

/* ================= CURL / WGET ================= */
int runHttpClient(const QString &tool, const QStringList &args) {
    QString urlStr, outFile, method = "GET";
    QByteArray postData;
    bool headOnly = false, silent = false, insecure = false, writeRemoteName = false;
    QList<QPair<QByteArray, QByteArray>> headers;

    for (int i = 0; i < args.size(); ++i) {
        const QString &a = args[i];
        if (a == "-h" || a == "--help") {
            std::printf("Usage: %s [-L] [-s] [-I] [-k] [-o file | -O] [-H 'K: V'] [-X METHOD] [-d data] <URL>\n",
                        qPrintable(tool));
            return 0;
        }
        if (a == "-L" || a == "--location" || a == "-f" || a == "-S") continue;
        if (a == "-s" || a == "--silent" || a == "-q" || a == "--quiet") { silent = true; continue; }
        if (a == "-I" || a == "--head") { headOnly = true; method = "HEAD"; continue; }
        if (a == "-k" || a == "--insecure" || a == "--no-check-certificate") { insecure = true; continue; }
        if (a == "-O" && tool == "curl") { writeRemoteName = true; continue; }
        if ((a == "-o" || (a == "-O" && tool == "wget")) && i + 1 < args.size()) { outFile = args[++i]; continue; }
        if (a == "-X" && i + 1 < args.size()) { method = args[++i].toUpper(); continue; }
        if ((a == "-d" || a == "--data") && i + 1 < args.size()) {
            postData = args[++i].toUtf8();
            if (method == "GET") method = "POST";
            continue;
        }
        if ((a == "-H" || a == "--header") && i + 1 < args.size()) {
            const QString h = args[++i];
            int c = h.indexOf(':');
            if (c > 0) headers.append({h.left(c).trimmed().toUtf8(), h.mid(c + 1).trimmed().toUtf8()});
            continue;
        }
        if (!a.startsWith('-')) urlStr = a;
    }
    if (urlStr.isEmpty()) {
        std::fprintf(stderr, "%s: missing URL\n", qPrintable(tool));
        return 1;
    }
    if (tool == "wget" && outFile.isEmpty()) writeRemoteName = true;
    QUrl url = QUrl::fromUserInput(urlStr);
    if (writeRemoteName && outFile.isEmpty()) {
        outFile = QFileInfo(url.path()).fileName();
        if (outFile.isEmpty()) outFile = "index.html";
    }

    configureNetwork();
    QNetworkAccessManager nam;
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::FollowRedirectsAttribute, true);
    req.setRawHeader("User-Agent", tool == "wget" ? "Wget/1.21 (SailfishOS)" : "curl/8.0 (SailfishOS)");
    for (const auto &h : headers) req.setRawHeader(h.first, h.second);

    QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
    QList<QSslCertificate> certs;
    const QString caFile = QString::fromUtf8(qgetenv("SSL_CERT_FILE"));
    if (!caFile.isEmpty()) certs += QSslCertificate::fromPath(caFile);
    certs += QSslCertificate::fromPath("/system/etc/security/cacerts/*", QSsl::Pem, QRegExp::Wildcard);
    if (!certs.isEmpty()) ssl.setCaCertificates(certs);
    if (insecure) ssl.setPeerVerifyMode(QSslSocket::VerifyNone);
    req.setSslConfiguration(ssl);

    QNetworkReply *reply = nullptr;
    if (headOnly || method == "HEAD") reply = nam.head(req);
    else if (method == "POST") reply = nam.post(req, postData);
    else if (method == "PUT") reply = nam.put(req, postData);
    else if (method == "DELETE") reply = nam.deleteResource(req);
    else reply = nam.get(req);

    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(60000);
    loop.exec();

    if (!reply->isFinished()) {
        reply->abort();
        std::fprintf(stderr, "%s: request timed out\n", qPrintable(tool));
        return 28;
    }
    if (reply->error() != QNetworkReply::NoError && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 0) {
        std::fprintf(stderr, "%s: %s\n", qPrintable(tool), qPrintable(reply->errorString()));
        return 1;
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (headOnly) {
        std::printf("HTTP/1.1 %d %s\n", status, qPrintable(reply->attribute(QNetworkRequest::HttpReasonPhraseAttribute).toString()));
        for (const auto &pair : reply->rawHeaderPairs())
            std::printf("%s: %s\n", pair.first.constData(), pair.second.constData());
        return 0;
    }
    const QByteArray body = reply->readAll();
    if (!outFile.isEmpty() && outFile != "-") {
        QFile f(outFile);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            std::fprintf(stderr, "%s: cannot write %s\n", qPrintable(tool), qPrintable(outFile));
            return 1;
        }
        f.write(body);
        if (!silent) std::fprintf(stderr, "Saved %lld bytes to %s (HTTP %d)\n", (long long)body.size(), qPrintable(outFile), status);
    } else {
        std::fwrite(body.constData(), 1, (size_t)body.size(), stdout);
        std::fflush(stdout);
    }
    return 0;
}

int runJournalctl(const QStringList &) {
    std::printf("-- Sailfish Native Session Processes --\n");
    return runSystemctl({"list-units"});
}

int runSailfishQml(const QStringList &args) {
    if (args.isEmpty()) {
        std::fprintf(stderr, "Usage: sailfish-qml <app-name>\n");
        return 1;
    }
    const QString app = args.first();
    QProcess p;
    p.start("invoker", {"--type=silica-qt5", "--id=" + app});
    p.waitForFinished(5000);
    return p.exitCode();
}

/* ================= IP (-j JSON support for Quick Share & Sailfish scripts) ================= */
static int maskPrefixLen(const struct sockaddr *mask, int family) {
    if (!mask) return family == AF_INET6 ? 64 : 24;
    const unsigned char *bytes = nullptr;
    int len = 0;
    if (family == AF_INET) {
        bytes = reinterpret_cast<const unsigned char *>(&reinterpret_cast<const struct sockaddr_in *>(mask)->sin_addr);
        len = 4;
    } else if (family == AF_INET6) {
        bytes = reinterpret_cast<const unsigned char *>(&reinterpret_cast<const struct sockaddr_in6 *>(mask)->sin6_addr);
        len = 16;
    } else {
        return 0;
    }
    int bits = 0;
    for (int i = 0; i < len; ++i) {
        unsigned char b = bytes[i];
        while (b & 0x80) { ++bits; b <<= 1; }
        if (b != 0) break;
    }
    return bits;
}

static QString jsonEsc(const QString &s) {
    QString out;
    out.reserve(s.size() + 4);
    for (QChar c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c.unicode() >= 0x20) out += c;
    }
    return out;
}

int runIp(const QStringList &args) {
    bool jsonMode = false;
    QStringList rest;
    for (const auto &a : args) {
        if (a == "-j" || a == "-json" || a == "--json" || a == "-j4" || a == "-j6") {
            jsonMode = true;
            continue;
        }
        if (a == "-4" || a == "-6" || a == "-o" || a == "-br" || a == "-p" || a == "-pretty") continue;
        rest.append(a);
    }
    if (!jsonMode) {
        const QString bb = runtimeDir().isEmpty() ? QStringLiteral("busybox") : (runtimeDir() + "/busybox");
        QProcess p;
        p.setProcessChannelMode(QProcess::ForwardedChannels);
        p.start(bb, QStringList{"ip"} + args);
        if (!p.waitForStarted(3000)) return 127;
        p.waitForFinished(15000);
        return p.exitCode();
    }

    QString hostWlanIp;
    if (!runtimeDir().isEmpty()) {
        QFile wf(runtimeDir() + "/connectivity/wlan-ip");
        if (wf.open(QIODevice::ReadOnly)) hostWlanIp = QString::fromUtf8(wf.read(128)).trimmed();
    }

    struct AddrRec { QString family, local, scope; int prefixlen; };
    struct IfRec { int index = 0; QString name; unsigned flags = 0; QList<AddrRec> addrs; };
    QList<IfRec> ifaces;
    QMap<QString, int> ifMap;
    auto getIf = [&](const QString &name, unsigned flags) -> IfRec & {
        if (!ifMap.contains(name)) {
            ifMap[name] = ifaces.size();
            IfRec r;
            r.index = ifaces.size() + 1;
            r.name = name;
            r.flags = flags;
            ifaces.append(r);
        }
        return ifaces[ifMap[name]];
    };

    struct ifaddrs *ifaddr = nullptr;
    if (getifaddrs(&ifaddr) == 0 && ifaddr) {
        for (auto *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_name || !ifa->ifa_addr) continue;
            const int fam = ifa->ifa_addr->sa_family;
            if (fam != AF_INET && fam != AF_INET6) continue;
            char buf[INET6_ADDRSTRLEN] = {};
            const void *src = (fam == AF_INET)
                ? static_cast<const void *>(&reinterpret_cast<struct sockaddr_in *>(ifa->ifa_addr)->sin_addr)
                : static_cast<const void *>(&reinterpret_cast<struct sockaddr_in6 *>(ifa->ifa_addr)->sin6_addr);
            if (!inet_ntop(fam, src, buf, sizeof(buf))) continue;
            const QString ip = QString::fromLatin1(buf);
            const QString name = QString::fromLatin1(ifa->ifa_name);
            auto &rec = getIf(name, ifa->ifa_flags);
            QString scope = QStringLiteral("global");
            if (ifa->ifa_flags & IFF_LOOPBACK) scope = QStringLiteral("host");
            else if (fam == AF_INET6 && ip.startsWith("fe80:")) scope = QStringLiteral("link");
            rec.addrs.append({fam == AF_INET ? QStringLiteral("inet") : QStringLiteral("inet6"),
                              ip, scope, maskPrefixLen(ifa->ifa_netmask, fam)});
        }
        freeifaddrs(ifaddr);
    }

    QString defaultDev, defaultIp;
    bool hostIpPresent = false;
    for (const auto &iface : ifaces) {
        for (const auto &a : iface.addrs) {
            if (a.family != "inet" || a.scope == "host") continue;
            if (!hostWlanIp.isEmpty() && a.local == hostWlanIp) {
                hostIpPresent = true;
                defaultDev = iface.name;
                defaultIp = a.local;
            } else if (defaultIp.isEmpty() && (iface.flags & IFF_UP)) {
                if (iface.name.startsWith("wlan") || iface.name.startsWith("swlan") || iface.name.startsWith("eth")) {
                    defaultDev = iface.name;
                    defaultIp = a.local;
                }
            }
        }
    }
    if (!hostWlanIp.isEmpty() && !hostIpPresent) {
        auto &wlan = getIf(QStringLiteral("wlan0"), IFF_UP | IFF_BROADCAST | IFF_MULTICAST | IFF_RUNNING);
        wlan.addrs.append({QStringLiteral("inet"), hostWlanIp, QStringLiteral("global"), 24});
        defaultDev = QStringLiteral("wlan0");
        defaultIp = hostWlanIp;
    }
    if (defaultIp.isEmpty()) {
        for (const auto &iface : ifaces) {
            if (!(iface.flags & IFF_UP) || (iface.flags & IFF_LOOPBACK)) continue;
            for (const auto &a : iface.addrs) {
                if (a.family == "inet") { defaultDev = iface.name; defaultIp = a.local; break; }
            }
            if (!defaultIp.isEmpty()) break;
        }
    }

    const QString obj = rest.value(0);
    if (obj == "route" || obj == "ro" || obj == "r") {
        if (defaultDev.isEmpty() || defaultIp.isEmpty()) {
            std::printf("[]\n");
            return 0;
        }
        QString gw = defaultIp;
        const int lastDot = gw.lastIndexOf('.');
        if (lastDot > 0) gw = gw.left(lastDot) + ".1";
        std::printf("[{\"dst\":\"default\",\"gateway\":\"%s\",\"dev\":\"%s\",\"protocol\":\"dhcp\",\"prefsrc\":\"%s\"}]\n",
                    qPrintable(jsonEsc(gw)), qPrintable(jsonEsc(defaultDev)), qPrintable(jsonEsc(defaultIp)));
        return 0;
    }

    QString filterDev;
    for (int i = 0; i + 1 < rest.size(); ++i) {
        if (rest[i] == "dev") { filterDev = rest[i + 1]; break; }
    }
    std::printf("[");
    bool firstIf = true;
    for (const auto &iface : ifaces) {
        if (!filterDev.isEmpty() && iface.name != filterDev) continue;
        if (!firstIf) std::printf(",");
        firstIf = false;
        QStringList fl;
        if (iface.flags & IFF_LOOPBACK) fl << "\"LOOPBACK\"";
        if (iface.flags & IFF_BROADCAST) fl << "\"BROADCAST\"";
        if (iface.flags & IFF_MULTICAST) fl << "\"MULTICAST\"";
        if (iface.flags & IFF_UP) fl << "\"UP\"";
        if (iface.flags & IFF_RUNNING) fl << "\"LOWER_UP\"";
        const char *state = (iface.flags & IFF_LOOPBACK) ? "UNKNOWN" : ((iface.flags & IFF_UP) ? "UP" : "DOWN");
        std::printf("{\"ifindex\":%d,\"ifname\":\"%s\",\"flags\":[%s],\"operstate\":\"%s\",\"addr_info\":[",
                    iface.index, qPrintable(jsonEsc(iface.name)), qPrintable(fl.join(",")), state);
        bool firstA = true;
        for (const auto &a : iface.addrs) {
            if (!firstA) std::printf(",");
            firstA = false;
            std::printf("{\"family\":\"%s\",\"local\":\"%s\",\"prefixlen\":%d,\"scope\":\"%s\"}",
                        qPrintable(a.family), qPrintable(jsonEsc(a.local)), a.prefixlen, qPrintable(a.scope));
        }
        std::printf("]}");
    }
    std::printf("]\n");
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    QStringList allArgs = app.arguments();
    QString prog = QFileInfo(allArgs.value(0)).fileName();
    QStringList args = allArgs.mid(1);

    if (prog == "sfos-cli" && !args.isEmpty()) {
        prog = args.takeFirst();
    }
    if (prog == "ssu") return runSsu(args);
    if (prog == "pkcon" || prog == "pk") return runPkcon(args);
    if (prog == "zypper") return runZypper(args);
    if (prog == "systemctl" || prog == "systemctl-user") return runSystemctl(args);
    if (prog == "mcetool") return runMcetool(args);
    if (prog == "timedclient-qt5" || prog == "timedclient") return runTimedClient(args);
    if (prog == "dbus-send") return runDbusSend(args);
    if (prog == "curl" || prog == "wget") return runHttpClient(prog, args);
    if (prog == "journalctl") return runJournalctl(args);
    if (prog == "sailfish-qml") return runSailfishQml(args);
    if (prog == "ip") return runIp(args);

    std::printf(
        "Sailfish Native CLI Suite (sfos-cli)\n"
        "Available tools:\n"
        "  ssu, pkcon (pk), zypper, rpm, dconf, systemctl, mcetool,\n"
        "  timedclient-qt5, dbus-send, curl, wget, invoker, xdg-open,\n"
        "  sailfish-qml, journalctl, devel-su, su\n");
    return 0;
}
