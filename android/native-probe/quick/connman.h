#pragma once
#include "bluez.h"
#include <QtCore/qfile.h>
#include <QtCore/qfilesystemwatcher.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbusmetatype.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <cstdio>

// ConnMan and oFono both return arrays of (object path, property map).
struct BusEntry { QDBusObjectPath path; QVariantMap properties; };
Q_DECLARE_METATYPE(BusEntry)
inline QDBusArgument &operator<<(QDBusArgument &out, const BusEntry &item) {
    out.beginStructure();
    out << item.path << item.properties;
    out.endStructure();
    return out;
}
inline const QDBusArgument &operator>>(const QDBusArgument &in, BusEntry &item) {
    in.beginStructure();
    in >> item.path >> item.properties;
    in.endStructure();
    return in;
}

// Read-only projection of Android's default network, not a second network controller.
class Connman final : public QDBusVirtualObject {
    using Entries = QMap<QString, QVariantMap>;
    QDBusConnection bus;
    Bluez bluez;
    QFileSystemWatcher watcher;
    QVariantMap manager;
    Entries technologies, services;
    bool gpsPowered = true;
    const QString root = "net.connman.Manager", technology = "net.connman.Technology", service = "net.connman.Service";

    static QVariant entries(const Entries &items) {
        QDBusArgument list;
        list.beginArray(qMetaTypeId<BusEntry>());
        for (auto i = items.cbegin(); i != items.cend(); ++i) list << BusEntry{QDBusObjectPath(i.key()), i.value()};
        list.endArray();
        return QVariant::fromValue(list);
    }
    void changed(const QString &path, const QString &iface, const QVariantMap &old, const QVariantMap &now) {
        for (auto i = now.cbegin(); i != now.cend(); ++i) {
            if (old.value(i.key()) == i.value()) continue;
            auto signal = QDBusMessage::createSignal(path, iface, "PropertyChanged");
            signal << i.key() << QVariant::fromValue(QDBusVariant(i.value()));
            bus.send(signal);
        }
    }
    void update() {
        QFile file("connectivity/network");
        if (!file.open(QIODevice::ReadOnly)) return;
        const auto bytes = file.read(5);
        if (bytes.size() != 4) return;
        const uchar kind = bytes.at(0), flags = bytes.at(1), strength = bytes.at(2), bluetooth = bytes.at(3);
        if (kind > 6 || flags > 31 || (strength > 100 && strength != 255) || bluetooth > 3) return;
        bluez.update(bluetooth);
        const char *types[] = {"", "wifi", "cellular", "ethernet", "vpn", "bluetooth", "unknown"};
        const char *names[] = {"", "Wi-Fi", "Mobile data", "Ethernet", "VPN", "Bluetooth", "Network"};
        const QString type = types[kind];
        const QString state = !kind ? (flags & 8 ? "offline" : "idle") : (flags & 1 ? "online" : "ready");
        // ConnmanQt treats vpn_* as an overlay on a second service. Android exposes one default route, of type vpn.
        const QString id = type == "vpn" ? QStringLiteral("android_vpn") : type + "_android";
        const QString path = kind ? "/net/connman/service/" + id : QString("/");
        QVariantMap properties{{"State", state}, {"OfflineMode", bool(flags & 8)}, {"DefaultService", path}};
        Entries tech, routes;
        if ((flags & 2) || type == "wifi") {
            tech["/net/connman/technology/wifi"] = {{"Type", "wifi"}, {"Name", "Wi-Fi"},
                {"Powered", bool(flags & 4) || type == "wifi"}, {"Connected", type == "wifi"}};
        }
        if (bluetooth) {
            auto &radio = tech["/net/connman/technology/bluetooth"];
            radio = {{"Type", "bluetooth"}, {"Name", "Bluetooth"}, {"Connected", type == "bluetooth"}};
            if (bluetooth >= 2) radio["Powered"] = bluetooth == 3;
        }
        // A validated secondary bearer is not the default service. Never invent a modem, SIM or IP route.
        if (type == "cellular" || (flags & 16))
            tech["/net/connman/technology/cellular"] = {{"Type", "cellular"}, {"Name", "Mobile data"}, {"Connected", true}, {"Powered", true}};
        if (type == "ethernet")
            tech["/net/connman/technology/" + type] = {{"Type", type}, {"Name", names[kind]}, {"Connected", true}, {"Powered", true}};
        tech["/net/connman/technology/gps"] = {{"Type", "gps"}, {"Name", "GPS"}, {"Powered", gpsPowered}, {"Connected", false}};
        if (kind) {
            routes[path] = {{"Type", type}, {"Name", QString("Android %1").arg(names[kind])}, {"State", state},
                            {"Available", true}, {"Immutable", true}};
            if (strength != 255) routes[path]["Strength"] = QVariant::fromValue(strength);
        }
        if (manager == properties && tech == technologies && routes == services) return;
        properties.swap(manager);
        tech.swap(technologies);
        routes.swap(services);
        fprintf(stderr, "SFOS_CONNMAN type=%s state=%s\n", types[kind], qPrintable(state));
        if (properties.isEmpty()) return;
        for (auto i = tech.cbegin(); i != tech.cend(); ++i) {
            if (technologies.contains(i.key())) continue;
            auto signal = QDBusMessage::createSignal("/", root, "TechnologyRemoved");
            signal << QVariant::fromValue(QDBusObjectPath(i.key()));
            bus.send(signal);
        }
        for (auto i = technologies.cbegin(); i != technologies.cend(); ++i) {
            if (tech.contains(i.key())) changed(i.key(), technology, tech.value(i.key()), i.value());
            else {
                auto signal = QDBusMessage::createSignal("/", root, "TechnologyAdded");
                signal << QVariant::fromValue(QDBusObjectPath(i.key())) << i.value();
                bus.send(signal);
            }
        }
        if (routes != services) {
            QList<QDBusObjectPath> removed;
            for (const auto &old : routes.keys()) if (!services.contains(old)) removed << QDBusObjectPath(old);
            auto signal = QDBusMessage::createSignal("/", root, "ServicesChanged");
            signal << entries(services) << QVariant::fromValue(removed);
            bus.send(signal);
            if (routes.contains(path)) changed(path, service, routes.value(path), services.value(path));
        }
        changed("/", root, properties, manager);
    }
public:
    Connman(const QDBusConnection &connection, QObject *parent) : QDBusVirtualObject(parent), bus(connection) {
        connect(&watcher, &QFileSystemWatcher::directoryChanged, this, [this] { update(); });
    }
    bool start() {
        if (!bluez.start()) fprintf(stderr, "SFOS_BLUEZ=unavailable\n");
        if (!watcher.addPath("connectivity")) return false;
        update();
        return !manager.isEmpty() && bus.registerVirtualObject("/", this, QDBusConnection::SubPath) && bus.registerService("net.connman");
    }
    void setGpsPowered(bool on) {
        if (gpsPowered == on) return;
        gpsPowered = on;
        const QString gpsPath = QStringLiteral("/net/connman/technology/gps");
        const QVariantMap old = technologies.value(gpsPath);
        QVariantMap now{{"Type", "gps"}, {"Name", "GPS"}, {"Powered", gpsPowered}, {"Connected", false}};
        technologies.insert(gpsPath, now);
        if (!old.isEmpty()) changed(gpsPath, technology, old, now);
    }
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &connection) override {
        const auto iface = msg.interface(), path = msg.path(), method = msg.member();
        const bool atRoot = path == "/" && iface == root;
        const bool atService = iface == service && services.contains(path);
        if (!atRoot && !atService && !(iface == technology && technologies.contains(path))) return false;
        if (msg.arguments().isEmpty()) {
            if (method == "GetProperties") {
                auto fields = atRoot ? manager : atService ? services.value(path) : technologies.value(path);
                return connection.send(msg.createReply(fields));
            }
            if (atRoot && method == "GetTechnologies") return connection.send(msg.createReply(entries(technologies)));
            if (atRoot && method == "GetServices") return connection.send(msg.createReply(entries(services)));
            if (atRoot && method == "GetTetheringClientsDetails") return connection.send(msg.createReply(QVariantMap()));
            if (atService && method == "CheckAccess") {
                auto reply = msg.createReply();
                reply << uint(0) << uint(0) << uint(0x20); // GetProperties only.
                return connection.send(reply);
            }
        }
        return !msg.isReplyRequired() || connection.send(msg.createErrorReply("net.connman.Error.NotSupported", "Managed by Android"));
    }
};
