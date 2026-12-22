// Build-host integration test only. Run under dbus-run-session, never against the host system bus.
#include "connman.h"
#include <QtCore/qsavefile.h>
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

bool publish(const QByteArray &payload, bool accepted = true) {
    QLocalSocket socket;
    socket.connectToServer(QDir::current().absoluteFilePath("paired"));
    if (!socket.waitForConnected(1000)) return false;
    QDataStream data(&socket);
    data << quint32(payload.size());
    data.writeRawData(payload.constData(), payload.size());
    if (data.status() != QDataStream::Ok || (socket.bytesToWrite() && !socket.waitForBytesWritten(1000))) return false;
    if (!socket.bytesAvailable()) socket.waitForReadyRead(1000);
    if (!accepted) return !socket.bytesAvailable() && socket.state() == QLocalSocket::UnconnectedState;
    return socket.readAll() == QByteArray(1, '\x01');
}

bool snapshot(char route, char flags) {
    QSaveFile state("connectivity/network");
    const char bytes[] = {route, flags, char(255), 3};
    return state.open(QIODevice::WriteOnly) && state.write(bytes, 4) == 4 && state.commit();
}

int verify() {
    QQmlEngine engine;
    QQmlComponent probe(&engine);
    probe.setData(R"qml(
        import QtQml 2.2
        import org.kde.bluezqt 1.0 as BluezQt
        import Connman 0.2
        QtObject {
            property NetworkManager routes: NetworkManager {}
            property NetworkTechnology mobile: NetworkTechnology { path: Connman.cellularTechnologyPath }
            readonly property string primary: routes.defaultRoute ? routes.defaultRoute.type : ''
            readonly property bool secondary: mobile.available && mobile.powered && mobile.connected
            readonly property string connectivity: routes.state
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
    if (!publish(second + second, false) || !publish(second.left(second.size() - 1), false) || !publish(invalid, false)) return 5;
    for (int i = 0; i < 25; ++i) { QThread::msleep(10); QCoreApplication::processEvents(); }
    if (!wait("Headphones", false)) return 6;
    if (!publish(second) || !wait("Speaker", true)) return 7;
    if (!publish(first) || !wait("Headphones", false)) return 8;
    if (!publish({}) || !wait({}, false)) return 9;
    puts("BluezQt paired model: add, malformed/duplicate/truncated rejection, rename, connection updates and removal verified");
    auto route = [&](int type, int flags, const QString &expected, bool mobile, const QString &status) {
        if (!snapshot(type, flags)) return false;
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 3000) {
            QCoreApplication::processEvents();
            if (state->property("primary").toString() == expected && state->property("secondary").toBool() == mobile
                    && state->property("connectivity").toString() == status) return true;
            QThread::msleep(10);
        }
        fprintf(stderr, "ConnMan fixture: type=%d route=%s mobile=%d state=%s\n", type,
                qPrintable(state->property("primary").toString()), state->property("secondary").toBool(),
                qPrintable(state->property("connectivity").toString()));
        return false;
    };
    if (!route(1, 7, "wifi", false, "online") || !route(1, 23, "wifi", true, "online")
            || !route(2, 23, "cellular", true, "online") || !route(2, 6, "cellular", true, "ready")
            || !route(4, 23, "vpn", true, "online") || !route(4, 7, "vpn", false, "online")
            || !route(0, 8, "", false, "offline") || !route(1, 7, "wifi", false, "online")) return 11;
    puts("ConnMan fixture: Wi-Fi, secondary cellular, cellular default, unvalidated, VPN, loss and recovery verified");
    return 0;
}
}

int main(int argc, char **argv) {
    QTemporaryDir dir;
    if (argc != 2 || QByteArray(argv[1]) != "--private-test-bus" || qgetenv("DBUS_SESSION_BUS_ADDRESS").isEmpty()
            || !dir.isValid() || !QDir::setCurrent(dir.path())) return 1;
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", qgetenv("DBUS_SESSION_BUS_ADDRESS"));
    if (!QDir().mkdir("connectivity") || !snapshot(1, 7)) return 1;
    const pid_t server = fork();
    if (server < 0) return 1;
    QCoreApplication app(argc, argv);
    if (server == 0) {
        qDBusRegisterMetaType<BusEntry>();
        qDBusRegisterMetaType<QList<QDBusObjectPath>>();
        auto network = QDBusConnection::connectToBus(qgetenv("DBUS_SYSTEM_BUS_ADDRESS"), "test-connman");
        Connman bridge(network, nullptr);
        if (!bridge.start()) _exit(10);
        QTimer::singleShot(25000, &app, &QCoreApplication::quit);
        _exit(app.exec());
    }
    const int status = verify();
    kill(server, SIGTERM);
    waitpid(server, nullptr, 0);
    return status;
}
