#pragma once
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
    QVariantMap fields;
public:
    bool start() {
        qDBusRegisterMetaType<Interfaces>();
        qDBusRegisterMetaType<Objects>();
        return bus.registerVirtualObject("/", this, QDBusConnection::SubPath) && bus.registerService("org.bluez");
    }
    void update(unsigned state) {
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
            return connection.send(msg.createReply(QVariant::fromValue(objects)));
        }
        if (msg.path() == "/org/bluez") {
            if (msg.interface() == props && msg.member() == "GetAll" && msg.signature() == "s"
                    && managers.contains(msg.arguments().first().toString())) return connection.send(msg.createReply(QVariantMap()));
            if (!managers.contains(msg.interface())) return false;
            return !msg.isReplyRequired() || connection.send(msg.createErrorReply("org.bluez.Error.NotSupported",
                    "Android manages pairing and profile registration"));
        }
        if (fields.isEmpty() || msg.path() != path) return false;
        if (msg.interface() == props && msg.arguments().value(0).toString() == adapter) {
            if (msg.member() == "GetAll" && msg.signature() == "s") return connection.send(msg.createReply(fields));
            if (msg.member() == "Get" && msg.signature() == "ss") {
                auto key = msg.arguments().at(1).toString();
                if (fields.contains(key)) return connection.send(msg.createReply(QVariant::fromValue(QDBusVariant(fields.value(key)))));
            }
        }
        return !msg.isReplyRequired() || connection.send(msg.createErrorReply("org.bluez.Error.NotSupported", "Managed by Android"));
    }
};
