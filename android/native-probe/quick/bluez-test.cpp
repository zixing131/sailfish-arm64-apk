// Build-host integration test only. Run under dbus-run-session, never against the host system bus.
#include "bluez.h"
#include <QtCore/qabstractitemmodel.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qtemporarydir.h>
#include <QtCore/qthread.h>
#include <QtQml/qqmlcomponent.h>
#include <QtQml/qqmlengine.h>
#include <csignal>
#include <cstdio>
#include <memory>
#include <sys/wait.h>

namespace {
QByteArray record(const QByteArray &name, bool connected) {
    QByteArray payload;
    QDataStream data(&payload, QIODevice::WriteOnly);
    data.writeRawData("02:00:00:00:00:01", 17);
    data << name << quint32(0x404) << quint8(connected);
    return payload;
}

bool publish(const QByteArray &payload) {
    QLocalSocket socket;
    socket.connectToServer(QDir::current().absoluteFilePath("paired"));
    if (!socket.waitForConnected(1000)) return false;
    QDataStream data(&socket);
    data << quint32(payload.size());
    data.writeRawData(payload.constData(), payload.size());
    return data.status() == QDataStream::Ok && (socket.bytesToWrite() == 0 || socket.waitForBytesWritten(1000));
}

int verify() {
    QQmlEngine engine;
    QQmlComponent probe(&engine);
    probe.setData(R"qml(
        import QtQml 2.2
        import org.kde.bluezqt 1.0 as BluezQt
        QtObject {
            readonly property QtObject manager: BluezQt.Manager
            readonly property bool ready: manager.operational && manager.adapters.length === 1
                                         && manager.adapters[0].powered && !!manager.usableAdapter
            property QtObject paired: BluezQt.DevicesModel { filters: BluezQt.DevicesModelPrivate.PairedDevices }
            readonly property int count: manager.devices.length
            readonly property QtObject item: count ? manager.devices[0] : null
            readonly property string label: item && item.paired && item.adapter && item.address === '02:00:00:00:00:01'
                                            ? item.name : ''
            readonly property bool linked: !!item && item.connected
        }
    )qml", QUrl());
    std::unique_ptr<QObject> state(probe.create());
    if (!state) { fprintf(stderr, "%s\n", qPrintable(probe.errorString())); return 2; }
    auto *manager = state->property("manager").value<QObject *>();
    auto *paired = qobject_cast<QAbstractItemModel *>(state->property("paired").value<QObject *>());
    if (!manager || !paired) return 2;
    auto wait = [&](const QString &name, bool connected) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 3500) {
            QCoreApplication::processEvents();
            if (manager->property("initialized").toBool() && state->property("ready").toBool()
                    && paired->rowCount() == (name.isEmpty() ? 0 : 1) && state->property("count").toInt() == paired->rowCount()
                    && state->property("label").toString() == name && state->property("linked").toBool() == connected) return true;
            QThread::msleep(10);
        }
        fprintf(stderr, "BluezQt fixture: ready=%d count=%d label=%s connected=%d\n", state->property("ready").toBool(),
                state->property("count").toInt(), qPrintable(state->property("label").toString()), state->property("linked").toBool());
        return false;
    };
    if (!wait({}, false)) return 3;
    const auto first = record("Headphones", false);
    if (!publish(first) || !wait("Headphones", false)) return 4;
    const auto second = record("Speaker", true);
    auto invalid = second;
    invalid[0] = '/';
    if (!publish(second + second) || !publish(second.left(second.size() - 1)) || !publish(invalid)) return 5;
    for (int i = 0; i < 25; ++i) { QThread::msleep(10); QCoreApplication::processEvents(); }
    if (!wait("Headphones", false)) return 6;
    if (!publish(second) || !wait("Speaker", true)) return 7;
    if (!publish(first) || !wait("Headphones", false)) return 8;
    if (!publish({}) || !wait({}, false)) return 9;
    puts("BluezQt paired model: add, malformed/duplicate/truncated rejection, rename, connection updates and removal verified");
    return 0;
}
}

int main(int argc, char **argv) {
    QTemporaryDir dir;
    if (argc != 2 || QByteArray(argv[1]) != "--private-test-bus" || qgetenv("DBUS_SESSION_BUS_ADDRESS").isEmpty()
            || !dir.isValid() || !QDir::setCurrent(dir.path())) return 1;
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", qgetenv("DBUS_SESSION_BUS_ADDRESS"));
    const pid_t server = fork();
    if (server < 0) return 1;
    QCoreApplication app(argc, argv);
    if (server == 0) {
        Bluez bridge;
        if (!bridge.start()) _exit(10);
        bridge.update(3);
        QTimer::singleShot(25000, &app, &QCoreApplication::quit);
        _exit(app.exec());
    }
    const int status = verify();
    kill(server, SIGTERM);
    waitpid(server, nullptr, 0);
    return status;
}
