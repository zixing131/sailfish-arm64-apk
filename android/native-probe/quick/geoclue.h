#pragma once
#include <QtCore/qbytearray.h>
#include <QtCore/qdir.h>
#include <QtCore/qjsondocument.h>
#include <QtCore/qjsonobject.h>
#include <QtCore/qmap.h>
#include <QtCore/qnumeric.h>
#include <QtCore/qset.h>
#include <QtCore/qtimer.h>
#include <QtDBus/qdbusargument.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbusmetatype.h>
#include <QtDBus/qdbusservicewatcher.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <QtNetwork/qlocalsocket.h>
#include <cmath>
#include <cstdio>
#include <functional>

// GeoClue 1 Accuracy struct: D-Bus signature "(idd)".
struct GeoclueAccuracy {
    qint32 level = 0;      // 0=None, 5=Street, 6=Detailed (GPS)
    double horizontal = 0; // meters (or NaN)
    double vertical = 0;   // meters (or NaN)
};
Q_DECLARE_METATYPE(GeoclueAccuracy)

inline QDBusArgument &operator<<(QDBusArgument &out, const GeoclueAccuracy &acc) {
    out.beginStructure();
    out << acc.level << acc.horizontal << acc.vertical;
    out.endStructure();
    return out;
}

inline const QDBusArgument &operator>>(const QDBusArgument &in, GeoclueAccuracy &acc) {
    in.beginStructure();
    in >> acc.level >> acc.horizontal >> acc.vertical;
    in.endStructure();
    return in;
}

// Native GeoClue 1 D-Bus Master & Android GPS Provider backed by HostLocation.java (<work>/loc-bridge).
// Serves Qt5Positioning (libqtposition_geoclue.so), Organic Maps, Sailfish Browser, Weather, etc.
class Geoclue final : public QDBusVirtualObject {
    QDBusConnection bus = QDBusConnection::connectToBus(
            QString::fromUtf8(qgetenv("DBUS_SESSION_BUS_ADDRESS")), "sfos-geoclue");
    QDBusServiceWatcher watcher;
    QLocalSocket bridge;
    QByteArray rxBuf;
    int bridgeRetries = 0;

    static constexpr const char *kService = "org.freedesktop.Geoclue.Master";
    static constexpr const char *kMasterPath = "/org/freedesktop/Geoclue/Master";
    static constexpr const char *kProviderPath = "/org/freedesktop/Geoclue/Providers/Android";
    static constexpr const char *kProviderName = "Android GPS";
    static constexpr const char *kProviderDesc = "Android Location Service";

    struct Client {
        QString owner;
        QString path;
        int refs = 0;
        bool posStarted = false;
    };
    int nextClientId = 1;
    QMap<QString, Client> clients;     // path -> Client
    QMap<QString, int> providerRefs;   // sender -> ref count on kProviderPath

    bool hostEnabled = true;
    bool hostHasPerm = false;
    bool stateInitialized = false;
    bool trackingActive = false;
    int updateIntervalMs = 1000;
    std::function<void(bool)> stateCallback;

    struct Fix {
        bool valid = false;
        qint32 posFields = 0;
        qint32 velFields = 0;
        qint32 timestamp = 0;
        double lat = 0.0;
        double lon = 0.0;
        double alt = 0.0;
        GeoclueAccuracy accuracy{0, qQNaN(), qQNaN()};
        double speedKnots = 0.0;
        double bearing = 0.0;
    } lastFix;

    void watchOwner(const QString &owner) {
        if (!owner.isEmpty() && !watcher.watchedServices().contains(owner))
            watcher.addWatchedService(owner);
    }

    int totalActiveClients() const {
        int total = 0;
        for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
            if (it->posStarted || it->refs > 0) total++;
        }
        for (auto it = providerRefs.cbegin(); it != providerRefs.cend(); ++it) {
            if (it.value() > 0) total++;
        }
        return total;
    }

    void sendBridgeJson(const QJsonObject &obj) {
        if (bridge.state() != QLocalSocket::ConnectedState) return;
        const QByteArray payload = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        const quint32 len = quint32(payload.size());
        char hdr[4] = {
            char((len >> 24) & 0xFF),
            char((len >> 16) & 0xFF),
            char((len >> 8) & 0xFF),
            char(len & 0xFF)
        };
        bridge.write(hdr, 4);
        bridge.write(payload);
        bridge.flush();
    }

    void syncTracking() {
        const bool want = totalActiveClients() > 0;
        if (want == trackingActive) return;
        trackingActive = want;
        fprintf(stderr, "SFOS_LOC_TRACKING=%d interval=%d\n", int(want), updateIntervalMs);
        if (want) {
            sendBridgeJson(QJsonObject{{"cmd", "start"}, {"interval_ms", updateIntervalMs}});
        } else {
            sendBridgeJson(QJsonObject{{"cmd", "stop"}});
        }
        emitStatusChanged(currentStatus());
    }

    qint32 currentStatus() const {
        if (!hostEnabled) return 1; // GEOCLUE_STATUS_UNAVAILABLE
        if (lastFix.valid) return 3; // GEOCLUE_STATUS_AVAILABLE
        return trackingActive ? 2 : 3; // GEOCLUE_STATUS_ACQUIRING : AVAILABLE
    }

    void emitStatusChanged(qint32 status) {
        auto sig = QDBusMessage::createSignal(kProviderPath, "org.freedesktop.Geoclue", "StatusChanged");
        sig << status;
        bus.send(sig);
    }

    void emitProviderChanged(const QString &clientPath) {
        if (!clients.contains(clientPath)) return;
        auto sig = QDBusMessage::createSignal(clientPath, "org.freedesktop.Geoclue.MasterClient", "PositionProviderChanged");
        if (hostEnabled) {
            sig << QString::fromLatin1(kProviderName)
                << QString::fromLatin1(kProviderDesc)
                << QString::fromLatin1(kService)
                << QString::fromLatin1(kProviderPath);
        } else {
            sig << QString() << QString() << QString() << QString();
        }
        bus.send(sig);
    }

    void broadcastFix() {
        if (!lastFix.valid) return;
        auto emitOn = [this](const QString &objPath) {
            // QtPositioning's geoclue plugin caches VelocityChanged and attaches it to the subsequent PositionChanged.
            if (lastFix.velFields != 0) {
                auto vel = QDBusMessage::createSignal(objPath, "org.freedesktop.Geoclue.Velocity", "VelocityChanged");
                vel << lastFix.velFields << lastFix.timestamp << lastFix.speedKnots << lastFix.bearing << 0.0;
                bus.send(vel);
            }
            auto pos = QDBusMessage::createSignal(objPath, "org.freedesktop.Geoclue.Position", "PositionChanged");
            pos << lastFix.posFields << lastFix.timestamp << lastFix.lat << lastFix.lon << lastFix.alt
                << QVariant::fromValue(lastFix.accuracy);
            bus.send(pos);
        };
        emitOn(QString::fromLatin1(kProviderPath));
        for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
            if (it->posStarted) emitOn(it.key());
        }
    }

    void handleBridgePacket(const QByteArray &raw) {
        const auto doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) return;
        const auto obj = doc.object();
        const QString evt = obj.value("evt").toString();
        if (evt == "state") {
            const bool en = obj.value("enabled").toBool(true);
            const bool perm = obj.value("hasPerm").toBool(false);
            const bool firstState = !stateInitialized;
            const bool changed = firstState || (en != hostEnabled);
            stateInitialized = true;
            hostEnabled = en;
            hostHasPerm = perm;
            if (changed) {
                if (stateCallback) stateCallback(hostEnabled);
                emitStatusChanged(currentStatus());
                for (auto it = clients.cbegin(); it != clients.cend(); ++it) {
                    if (it->posStarted) emitProviderChanged(it.key());
                }
            }
        } else if (evt == "fix") {
            const double lat = obj.value("lat").toDouble(qQNaN());
            const double lon = obj.value("lon").toDouble(qQNaN());
            if (std::isnan(lat) || std::isnan(lon)) return;
            Fix f;
            f.valid = true;
            f.posFields = 1 | 2; // Latitude | Longitude
            f.lat = lat;
            f.lon = lon;
            if (obj.value("hasAlt").toBool()) {
                f.posFields |= 4; // Altitude
                f.alt = obj.value("alt").toDouble(0.0);
            }
            f.timestamp = qint32(obj.value("timeSec").toDouble(0.0));
            const bool sat = obj.value("satellite").toBool(false);
            f.accuracy.level = sat ? 6 : 5; // Accuracy::Detailed : Accuracy::Street
            f.accuracy.horizontal = obj.value("hasAcc").toBool() ? obj.value("hAcc").toDouble(qQNaN()) : qQNaN();
            f.accuracy.vertical = obj.value("hasVAcc").toBool() ? obj.value("vAcc").toDouble(qQNaN()) : qQNaN();
            if (obj.value("hasSpeed").toBool()) {
                f.velFields |= 1; // Speed (GeoClue expects knots; Qt converts knots * 1852 / 3600 -> m/s)
                f.speedKnots = obj.value("speedMps").toDouble(0.0) * 3600.0 / 1852.0;
            }
            if (obj.value("hasBearing").toBool()) {
                f.velFields |= 2; // Direction (degrees)
                f.bearing = obj.value("bearing").toDouble(0.0);
            }
            const bool first = !lastFix.valid;
            lastFix = f;
            if (first) emitStatusChanged(3);
            broadcastFix();
        }
    }

    void connectBridge() {
        const QString sock = QDir::current().absoluteFilePath("loc-bridge");
        if (!QFile::exists(sock)) {
            if (++bridgeRetries < 25) QTimer::singleShot(200, this, [this] { connectBridge(); });
            return;
        }
        bridge.connectToServer(sock);
    }

    void onOwnerUnregistered(const QString &owner) {
        bool removedAny = false;
        for (auto it = clients.begin(); it != clients.end();) {
            if (it->owner == owner) {
                it = clients.erase(it);
                removedAny = true;
            } else {
                ++it;
            }
        }
        if (providerRefs.remove(owner) > 0) removedAny = true;
        if (removedAny) syncTracking();
    }

public:
    explicit Geoclue(QObject *parent = nullptr)
        : QDBusVirtualObject(parent), watcher(QString(), bus, QDBusServiceWatcher::WatchForUnregistration) {
        qDBusRegisterMetaType<GeoclueAccuracy>();
        connect(&watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &s) {
            onOwnerUnregistered(s);
        });
        connect(&bridge, &QLocalSocket::connected, this, [this] {
            fprintf(stderr, "SFOS_LOC_BRIDGE=connected\n");
            if (trackingActive) {
                sendBridgeJson(QJsonObject{{"cmd", "start"}, {"interval_ms", updateIntervalMs}});
            }
        });
        connect(&bridge, &QLocalSocket::readyRead, this, [this] {
            rxBuf.append(bridge.readAll());
            while (rxBuf.size() >= 4) {
                const quint32 len = (quint32(uchar(rxBuf[0])) << 24)
                        | (quint32(uchar(rxBuf[1])) << 16)
                        | (quint32(uchar(rxBuf[2])) << 8)
                        | quint32(uchar(rxBuf[3]));
                if (len == 0 || len > 65536) { rxBuf.clear(); break; }
                if (rxBuf.size() < int(4 + len)) break;
                const QByteArray payload = rxBuf.mid(4, int(len));
                rxBuf.remove(0, int(4 + len));
                handleBridgePacket(payload);
            }
        });
        connect(&bridge, static_cast<void (QLocalSocket::*)(QLocalSocket::LocalSocketError)>(&QLocalSocket::error),
                this, [this](QLocalSocket::LocalSocketError) {
            if (++bridgeRetries < 25) QTimer::singleShot(250, this, [this] { connectBridge(); });
        });
    }

    void setStateCallback(std::function<void(bool)> cb) { stateCallback = std::move(cb); }

    bool start() {
        if (!bus.isConnected()) return false;
        if (!bus.registerVirtualObject("/org/freedesktop/Geoclue", this, QDBusConnection::SubPath)) return false;
        if (!bus.registerService(kService)) return false;
        fprintf(stderr, "SFOS_GEOCLUE=ready\n");
        connectBridge();
        return true;
    }

    QString introspect(const QString &path) const override {
        if (path == kMasterPath) {
            return QStringLiteral(
                "<node>"
                "<interface name=\"org.freedesktop.Geoclue.Master\">"
                "  <method name=\"Create\"><arg name=\"path\" type=\"o\" direction=\"out\"/></method>"
                "</interface>"
                "</node>");
        }
        if (path == kProviderPath) {
            return QStringLiteral(
                "<node>"
                "<interface name=\"org.freedesktop.Geoclue\">"
                "  <method name=\"AddReference\"/>"
                "  <method name=\"RemoveReference\"/>"
                "  <method name=\"SetOptions\"><arg name=\"options\" type=\"a{sv}\" direction=\"in\"/></method>"
                "  <method name=\"GetStatus\"><arg name=\"status\" type=\"i\" direction=\"out\"/></method>"
                "  <method name=\"GetProviderInfo\"><arg name=\"name\" type=\"s\" direction=\"out\"/><arg name=\"description\" type=\"s\" direction=\"out\"/></method>"
                "  <signal name=\"StatusChanged\"><arg name=\"status\" type=\"i\"/></signal>"
                "</interface>"
                "<interface name=\"org.freedesktop.Geoclue.Position\">"
                "  <method name=\"GetPosition\">"
                "    <arg name=\"fields\" type=\"i\" direction=\"out\"/><arg name=\"timestamp\" type=\"i\" direction=\"out\"/>"
                "    <arg name=\"latitude\" type=\"d\" direction=\"out\"/><arg name=\"longitude\" type=\"d\" direction=\"out\"/>"
                "    <arg name=\"altitude\" type=\"d\" direction=\"out\"/><arg name=\"accuracy\" type=\"(idd)\" direction=\"out\"/>"
                "  </method>"
                "  <signal name=\"PositionChanged\">"
                "    <arg name=\"fields\" type=\"i\"/><arg name=\"timestamp\" type=\"i\"/>"
                "    <arg name=\"latitude\" type=\"d\"/><arg name=\"longitude\" type=\"d\"/>"
                "    <arg name=\"altitude\" type=\"d\"/><arg name=\"accuracy\" type=\"(idd)\"/>"
                "  </signal>"
                "</interface>"
                "<interface name=\"org.freedesktop.Geoclue.Velocity\">"
                "  <method name=\"GetVelocity\">"
                "    <arg name=\"fields\" type=\"i\" direction=\"out\"/><arg name=\"timestamp\" type=\"i\" direction=\"out\"/>"
                "    <arg name=\"speed\" type=\"d\" direction=\"out\"/><arg name=\"direction\" type=\"d\" direction=\"out\"/><arg name=\"climb\" type=\"d\" direction=\"out\"/>"
                "  </method>"
                "  <signal name=\"VelocityChanged\">"
                "    <arg name=\"fields\" type=\"i\"/><arg name=\"timestamp\" type=\"i\"/>"
                "    <arg name=\"speed\" type=\"d\"/><arg name=\"direction\" type=\"d\"/><arg name=\"climb\" type=\"d\"/>"
                "  </signal>"
                "</interface>"
                "</node>");
        }
        return QStringLiteral(
            "<node>"
            "<interface name=\"org.freedesktop.Geoclue\">"
            "  <method name=\"AddReference\"/><method name=\"RemoveReference\"/>"
            "  <method name=\"SetOptions\"><arg name=\"options\" type=\"a{sv}\" direction=\"in\"/></method>"
            "  <method name=\"GetStatus\"><arg name=\"status\" type=\"i\" direction=\"out\"/></method>"
            "  <method name=\"GetProviderInfo\"><arg name=\"name\" type=\"s\" direction=\"out\"/><arg name=\"description\" type=\"s\" direction=\"out\"/></method>"
            "</interface>"
            "<interface name=\"org.freedesktop.Geoclue.MasterClient\">"
            "  <method name=\"SetRequirements\"><arg name=\"accuracyLevel\" type=\"i\" direction=\"in\"/><arg name=\"time\" type=\"i\" direction=\"in\"/><arg name=\"requireUpdates\" type=\"b\" direction=\"in\"/><arg name=\"allowedResources\" type=\"i\" direction=\"in\"/></method>"
            "  <method name=\"PositionStart\"/><method name=\"AddressStart\"/>"
            "  <method name=\"GetPositionProvider\"><arg name=\"name\" type=\"s\" direction=\"out\"/><arg name=\"description\" type=\"s\" direction=\"out\"/><arg name=\"service\" type=\"s\" direction=\"out\"/><arg name=\"path\" type=\"s\" direction=\"out\"/></method>"
            "  <method name=\"GetAddressProvider\"><arg name=\"name\" type=\"s\" direction=\"out\"/><arg name=\"description\" type=\"s\" direction=\"out\"/><arg name=\"service\" type=\"s\" direction=\"out\"/><arg name=\"path\" type=\"s\" direction=\"out\"/></method>"
            "  <signal name=\"PositionProviderChanged\"><arg name=\"name\" type=\"s\"/><arg name=\"description\" type=\"s\"/><arg name=\"service\" type=\"s\"/><arg name=\"path\" type=\"s\"/></signal>"
            "</interface>"
            "</node>");
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &conn) override {
        const QString iface = msg.interface();
        const QString path = msg.path();
        const QString method = msg.member();
        const QString sender = msg.service();

        if (path == kMasterPath && (iface == "org.freedesktop.Geoclue.Master" || iface.isEmpty()) && method == "Create") {
            const QString cpath = QStringLiteral("/org/freedesktop/Geoclue/Master/client%1").arg(nextClientId++);
            clients.insert(cpath, Client{sender, cpath, 0, false});
            watchOwner(sender);
            auto reply = msg.createReply();
            reply << QVariant::fromValue(QDBusObjectPath(cpath));
            return conn.send(reply);
        }

        if (iface == "org.freedesktop.Geoclue.MasterClient" && clients.contains(path)) {
            auto &c = clients[path];
            if (method == "SetRequirements") {
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == "PositionStart") {
                c.posStarted = true;
                syncTracking();
                const bool ok = !msg.isReplyRequired() || conn.send(msg.createReply());
                QTimer::singleShot(0, this, [this, path] { emitProviderChanged(path); });
                return ok;
            }
            if (method == "AddressStart") {
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == "GetPositionProvider") {
                auto reply = msg.createReply();
                if (hostEnabled) {
                    reply << QString::fromLatin1(kProviderName) << QString::fromLatin1(kProviderDesc)
                          << QString::fromLatin1(kService) << QString::fromLatin1(kProviderPath);
                } else {
                    reply << QString() << QString() << QString() << QString();
                }
                return conn.send(reply);
            }
            if (method == "GetAddressProvider") {
                auto reply = msg.createReply();
                reply << QString() << QString() << QString() << QString();
                return conn.send(reply);
            }
        }

        if (iface == "org.freedesktop.Geoclue" && (path == kProviderPath || clients.contains(path))) {
            if (method == "AddReference") {
                watchOwner(sender);
                if (path == kProviderPath) {
                    providerRefs[sender] = providerRefs.value(sender) + 1;
                } else {
                    clients[path].refs++;
                }
                syncTracking();
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == "RemoveReference") {
                if (path == kProviderPath) {
                    const int n = providerRefs.value(sender) - 1;
                    if (n <= 0) providerRefs.remove(sender);
                    else providerRefs[sender] = n;
                } else if (clients.contains(path)) {
                    auto &c = clients[path];
                    if (--c.refs <= 0) clients.remove(path);
                }
                syncTracking();
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == "SetOptions") {
                if (!msg.arguments().isEmpty()) {
                    const auto map = qdbus_cast<QVariantMap>(msg.arguments().first());
                    if (map.contains("UpdateInterval")) {
                        int iv = map.value("UpdateInterval").toInt();
                        if (iv < 500) iv = 500;
                        if (iv > 60000) iv = 60000;
                        if (iv != updateIntervalMs) {
                            updateIntervalMs = iv;
                            if (trackingActive) sendBridgeJson(QJsonObject{{"cmd", "interval"}, {"ms", updateIntervalMs}});
                        }
                    }
                }
                return !msg.isReplyRequired() || conn.send(msg.createReply());
            }
            if (method == "GetStatus") {
                auto reply = msg.createReply();
                reply << currentStatus();
                return conn.send(reply);
            }
            if (method == "GetProviderInfo") {
                auto reply = msg.createReply();
                reply << QString::fromLatin1(kProviderName) << QString::fromLatin1(kProviderDesc);
                return conn.send(reply);
            }
        }

        if (iface == "org.freedesktop.Geoclue.Position" && (path == kProviderPath || clients.contains(path))) {
            if (method == "GetPosition") {
                auto reply = msg.createReply();
                if (lastFix.valid) {
                    reply << lastFix.posFields << lastFix.timestamp << lastFix.lat << lastFix.lon << lastFix.alt
                          << QVariant::fromValue(lastFix.accuracy);
                } else {
                    reply << qint32(0) << qint32(0) << 0.0 << 0.0 << 0.0
                          << QVariant::fromValue(GeoclueAccuracy{0, 0.0, 0.0});
                }
                return conn.send(reply);
            }
        }

        if (iface == "org.freedesktop.Geoclue.Velocity" && (path == kProviderPath || clients.contains(path))) {
            if (method == "GetVelocity") {
                auto reply = msg.createReply();
                if (lastFix.valid && lastFix.velFields != 0) {
                    reply << lastFix.velFields << lastFix.timestamp << lastFix.speedKnots << lastFix.bearing << 0.0;
                } else {
                    reply << qint32(0) << qint32(0) << 0.0 << 0.0 << 0.0;
                }
                return conn.send(reply);
            }
        }

        return false;
    }
};
