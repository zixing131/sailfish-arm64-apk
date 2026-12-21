#include <QtCore/qcoreapplication.h>
#include <QtCore/qdir.h>
#include <QtCore/qeventloop.h>
#include <QtCore/qstandardpaths.h>
#include <QtCore/qtimer.h>
#include <QtDBus/qdbusconnection.h>
#include <QtQml/qqmlcomponent.h>
#include <QtQml/qqmlengine.h>
#include <cerrno>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

// The runtime supplies SQLite but the Qt build kit has no SQLite development headers.
extern "C" {
struct sqlite3;
int sqlite3_open_v2(const char *, sqlite3 **, int, const char *);
int sqlite3_exec(sqlite3 *, const char *, int (*)(void *, int, char **, char **), void *, char **);
int sqlite3_close(sqlite3 *);
}

static bool schemaReady(const QByteArray &path) {
    sqlite3 *db = nullptr;
    const int readOnly = 1;
    bool ok = sqlite3_open_v2(path.constData(), &db, readOnly, nullptr) == 0;
    auto scalar = [db](const char *sql, int expected) {
        int n = -1;
        auto read = [](void *out, int columns, char **values, char **) {
            if (columns != 1 || !values[0]) return 1;
            *static_cast<int *>(out) = QByteArray(values[0]).toInt();
            return 0;
        };
        return sqlite3_exec(db, sql, read, &n, nullptr) == 0 && n == expected;
    };
    ok = ok && scalar("PRAGMA user_version", 24)
        && scalar("SELECT count(*) FROM sqlite_master WHERE type='table' AND name IN ('Contacts','Collections','Details')", 3);
    return sqlite3_close(db) == 0 && ok;
}

// The engine creates its SQLite schema before acquiring the normal shared writer lock.
int main(int argc, char **argv) {
    if (argc != 2 || QByteArray(argv[1]) != "--init-private-contacts" || qgetenv("SFOS_CONTACTS_IPC") != "1") return 1;
    alarm(10);
    QCoreApplication app(argc, argv);
    const auto root = QDir::currentPath().toUtf8();
    const auto home = QDir::home().canonicalPath();
    const auto appDir = QFileInfo(home).absolutePath();
    const auto data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    struct stat ipc{};
    if (QFileInfo(home).fileName() != "files" || !root.startsWith((appDir + "/cache/").toUtf8())
            || data != QDir::homePath() + "/.local/share" || !qgetenv("LIBCONTACTS_TEST_MODE").isEmpty()
            || lstat("ipc", &ipc) || !S_ISDIR(ipc.st_mode) || ipc.st_uid != geteuid() || (ipc.st_mode & 07777) != 0700
            || qgetenv("DBUS_SYSTEM_BUS_ADDRESS") != "unix:path=" + root + "/device-bus"
            || qgetenv("DBUS_SESSION_BUS_ADDRESS") != "unix:path=" + root + "/user-bus"
            || !QDBusConnection::systemBus().isConnected() || !QDBusConnection::sessionBus().isConnected()) return 2;
    const auto path = (home + "/.local/share/system/privileged/Contacts/qtcontacts-sqlite/contacts.db").toUtf8();
    auto valid = [&] {
        const QFileInfo f(QString::fromUtf8(path));
        return f.isFile() && f.canonicalFilePath().toUtf8() == path && f.ownerId() == geteuid() && schemaReady(path);
    };
    struct stat existing{};
    if (!lstat(path, &existing)) return valid() ? 0 : 3;
    if (errno != ENOENT) return 4;
    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.setData("import QtQml 2.2\nimport org.nemomobile.contacts 1.0\nPeopleModel {}", QUrl());
    std::unique_ptr<QObject> model(component.create());
    if (!model) return 5;
    QEventLoop wait;
    if (!QObject::connect(model.get(), SIGNAL(populatedChanged()), &wait, SLOT(quit()))) return 6;
    QTimer::singleShot(7000, &wait, SLOT(quit()));
    if (!model->property("populated").toBool()) wait.exec();
    return model->property("populated").toBool() && valid() ? 0 : 7;
}
