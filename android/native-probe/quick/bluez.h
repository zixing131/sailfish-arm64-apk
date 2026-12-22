#pragma once
#include <QtCore/qdatastream.h>
#include <QtCore/qdir.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qtimer.h>
#include <QtNetwork/qlocalserver.h>
#include <QtNetwork/qlocalsocket.h>
#include <sys/socket.h>
#include <unistd.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbusmetatype.h>
#include <QtDBus/qdbusvirtualobject.h>

// Export an adapter only when Android allows the app to read its power state.
class Bluez final : public QDBusVirtualObject {
    using Interfaces = QMap<QString, QVariantMap>;
    using Objects = QMap<QDBusObjectPath, Interfaces>;
    QDBusConnection bus = QDBusConnection::connectToBus(QString::fromUtf8(qgetenv("DBUS_SYSTEM_BUS_ADDRESS")), "sfos-bluez");
    const QString manager = "org.freedesktop.DBus.ObjectManager", props = "org.freedesktop.DBus.Properties";
    const QString adapter = "org.bluez.Adapter1", path = "/org/bluez/hci0";
    // BluezQt requires both managers to enumerate adapters. Android owns pairing agents and profiles.
    const Interfaces managers{{"org.bluez.AgentManager1", {}}, {"org.bluez.ProfileManager1", {}}};
    const QString device = "org.bluez.Device1";
    using Devices = QMap<QString, QVariantMap>;
    QVariantMap fields;
    Devices devices;
    QLocalServer paired;

    bool decode(const QByteArray &data, Devices &result) const {
        static const QRegularExpression addressPattern("\\A[0-9A-F]{2}(:[0-9A-F]{2}){5}\\z");
        QDataStream in(data);
        while (!in.atEnd()) {
            char raw[17];
            if (in.readRawData(raw, 17) != 17) return false;
            QString address = QString::fromLatin1(raw, 17);
            if (!addressPattern.match(address).hasMatch()) return false;
            qint32 length;
            in >> length;
            if (in.status() != QDataStream::Ok || length < 1 || length > 1024) return false;
            QByteArray label(length, Qt::Uninitialized);
            if (in.readRawData(label.data(), length) != length || label.contains('\0')) return false;
            const QString name = QString::fromUtf8(label);
            quint32 type;
            quint8 connected;
            in >> type >> connected;
            if (in.status() != QDataStream::Ok || name.toUtf8() != label || type > 0x1ffc || connected > 1) return false;
            const auto key = path + "/dev_" + QString(address).replace(':', '_');
            if (result.contains(key)) return false;
            // BluezQt retains the previous Connected state on invalidation; send explicit GATT/audio changes.
            result[key] = {{"Address", address}, {"Name", name}, {"Alias", name}, {"Class", type}, {"Paired", true},
                           {"Adapter", QVariant::fromValue(QDBusObjectPath(path))}, {"Connected", bool(connected)}};
        }
        return true;
    }

    bool setDevices(const Devices &next) {
        bool sent = bus.isConnected();
        for (const auto &key : devices.keys()) if (!next.contains(key)) {
            auto removed = QDBusMessage::createSignal("/", manager, "InterfacesRemoved");
            removed << QVariant::fromValue(QDBusObjectPath(key)) << QStringList{device};
            sent &= bus.send(removed);
        }
        for (auto it = next.cbegin(); it != next.cend(); ++it) {
            if (!devices.contains(it.key())) {
                auto added = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
                added << QVariant::fromValue(QDBusObjectPath(it.key())) << QVariant::fromValue(Interfaces{{device, it.value()}});
                sent &= bus.send(added);
            } else if (devices.value(it.key()) != it.value()) {
                auto change = QDBusMessage::createSignal(it.key(), props, "PropertiesChanged");
                change << device << it.value() << QStringList{};
                sent &= bus.send(change);
            }
        }
        devices = next;
        return sent;
    }

    void receive(QLocalSocket *socket) {
        struct ucred peer{};
        socklen_t length = sizeof(peer);
        if (getsockopt(socket->socketDescriptor(), SOL_SOCKET, SO_PEERCRED, &peer, &length) || length != sizeof(peer)
                || peer.uid != getuid() || peer.pid != getppid()) {
            socket->deleteLater();
            return;
        }
        socket->setReadBufferSize(65540);
        QTimer::singleShot(2000, socket, &QObject::deleteLater);
        auto read = [this, socket] {
            if (socket->bytesAvailable() < 4) return;
            QDataStream header(socket->peek(4));
            quint32 len;
            header >> len;
            if (len > 65536) { socket->abort(); return; }
            if (socket->bytesAvailable() < 4 + len) return;
            Devices next;
            if (socket->bytesAvailable() != 4 + len || (len && !fields.value("Powered").toBool())
                    || !decode(socket->read(4 + len).mid(4), next) || !setDevices(next)) {
                socket->abort();
                return;
            }
            // Acknowledge the accepted snapshot, not a pairing or a physical connection attempt.
            socket->write("\x01", 1);
            socket->disconnectFromServer();
        };
        connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QLocalSocket::readyRead, this, read);
        read();
    }
public:
    bool start() {
        qDBusRegisterMetaType<Interfaces>();
        qDBusRegisterMetaType<Objects>();
        connect(&paired, &QLocalServer::newConnection, this, [this] {
            while (auto *socket = paired.nextPendingConnection()) receive(socket);
        });
        if (!paired.listen(QDir::current().absoluteFilePath("paired"))) return false;
        return bus.registerVirtualObject("/", this, QDBusConnection::SubPath) && bus.registerService("org.bluez");
    }
    void update(unsigned state) {
        if (state != 3 && !devices.isEmpty()) setDevices({});
        if (state < 2) {
            if (fields.isEmpty()) return;
            fields.clear();
            auto removed = QDBusMessage::createSignal("/", manager, "InterfacesRemoved");
            removed << QVariant::fromValue(QDBusObjectPath(path)) << QStringList{adapter};
            bus.send(removed);
            return;
        }
        const bool powered = state == 3;
        if (fields.isEmpty()) {
            fields = {{"Powered", powered}, {"Alias", "Android Bluetooth"}};
            auto added = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
            added << QVariant::fromValue(QDBusObjectPath(path)) << QVariant::fromValue(Interfaces{{adapter, fields}});
            bus.send(added);
        } else if (fields.value("Powered").toBool() != powered) {
            fields["Powered"] = powered;
            auto change = QDBusMessage::createSignal(path, props, "PropertiesChanged");
            change << adapter << QVariantMap{{"Powered", powered}} << QStringList{};
            bus.send(change);
        }
    }
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &connection) override {
        if (msg.path() == "/" && msg.interface() == manager && msg.member() == "GetManagedObjects" && msg.arguments().isEmpty()) {
            Objects objects{{QDBusObjectPath("/org/bluez"), managers}};
            if (!fields.isEmpty()) objects[QDBusObjectPath(path)] = Interfaces{{adapter, fields}};
            for (auto it = devices.cbegin(); it != devices.cend(); ++it)
                objects[QDBusObjectPath(it.key())] = Interfaces{{device, it.value()}};
            return connection.send(msg.createReply(QVariant::fromValue(objects)));
        }
        if (msg.path() == "/org/bluez") {
            if (msg.interface() == props && msg.member() == "GetAll" && msg.signature() == "s"
                    && managers.contains(msg.arguments().first().toString())) return connection.send(msg.createReply(QVariantMap()));
            if (!managers.contains(msg.interface())) return false;
            return !msg.isReplyRequired() || connection.send(msg.createErrorReply("org.bluez.Error.NotSupported",
                    "Android manages pairing and profile registration"));
        }
        const bool isAdapter = msg.path() == path;
        if (fields.isEmpty() || (!isAdapter && !devices.contains(msg.path()))) return false;
        if (msg.interface() == props && msg.arguments().value(0).toString() == (isAdapter ? adapter : device)) {
            const auto values = isAdapter ? fields : devices.value(msg.path());
            if (msg.member() == "GetAll" && msg.signature() == "s") return connection.send(msg.createReply(values));
            if (msg.member() == "Get" && msg.signature() == "ss") {
                auto key = msg.arguments().at(1).toString();
                if (values.contains(key)) return connection.send(msg.createReply(QVariant::fromValue(QDBusVariant(values.value(key)))));
            }
        }
        return !msg.isReplyRequired() || connection.send(msg.createErrorReply("org.bluez.Error.NotSupported", "Managed by Android"));
    }
};
