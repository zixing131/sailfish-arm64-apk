#include <QtCore/qabstractitemmodel.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qdir.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qeventloop.h>
#include <QtCore/qtimer.h>
#include <QtCore/quuid.h>
#include <QtQml/qqmlcomponent.h>
#include <QtQml/qqmlengine.h>
#include <cstdio>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

static bool privateTest() {
    const auto dir = QDir::current();
    const auto home = qgetenv("HOME");
    struct stat root, device, user;
    if (qgetenv("SFOS_DEVICE_TESTS") != "1" || dir.dirName() != "alarm-test" || home.isEmpty()
            || !QDir::isAbsolutePath(QString::fromUtf8(home)) || QDir::home().canonicalPath() != dir.canonicalPath()
            || !QFileInfo(".timed/events.data").isFile() || home.contains('%') || home.contains(',') || home.contains(';')
            || stat(".", &root) || root.st_uid != geteuid() || (root.st_mode & 0077)) return false;
    const auto prefix = "unix:path=" + home + '/';
    return qgetenv("DBUS_SYSTEM_BUS_ADDRESS") == prefix + "device-bus"
        && qgetenv("DBUS_SESSION_BUS_ADDRESS") == prefix + "user-bus"
        && !lstat("device-bus", &device) && S_ISSOCK(device.st_mode) && device.st_uid == root.st_uid
        && !lstat("user-bus", &user) && S_ISSOCK(user.st_mode) && user.st_uid == root.st_uid
        && (device.st_dev != user.st_dev || device.st_ino != user.st_ino);
}

static bool waitFor(QObject *object, const char *signal, const char *method = nullptr) {
    QEventLoop loop;
    if (!QObject::connect(object, signal, &loop, SLOT(quit()), Qt::QueuedConnection)) return false;
    QTimer::singleShot(4000, &loop, [&loop] { loop.exit(1); });
    if (method && !QMetaObject::invokeMethod(object, method)) return false;
    return loop.exec() == 0;
}

int main(int argc, char **argv) {
    if (argc != 1 || !privateTest()) return 1;
    QCoreApplication app(argc, argv);
    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.setData(R"qml(
        import QtQml 2.2
        import Nemo.Alarms 1.0
        AlarmsModel { function draft() { return createAlarm() } }
    )qml", QUrl());
    if (!component.isReady()) return 2;

    const QString title = "SFOS-alarm-test-" + QUuid::createUuid().toString();
    int id = 0;
    for (int pass = 0; pass < 3; ++pass) {
        std::unique_ptr<QObject> instance(component.create());
        auto *model = qobject_cast<QAbstractItemModel *>(instance.get());
        if (!model || (!model->property("populated").toBool() && !waitFor(model, SIGNAL(populatedChanged())))
                || !model->property("populated").toBool()) return 3;
        if (model->rowCount() != (pass == 1 ? 1 : 0)) return 4;
        if (pass == 2) break;

        QVariant item;
        if (pass == 0) {
            if (!QMetaObject::invokeMethod(model, "draft", Q_RETURN_ARG(QVariant, item))) return 5;
        } else {
            const int role = model->roleNames().key("alarm", -1);
            if (role < 0) return 6;
            item = model->data(model->index(0, 0), role);
        }
        auto *alarm = item.value<QObject *>();
        if (!alarm || alarm->property("id") != QVariant(id)) return 7;
        if (pass == 0) {
            if (!alarm->setProperty("enabled", false) || !alarm->setProperty("title", title)
                    || !alarm->setProperty("hour", 12) || !alarm->setProperty("minute", 34)) return 8;
        }
        if (alarm->property("enabled") != QVariant(false) || alarm->property("countdown") != QVariant(false)
                || alarm->property("title").toString() != title || alarm->property("hour").toInt() != 12
                || alarm->property("minute").toInt() != 34 || alarm->property("second") != QVariant(0)) return 9;
        if (pass == 0) {
            if (!waitFor(alarm, SIGNAL(saved()), "save")) return 10;
            id = alarm->property("id").toInt();
            if (!id) return 11;
        } else {
            // deleted() is local; only a fresh timed query on the next pass confirms cancellation.
            if (!waitFor(alarm, SIGNAL(deleted()), "deleteAlarm")) return 12;
        }
    }
    puts("SFOS_ALARM_CHECK=disabled-save-reload-delete");
    return 0;
}
