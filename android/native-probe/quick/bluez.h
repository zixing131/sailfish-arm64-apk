#pragma once
#include <QtCore/qdatastream.h>
#include <QtCore/qdir.h>
#include <QtCore/qjsonarray.h>
#include <QtCore/qjsondocument.h>
#include <QtCore/qjsonobject.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qsocketnotifier.h>
#include <QtCore/qtimer.h>
#include <QtNetwork/qlocalserver.h>
#include <QtNetwork/qlocalsocket.h>
#include <QtDBus/qdbusargument.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbusmetatype.h>
#include <QtDBus/qdbuspendingcall.h>
#include <QtDBus/qdbusservicewatcher.h>
#include <QtDBus/qdbusunixfiledescriptor.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// Full BlueZ 5 D-Bus bridge backed by Android native Bluetooth/BLE/GATT/RFCOMM (HostBluetooth.java).
class Bluez final : public QDBusVirtualObject {
    using Interfaces = QMap<QString, QVariantMap>;
    using Objects = QMap<QDBusObjectPath, Interfaces>;
    using Devices = QMap<QString, QVariantMap>;

    QDBusConnection bus = QDBusConnection::connectToBus(QString::fromUtf8(qgetenv("DBUS_SYSTEM_BUS_ADDRESS")), "sfos-bluez");
    QDBusServiceWatcher watcher;
    const QString manager = "org.freedesktop.DBus.ObjectManager";
    const QString props = "org.freedesktop.DBus.Properties";
    const QString adapter = "org.bluez.Adapter1";
    const QString advMgr = "org.bluez.LEAdvertisingManager1";
    const QString gattMgr = "org.bluez.GattManager1";
    const QString profMgr = "org.bluez.ProfileManager1";
    const QString deviceIface = "org.bluez.Device1";
    const QString gattSvcIface = "org.bluez.GattService1";
    const QString gattChrIface = "org.bluez.GattCharacteristic1";
    const QString path = "/org/bluez/hci0";
    const Interfaces managers{{"org.bluez.AgentManager1", {}}, {"org.bluez.ProfileManager1", {}}};

    QVariantMap fields;
    QString adapterAddress = QStringLiteral("02:00:00:00:00:00");
    QString adapterName = QStringLiteral("Android Bluetooth");
    bool hasLe = true;
    bool bridgeHasAdapter = false;
    bool discovering = false;
    QString discoveryOwner;
    QStringList discoveryUuids;

    Devices pairedDevices;
    Devices scannedDevices;
    struct RemoteGattChar {
        QString devPath, svcPath, svcUuid, chrUuid;
    };
    QMap<QString, QVariantMap> remoteGattSvcs; // svcPath -> GattService1 props
    QMap<QString, RemoteGattChar> remoteGattChars; // chrPath -> info

    struct RegAdv { QString owner, objPath, key; };
    struct RegGatt { QString owner, objPath, key; };
    struct RegProfile { QString owner, objPath, uuid, role; bool listening = false; };
    QMap<QString, RegAdv> regAdvs;       // key = owner + "|" + objPath
    QMap<QString, RegGatt> regGatts;     // key = owner + "|" + objPath
    QMap<QString, RegProfile> regProfs;  // key = owner + "|" + objPath

    QLocalServer paired;

    // HostBluetooth AF_UNIX bridge (JSON frames + SCM_RIGHTS RFCOMM fds).
    int bridgeFd = -1;
    QSocketNotifier *bridgeNotifier = nullptr;
    QByteArray rxBuf;
    QList<int> rxFds;
    int nextReqId = 1;
    int bridgeRetries = 0;
    QMap<int, std::function<void(bool, QString, QString, int)>> pendingReqs;

    static QString devPathForMac(const QString &base, const QString &mac) {
        return base + "/dev_" + QString(mac).toUpper().replace(':', '_');
    }

    static QString macFromDevPath(const QString &base, const QString &devPath) {
        const QString pfx = base + "/dev_";
        if (!devPath.startsWith(pfx)) return {};
        QString mac = devPath.mid(pfx.size());
        if (mac.contains('/')) mac = mac.left(mac.indexOf('/'));
        return mac.replace('_', ':').toUpper();
    }

    QVariantMap advMgrProps() const {
        return {
            {"ActiveInstances", QVariant::fromValue(uchar(regAdvs.size()))},
            {"SupportedInstances", QVariant::fromValue(uchar(5))},
            {"SupportedIncludes", QStringList{}}
        };
    }

    QVariantMap mergedDeviceProps(const QString &devPath) const {
        QVariantMap m;
        if (scannedDevices.contains(devPath)) m = scannedDevices.value(devPath);
        if (pairedDevices.contains(devPath)) {
            const auto pm = pairedDevices.value(devPath);
            for (auto it = pm.cbegin(); it != pm.cend(); ++it) m.insert(it.key(), it.value());
        }
        return m;
    }

    bool hasDevice(const QString &devPath) const {
        return pairedDevices.contains(devPath) || scannedDevices.contains(devPath);
    }

    void watchOwner(const QString &owner) {
        if (!owner.isEmpty() && !watcher.watchedServices().contains(owner))
            watcher.addWatchedService(owner);
    }

    void onOwnerVanished(const QString &owner) {
        watcher.removeWatchedService(owner);
        for (auto it = regAdvs.begin(); it != regAdvs.end(); ) {
            if (it->owner == owner) {
                sendBridge({{"cmd", "adv_stop"}, {"key", it->key}});
                it = regAdvs.erase(it);
            } else ++it;
        }
        for (auto it = regGatts.begin(); it != regGatts.end(); ) {
            if (it->owner == owner) {
                sendBridge({{"cmd", "gatt_srv_clear"}, {"key", it->key}});
                it = regGatts.erase(it);
            } else ++it;
        }
        for (auto it = regProfs.begin(); it != regProfs.end(); ) {
            if (it->owner == owner) {
                if (it->listening) sendBridge({{"cmd", "rfcomm_unlisten"}, {"uuid", it->uuid}});
                it = regProfs.erase(it);
            } else ++it;
        }
        if (discovering && discoveryOwner == owner) {
            discovering = false;
            discoveryOwner.clear();
            sendBridge({{"cmd", "scan_stop"}});
            updateAdapterProp("Discovering", false);
        }
    }

    void updateAdapterProp(const QString &key, const QVariant &val) {
        if (fields.isEmpty() || fields.value(key) == val) return;
        fields[key] = val;
        auto change = QDBusMessage::createSignal(path, props, "PropertiesChanged");
        change << adapter << QVariantMap{{key, val}} << QStringList{};
        bus.send(change);
    }

    /* ================= HostBluetooth Socket Bridge ================= */
    void connectBridge() {
        if (bridgeFd >= 0) return;
        const QByteArray sp = QDir::current().absoluteFilePath("bt-bridge").toUtf8();
        struct sockaddr_un su{};
        if (sp.size() >= int(sizeof(su.sun_path))) return;
        int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return;
        su.sun_family = AF_UNIX;
        std::memcpy(su.sun_path, sp.constData(), size_t(sp.size()) + 1);
        if (::connect(fd, reinterpret_cast<struct sockaddr *>(&su), sizeof(su)) != 0) {
            ::close(fd);
            if (++bridgeRetries <= 40) {
                QTimer::singleShot(200, this, [this] { connectBridge(); });
            }
            return;
        }
        const int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        bridgeFd = fd;
        bridgeNotifier = new QSocketNotifier(bridgeFd, QSocketNotifier::Read, this);
        QObject::connect(bridgeNotifier, &QSocketNotifier::activated, this, [this] { onBridgeReadable(); });
        fprintf(stderr, "SFOS_BLUEZ_BRIDGE=connected\n");
    }

    void closeBridge() {
        if (bridgeNotifier) {
            bridgeNotifier->setEnabled(false);
            bridgeNotifier->deleteLater();
            bridgeNotifier = nullptr;
        }
        if (bridgeFd >= 0) {
            ::close(bridgeFd);
            bridgeFd = -1;
        }
        for (int fd : rxFds) ::close(fd);
        rxFds.clear();
        rxBuf.clear();
        const auto pending = pendingReqs;
        pendingReqs.clear();
        for (const auto &cb : pending) cb(false, "Bluetooth bridge disconnected", {}, -1);
    }

    bool sendBridge(const QJsonObject &obj) {
        if (bridgeFd < 0) connectBridge();
        if (bridgeFd < 0) return false;
        const QByteArray body = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        QByteArray pkt;
        pkt.reserve(4 + body.size());
        const quint32 len = quint32(body.size());
        pkt.append(char((len >> 24) & 0xff));
        pkt.append(char((len >> 16) & 0xff));
        pkt.append(char((len >> 8) & 0xff));
        pkt.append(char(len & 0xff));
        pkt.append(body);
        int sent = 0;
        for (int tries = 0; sent < pkt.size() && tries < 64; ++tries) {
            const ssize_t n = ::send(bridgeFd, pkt.constData() + sent, size_t(pkt.size() - sent), MSG_NOSIGNAL);
            if (n > 0) sent += int(n);
            else if (errno == EINTR) continue;
            else if (errno == EAGAIN || errno == EWOULDBLOCK) { ::usleep(1000); continue; }
            else { closeBridge(); return false; }
        }
        return sent == pkt.size();
    }

    int sendBridgeReq(QJsonObject obj, std::function<void(bool, QString, QString, int)> cb) {
        const int id = nextReqId++;
        obj.insert("id", id);
        if (!sendBridge(obj)) {
            cb(false, "Android Bluetooth bridge unavailable", {}, -1);
            return -1;
        }
        pendingReqs[id] = std::move(cb);
        QTimer::singleShot(15000, this, [this, id] {
            if (pendingReqs.contains(id)) {
                auto fn = pendingReqs.take(id);
                fn(false, "Android Bluetooth operation timed out", {}, -1);
            }
        });
        return id;
    }

    void onBridgeReadable() {
        while (bridgeFd >= 0) {
            char data[16384];
            char ctrl[CMSG_SPACE(sizeof(int) * 4)]{};
            struct iovec iov{data, sizeof(data)};
            struct msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = ctrl;
            msg.msg_controllen = sizeof(ctrl);
            const ssize_t n = ::recvmsg(bridgeFd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                closeBridge();
                return;
            }
            if (n == 0) {
                closeBridge();
                return;
            }
            for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                    const int count = int((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                    const int *fds = reinterpret_cast<const int *>(CMSG_DATA(cm));
                    for (int i = 0; i < count; ++i) rxFds.append(fds[i]);
                }
            }
            rxBuf.append(data, int(n));
            while (rxBuf.size() >= 4) {
                const quint32 len = (quint32(uchar(rxBuf.at(0))) << 24) | (quint32(uchar(rxBuf.at(1))) << 16)
                                  | (quint32(uchar(rxBuf.at(2))) << 8) | quint32(uchar(rxBuf.at(3)));
                if (len == 0 || len > 512 * 1024) { closeBridge(); return; }
                if (rxBuf.size() < 4 + int(len)) break;
                const QByteArray payload = rxBuf.mid(4, int(len));
                rxBuf.remove(0, 4 + int(len));
                const auto doc = QJsonDocument::fromJson(payload);
                if (doc.isObject()) handleBridgeEvent(doc.object());
            }
        }
    }

    void handleBridgeEvent(const QJsonObject &ev) {
        const QString type = ev.value("type").toString();
        if (type == "adapter") {
            const bool present = ev.value("present").toBool(true);
            bridgeHasAdapter = present;
            const QString addr = ev.value("address").toString().toUpper();
            if (!addr.isEmpty()) adapterAddress = addr;
            const QString name = ev.value("name").toString();
            if (!name.isEmpty()) adapterName = name;
            hasLe = ev.value("le").toBool(true);
            if (present) {
                const bool powered = ev.value("powered").toBool(false);
                if (fields.isEmpty()) {
                    update(powered ? 3 : 2);
                } else {
                    updateAdapterProp("Address", adapterAddress);
                    updateAdapterProp("Name", adapterName);
                    updateAdapterProp("Alias", adapterName);
                    updateAdapterProp("Powered", powered);
                }
            }
            return;
        }
        if (type == "reply") {
            const int id = ev.value("id").toInt(-1);
            if (pendingReqs.contains(id)) {
                auto fn = pendingReqs.take(id);
                fn(ev.value("ok").toBool(), ev.value("error").toString(), ev.value("data").toString(), -1);
            }
            return;
        }
        if (type == "rfcomm_out") {
            const int id = ev.value("id").toInt(-1);
            int fd = rxFds.isEmpty() ? -1 : rxFds.takeFirst();
            if (pendingReqs.contains(id)) {
                auto fn = pendingReqs.take(id);
                fn(ev.value("ok").toBool() && fd >= 0, ev.value("error").toString(), ev.value("addr").toString(), fd);
            } else if (fd >= 0) {
                ::close(fd);
            }
            return;
        }
        if (type == "rfcomm_in") {
            int fd = rxFds.isEmpty() ? -1 : rxFds.takeFirst();
            if (fd < 0) return;
            const QString uuid = ev.value("uuid").toString().toLower();
            const QString addr = ev.value("addr").toString().toUpper();
            const QString devPath = ensureClassicPeer(addr);
            bool delivered = false;
            for (const auto &p : regProfs) {
                if (p.uuid == uuid && p.role != "client") {
                    deliverNewConnection(p, devPath, fd);
                    delivered = true;
                    break;
                }
            }
            ::close(fd);
            if (!delivered) fprintf(stderr, "SFOS_BLUEZ_RFCOMM_UNHANDLED uuid=%s\n", qPrintable(uuid));
            return;
        }
        if (type == "scan") {
            const QString addr = ev.value("addr").toString().toUpper();
            if (addr.isEmpty()) return;
            const QString devPath = devPathForMac(path, addr);
            const bool isNew = !hasDevice(devPath);
            QVariantMap dev = scannedDevices.value(devPath);
            dev["Address"] = addr;
            const QString name = ev.value("name").toString();
            if (!name.isEmpty()) { dev["Name"] = name; dev["Alias"] = name; }
            else if (!dev.contains("Alias")) dev["Alias"] = addr;
            dev["Adapter"] = QVariant::fromValue(QDBusObjectPath(path));
            if (!dev.contains("Paired")) dev["Paired"] = false;
            if (!dev.contains("Connected")) dev["Connected"] = false;
            if (!dev.contains("ServicesResolved")) dev["ServicesResolved"] = false;
            QVariantMap sd;
            const QJsonObject sdObj = ev.value("serviceData").toObject();
            for (auto it = sdObj.constBegin(); it != sdObj.constEnd(); ++it) {
                sd.insert(it.key().toLower(), QByteArray::fromBase64(it.value().toString().toLatin1()));
            }
            dev["ServiceData"] = sd;
            scannedDevices[devPath] = dev;
            if (isNew) {
                auto added = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
                added << QVariant::fromValue(QDBusObjectPath(devPath))
                      << QVariant::fromValue(Interfaces{{deviceIface, mergedDeviceProps(devPath)}});
                bus.send(added);
            } else {
                auto ch = QDBusMessage::createSignal(devPath, props, "PropertiesChanged");
                ch << deviceIface << QVariantMap{{"ServiceData", sd}} << QStringList{};
                bus.send(ch);
            }
            return;
        }
        if (type == "gatt_conn") {
            const QString addr = ev.value("addr").toString().toUpper();
            const QString devPath = devPathForMac(path, addr);
            const bool connected = ev.value("connected").toBool();
            if (!connected) {
                clearRemoteGatt(devPath);
                if (scannedDevices.contains(devPath)) {
                    scannedDevices[devPath]["Connected"] = false;
                    scannedDevices[devPath]["ServicesResolved"] = false;
                    auto ch = QDBusMessage::createSignal(devPath, props, "PropertiesChanged");
                    ch << deviceIface << QVariantMap{{"Connected", false}, {"ServicesResolved", false}} << QStringList{};
                    bus.send(ch);
                }
                return;
            }
            clearRemoteGatt(devPath);
            const QJsonArray svcs = ev.value("services").toArray();
            int sIdx = 1;
            for (const auto &sv : svcs) {
                const QJsonObject sObj = sv.toObject();
                const QString svcUuid = sObj.value("uuid").toString().toLower();
                const QString svcPath = QString("%1/service%2").arg(devPath).arg(sIdx++, 4, 16, QChar('0'));
                QVariantMap sProps{
                    {"UUID", svcUuid},
                    {"Primary", true},
                    {"Device", QVariant::fromValue(QDBusObjectPath(devPath))}
                };
                remoteGattSvcs[svcPath] = sProps;
                auto sAdd = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
                sAdd << QVariant::fromValue(QDBusObjectPath(svcPath))
                     << QVariant::fromValue(Interfaces{{gattSvcIface, sProps}});
                bus.send(sAdd);

                int cIdx = 1;
                for (const auto &cv : sObj.value("chars").toArray()) {
                    const QString chrUuid = cv.toString().toLower();
                    const QString chrPath = QString("%1/char%2").arg(svcPath).arg(cIdx++, 4, 16, QChar('0'));
                    remoteGattChars[chrPath] = {devPath, svcPath, svcUuid, chrUuid};
                    QVariantMap cProps{
                        {"UUID", chrUuid},
                        {"Service", QVariant::fromValue(QDBusObjectPath(svcPath))},
                        {"Flags", QStringList{"read"}}
                    };
                    auto cAdd = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
                    cAdd << QVariant::fromValue(QDBusObjectPath(chrPath))
                         << QVariant::fromValue(Interfaces{{gattChrIface, cProps}});
                    bus.send(cAdd);
                }
            }
            if (scannedDevices.contains(devPath)) {
                scannedDevices[devPath]["Connected"] = true;
                scannedDevices[devPath]["ServicesResolved"] = true;
                auto ch = QDBusMessage::createSignal(devPath, props, "PropertiesChanged");
                ch << deviceIface << QVariantMap{{"Connected", true}, {"ServicesResolved", true}} << QStringList{};
                bus.send(ch);
            }
        }
    }

    void clearRemoteGatt(const QString &devPath) {
        for (auto it = remoteGattChars.begin(); it != remoteGattChars.end(); ) {
            if (it->devPath == devPath) {
                auto rem = QDBusMessage::createSignal("/", manager, "InterfacesRemoved");
                rem << QVariant::fromValue(QDBusObjectPath(it.key())) << QStringList{gattChrIface};
                bus.send(rem);
                it = remoteGattChars.erase(it);
            } else ++it;
        }
        for (auto it = remoteGattSvcs.begin(); it != remoteGattSvcs.end(); ) {
            if (it.key().startsWith(devPath + "/")) {
                auto rem = QDBusMessage::createSignal("/", manager, "InterfacesRemoved");
                rem << QVariant::fromValue(QDBusObjectPath(it.key())) << QStringList{gattSvcIface};
                bus.send(rem);
                it = remoteGattSvcs.erase(it);
            } else ++it;
        }
    }

    QString ensureClassicPeer(const QString &mac) {
        const QString up = mac.toUpper();
        const QString devPath = devPathForMac(path, up);
        if (!hasDevice(devPath)) {
            QVariantMap dev{
                {"Address", up},
                {"Name", up},
                {"Alias", up},
                {"Adapter", QVariant::fromValue(QDBusObjectPath(path))},
                {"Paired", false},
                {"Connected", false},
                {"ServicesResolved", false}
            };
            scannedDevices[devPath] = dev;
            auto added = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
            added << QVariant::fromValue(QDBusObjectPath(devPath))
                  << QVariant::fromValue(Interfaces{{deviceIface, dev}});
            bus.send(added);
        }
        return devPath;
    }

    void inspectNearbyMac(const QByteArray &raw) {
        // Nearby BLE v2 regular advertisement: [0x48][3B hash][4B len][0x23][3B hash][4B id][1B infoLen][info][6B classicMac]
        if (raw.size() < 25) return;
        const uchar hdr = uchar(raw.at(0));
        if ((hdr >> 5) != 2 || (hdr & 2) != 0) return;
        const quint32 bodyLen = (quint32(uchar(raw.at(4))) << 24) | (quint32(uchar(raw.at(5))) << 16)
                              | (quint32(uchar(raw.at(6))) << 8) | quint32(uchar(raw.at(7)));
        if (bodyLen < 15 || 8 + int(bodyLen) > raw.size()) return;
        if (uchar(raw.at(8)) != 0x23) return;
        const int infoLen = uchar(raw.at(16));
        if (infoLen < 17 || 9 + infoLen + 6 > int(bodyLen)) return;
        const int macOff = 8 + 9 + infoLen;
        bool anyNonZero = false;
        for (int i = 0; i < 6; ++i) if (uchar(raw.at(macOff + i)) != 0) anyNonZero = true;
        if (!anyNonZero) return;
        const QString mac = QString("%1:%2:%3:%4:%5:%6")
            .arg(uchar(raw.at(macOff + 0)), 2, 16, QChar('0'))
            .arg(uchar(raw.at(macOff + 1)), 2, 16, QChar('0'))
            .arg(uchar(raw.at(macOff + 2)), 2, 16, QChar('0'))
            .arg(uchar(raw.at(macOff + 3)), 2, 16, QChar('0'))
            .arg(uchar(raw.at(macOff + 4)), 2, 16, QChar('0'))
            .arg(uchar(raw.at(macOff + 5)), 2, 16, QChar('0')).toUpper();
        ensureClassicPeer(mac);
    }

    void deliverNewConnection(const RegProfile &prof, const QString &devPath, int fd) {
        QDBusUnixFileDescriptor dbusFd(fd);
        if (!dbusFd.isValid()) return;
        auto call = QDBusMessage::createMethodCall(prof.owner, prof.objPath, "org.bluez.Profile1", "NewConnection");
        call << QVariant::fromValue(QDBusObjectPath(devPath))
             << QVariant::fromValue(dbusFd)
             << QVariantMap{};
        bus.asyncCall(call, 10000);
    }

    static QString extractObjPath(const QVariant &v) {
        if (v.canConvert<QDBusObjectPath>()) return v.value<QDBusObjectPath>().path();
        if (v.canConvert<QDBusVariant>()) return extractObjPath(v.value<QDBusVariant>().variant());
        return v.toString();
    }

    static QVariantMap unpackVariantMap(const QVariant &v) {
        if (v.canConvert<QDBusVariant>()) return unpackVariantMap(v.value<QDBusVariant>().variant());
        if (v.canConvert<QVariantMap>()) return v.toMap();
        QVariantMap out;
        if (v.canConvert<QDBusArgument>()) {
            const auto arg = v.value<QDBusArgument>();
            if (arg.currentType() == QDBusArgument::MapType) {
                arg.beginMap();
                while (!arg.atEnd()) {
                    arg.beginMapEntry();
                    QString key;
                    QDBusVariant val;
                    arg >> key >> val;
                    arg.endMapEntry();
                    out.insert(key, val.variant());
                }
                arg.endMap();
            }
        }
        return out;
    }

    static QByteArray unpackByteArray(const QVariant &v) {
        if (v.type() == QVariant::ByteArray) return v.toByteArray();
        if (v.canConvert<QDBusVariant>()) return unpackByteArray(v.value<QDBusVariant>().variant());
        if (v.canConvert<QDBusArgument>()) {
            QByteArray bytes;
            const auto arg = v.value<QDBusArgument>();
            arg >> bytes;
            return bytes;
        }
        return {};
    }

    /* ================= Existing Paired Devices Snapshot ================= */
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
            result[key] = {{"Address", address}, {"Name", name}, {"Alias", name}, {"Class", type}, {"Paired", true},
                           {"Adapter", QVariant::fromValue(QDBusObjectPath(path))}, {"Connected", bool(connected)}};
        }
        return true;
    }

    bool setDevices(const Devices &next) {
        bool sent = bus.isConnected();
        for (const auto &key : pairedDevices.keys()) if (!next.contains(key) && !scannedDevices.contains(key)) {
            auto removed = QDBusMessage::createSignal("/", manager, "InterfacesRemoved");
            removed << QVariant::fromValue(QDBusObjectPath(key)) << QStringList{deviceIface};
            sent &= bus.send(removed);
        }
        for (auto it = next.cbegin(); it != next.cend(); ++it) {
            if (!pairedDevices.contains(it.key()) && !scannedDevices.contains(it.key())) {
                auto added = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
                added << QVariant::fromValue(QDBusObjectPath(it.key())) << QVariant::fromValue(Interfaces{{deviceIface, it.value()}});
                sent &= bus.send(added);
            } else if (pairedDevices.value(it.key()) != it.value()) {
                auto change = QDBusMessage::createSignal(it.key(), props, "PropertiesChanged");
                change << deviceIface << it.value() << QStringList{};
                sent &= bus.send(change);
            }
        }
        pairedDevices = next;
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
            socket->write("\x01", 1);
            socket->disconnectFromServer();
        };
        connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
        connect(socket, &QLocalSocket::readyRead, this, read);
        read();
    }

    /* ================= Async BlueZ Manager Methods ================= */
    void handleRegisterAdvertisement(const QDBusMessage &msg, const QDBusConnection &conn) {
        const QString owner = msg.service();
        const QString advPath = extractObjPath(msg.arguments().at(0));
        const QString key = owner + "|" + advPath;
        msg.setDelayedReply(true);
        watchOwner(owner);
        auto getProps = QDBusMessage::createMethodCall(owner, advPath, props, "GetAll");
        getProps << QStringLiteral("org.bluez.LEAdvertisement1");
        auto *w = new QDBusPendingCallWatcher(conn.asyncCall(getProps, 5000), this);
        QDBusMessage pendingMsg = msg;
        QDBusConnection c = conn;
        connect(w, &QDBusPendingCallWatcher::finished, this, [this, w, owner, advPath, key, pendingMsg, c](QDBusPendingCallWatcher *) {
            w->deleteLater();
            const auto rep = w->reply();
            if (rep.type() != QDBusMessage::ReplyMessage || rep.arguments().isEmpty()) {
                fprintf(stderr, "SFOS_BLUEZ_ADV_ERR owner=%s path=%s err=%s\n",
                        qPrintable(owner), qPrintable(advPath), qPrintable(rep.errorMessage()));
                c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", "Could not read LEAdvertisement1 properties"));
                return;
            }
            const QVariantMap advProps = unpackVariantMap(rep.arguments().first());
            const QVariantMap sdMap = unpackVariantMap(advProps.value("ServiceData"));
            QJsonObject sdJson;
            bool onlyFastInit = !sdMap.isEmpty();
            for (auto it = sdMap.cbegin(); it != sdMap.cend(); ++it) {
                const QString u = it.key().toLower();
                if (!u.contains("fe2c")) onlyFastInit = false;
                const QByteArray bytes = unpackByteArray(it.value());
                sdJson.insert(u, QString::fromLatin1(bytes.toBase64()));
            }
            QJsonArray suJson;
            for (const QString &u : advProps.value("ServiceUUIDs").toStringList()) suJson.append(u.toLower());
            const QString advType = advProps.value("Type").toString();
            const bool connectable = (advType != "broadcast") && !onlyFastInit;
            fprintf(stderr, "SFOS_BLUEZ_ADV_REG owner=%s path=%s sd=%d conn=%d\n",
                    qPrintable(owner), qPrintable(advPath), sdJson.size(), int(connectable));
            QJsonObject req{
                {"cmd", "adv_start"},
                {"key", key},
                {"connectable", connectable},
                {"serviceData", sdJson},
                {"serviceUuids", suJson}
            };
            sendBridgeReq(req, [this, owner, advPath, key, pendingMsg, c](bool ok, QString err, QString, int) {
                if (ok) {
                    regAdvs[key] = {owner, advPath, key};
                    c.send(pendingMsg.createReply());
                } else {
                    c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", err));
                }
            });
        });
    }

    void handleRegisterApplication(const QDBusMessage &msg, const QDBusConnection &conn) {
        const QString owner = msg.service();
        const QString appPath = extractObjPath(msg.arguments().at(0));
        const QString key = owner + "|" + appPath;
        msg.setDelayedReply(true);
        watchOwner(owner);
        auto getObjs = QDBusMessage::createMethodCall(owner, appPath, manager, "GetManagedObjects");
        auto *w = new QDBusPendingCallWatcher(conn.asyncCall(getObjs, 5000), this);
        QDBusMessage pendingMsg = msg;
        QDBusConnection c = conn;
        connect(w, &QDBusPendingCallWatcher::finished, this, [this, w, owner, appPath, key, pendingMsg, c](QDBusPendingCallWatcher *) {
            w->deleteLater();
            const auto rep = w->reply();
            if (rep.type() != QDBusMessage::ReplyMessage || rep.arguments().isEmpty()) {
                fprintf(stderr, "SFOS_BLUEZ_GATT_ERR owner=%s path=%s err=%s\n",
                        qPrintable(owner), qPrintable(appPath), qPrintable(rep.errorMessage()));
                c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", "Could not read GATT application objects"));
                return;
            }
            Objects objs;
            if (rep.arguments().first().canConvert<QDBusArgument>()) {
                rep.arguments().first().value<QDBusArgument>() >> objs;
            }
            struct SvcSpec { QString path, uuid; bool primary = true; };
            struct ChrSpec { QString path, svcPath, uuid; QByteArray value; };
            QList<SvcSpec> svcs;
            QList<ChrSpec> chrs;
            for (auto it = objs.cbegin(); it != objs.cend(); ++it) {
                const QString objPath = it.key().path();
                const auto &ifaces = it.value();
                if (ifaces.contains(gattSvcIface)) {
                    const auto sp = ifaces.value(gattSvcIface);
                    svcs.append({objPath, sp.value("UUID").toString().toLower(), sp.value("Primary", true).toBool()});
                }
                if (ifaces.contains(gattChrIface)) {
                    const auto cp = ifaces.value(gattChrIface);
                    chrs.append({objPath, extractObjPath(cp.value("Service")), cp.value("UUID").toString().toLower(), {}});
                }
            }
            fprintf(stderr, "SFOS_BLUEZ_GATT_REG owner=%s path=%s svcs=%d chrs=%d\n",
                    qPrintable(owner), qPrintable(appPath), svcs.size(), chrs.size());
            auto state = std::make_shared<QList<ChrSpec>>(chrs);
            auto remaining = std::make_shared<int>(chrs.size());
            auto finish = [this, owner, appPath, key, svcs, state, pendingMsg, c]() {
                QJsonArray svcArr;
                for (const auto &s : svcs) {
                    QJsonArray cArr;
                    for (const auto &ch : *state) {
                        if (ch.svcPath == s.path) {
                            cArr.append(QJsonObject{{"uuid", ch.uuid}, {"value", QString::fromLatin1(ch.value.toBase64())}});
                        }
                    }
                    svcArr.append(QJsonObject{{"uuid", s.uuid}, {"primary", s.primary}, {"chars", cArr}});
                }
                sendBridgeReq(QJsonObject{{"cmd", "gatt_srv_set"}, {"key", key}, {"services", svcArr}},
                    [this, owner, appPath, key, pendingMsg, c](bool ok, QString err, QString, int) {
                        if (ok) {
                            regGatts[key] = {owner, appPath, key};
                            c.send(pendingMsg.createReply());
                        } else {
                            c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", err));
                        }
                    });
            };
            if (chrs.isEmpty()) { finish(); return; }
            for (int i = 0; i < chrs.size(); ++i) {
                auto rv = QDBusMessage::createMethodCall(owner, chrs[i].path, gattChrIface, "ReadValue");
                rv << QVariantMap{};
                auto *rw = new QDBusPendingCallWatcher(c.asyncCall(rv, 5000), this);
                connect(rw, &QDBusPendingCallWatcher::finished, this, [rw, i, state, remaining, finish](QDBusPendingCallWatcher *) {
                    rw->deleteLater();
                    const auto r = rw->reply();
                    if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty()) {
                        (*state)[i].value = unpackByteArray(r.arguments().first());
                    }
                    if (--(*remaining) <= 0) finish();
                });
            }
        });
    }

public:
    ~Bluez() override { closeBridge(); }

    bool start() {
        qDBusRegisterMetaType<Interfaces>();
        qDBusRegisterMetaType<Objects>();
        watcher.setConnection(bus);
        watcher.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
        connect(&watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &svc) {
            onOwnerVanished(svc);
        });
        connect(&paired, &QLocalServer::newConnection, this, [this] {
            while (auto *socket = paired.nextPendingConnection()) receive(socket);
        });
        if (!paired.listen(QDir::current().absoluteFilePath("paired"))) return false;
        connectBridge();
        return bus.registerVirtualObject("/", this, QDBusConnection::SubPath) && bus.registerService("org.bluez");
    }

    void update(unsigned state) {
        if (state != 3 && !pairedDevices.isEmpty()) setDevices({});
        if (state == 1 && bridgeHasAdapter && !fields.isEmpty()) return;
        if (state < 2) {
            if (fields.isEmpty()) return;
            fields.clear();
            QStringList removedIfaces{adapter};
            if (hasLe) removedIfaces << advMgr << gattMgr;
            auto removed = QDBusMessage::createSignal("/", manager, "InterfacesRemoved");
            removed << QVariant::fromValue(QDBusObjectPath(path)) << removedIfaces;
            bus.send(removed);
            return;
        }
        const bool powered = state == 3;
        if (fields.isEmpty()) {
            fields = {
                {"Address", adapterAddress},
                {"Name", adapterName},
                {"Alias", adapterName},
                {"Powered", powered},
                {"Discoverable", false},
                {"Pairable", false},
                {"Discovering", discovering},
                {"Class", uint(0x5a020c)}
            };
            Interfaces ifaces{{adapter, fields}};
            if (hasLe) {
                ifaces.insert(advMgr, advMgrProps());
                ifaces.insert(gattMgr, QVariantMap{});
            }
            auto added = QDBusMessage::createSignal("/", manager, "InterfacesAdded");
            added << QVariant::fromValue(QDBusObjectPath(path)) << QVariant::fromValue(ifaces);
            bus.send(added);
        } else if (fields.value("Powered").toBool() != powered) {
            updateAdapterProp("Powered", powered);
        }
    }

    QString introspect(const QString &mp) const override {
        static const QString propsXml = QStringLiteral(
            "<interface name=\"org.freedesktop.DBus.Properties\">"
            "<method name=\"Get\"><arg name=\"interface\" type=\"s\" direction=\"in\"/>"
            "<arg name=\"name\" type=\"s\" direction=\"in\"/><arg name=\"value\" type=\"v\" direction=\"out\"/></method>"
            "<method name=\"GetAll\"><arg name=\"interface\" type=\"s\" direction=\"in\"/>"
            "<arg name=\"properties\" type=\"a{sv}\" direction=\"out\"/></method>"
            "<method name=\"Set\"><arg name=\"interface\" type=\"s\" direction=\"in\"/>"
            "<arg name=\"name\" type=\"s\" direction=\"in\"/><arg name=\"value\" type=\"v\" direction=\"in\"/></method>"
            "<signal name=\"PropertiesChanged\"><arg name=\"interface\" type=\"s\"/>"
            "<arg name=\"changed_properties\" type=\"a{sv}\"/><arg name=\"invalidated_properties\" type=\"as\"/></signal>"
            "</interface>");
        if (mp == "/") {
            return QStringLiteral(
                "<interface name=\"org.freedesktop.DBus.ObjectManager\">"
                "<method name=\"GetManagedObjects\"><arg name=\"objects\" type=\"a{oa{sa{sv}}}\" direction=\"out\"/></method>"
                "<signal name=\"InterfacesAdded\"><arg name=\"object\" type=\"o\"/>"
                "<arg name=\"interfaces\" type=\"a{sa{sv}}\"/></signal>"
                "<signal name=\"InterfacesRemoved\"><arg name=\"object\" type=\"o\"/>"
                "<arg name=\"interfaces\" type=\"as\"/></signal>"
                "</interface><node name=\"org\"/>");
        }
        if (mp == "/org") return QStringLiteral("<node name=\"bluez\"/>");
        if (mp == "/org/bluez") {
            return propsXml + QStringLiteral(
                "<interface name=\"org.bluez.AgentManager1\">"
                "<method name=\"RegisterAgent\"><arg name=\"agent\" type=\"o\" direction=\"in\"/>"
                "<arg name=\"capability\" type=\"s\" direction=\"in\"/></method>"
                "<method name=\"UnregisterAgent\"><arg name=\"agent\" type=\"o\" direction=\"in\"/></method>"
                "<method name=\"RequestDefaultAgent\"><arg name=\"agent\" type=\"o\" direction=\"in\"/></method>"
                "</interface>"
                "<interface name=\"org.bluez.ProfileManager1\">"
                "<method name=\"RegisterProfile\"><arg name=\"profile\" type=\"o\" direction=\"in\"/>"
                "<arg name=\"UUID\" type=\"s\" direction=\"in\"/><arg name=\"options\" type=\"a{sv}\" direction=\"in\"/></method>"
                "<method name=\"UnregisterProfile\"><arg name=\"profile\" type=\"o\" direction=\"in\"/></method>"
                "</interface><node name=\"hci0\"/>");
        }
        if (mp == path) {
            return propsXml + QStringLiteral(
                "<interface name=\"org.bluez.Adapter1\">"
                "<method name=\"StartDiscovery\"/>"
                "<method name=\"StopDiscovery\"/>"
                "<method name=\"SetDiscoveryFilter\"><arg name=\"properties\" type=\"a{sv}\" direction=\"in\"/></method>"
                "<method name=\"RemoveDevice\"><arg name=\"device\" type=\"o\" direction=\"in\"/></method>"
                "<property name=\"Address\" type=\"s\" access=\"read\"/>"
                "<property name=\"Name\" type=\"s\" access=\"read\"/>"
                "<property name=\"Alias\" type=\"s\" access=\"readwrite\"/>"
                "<property name=\"Powered\" type=\"b\" access=\"readwrite\"/>"
                "<property name=\"Discovering\" type=\"b\" access=\"read\"/>"
                "</interface>"
                "<interface name=\"org.bluez.LEAdvertisingManager1\">"
                "<method name=\"RegisterAdvertisement\"><arg name=\"advertisement\" type=\"o\" direction=\"in\"/>"
                "<arg name=\"options\" type=\"a{sv}\" direction=\"in\"/></method>"
                "<method name=\"UnregisterAdvertisement\"><arg name=\"service\" type=\"o\" direction=\"in\"/></method>"
                "<property name=\"ActiveInstances\" type=\"y\" access=\"read\"/>"
                "<property name=\"SupportedInstances\" type=\"y\" access=\"read\"/>"
                "<property name=\"SupportedIncludes\" type=\"as\" access=\"read\"/>"
                "</interface>"
                "<interface name=\"org.bluez.GattManager1\">"
                "<method name=\"RegisterApplication\"><arg name=\"application\" type=\"o\" direction=\"in\"/>"
                "<arg name=\"options\" type=\"a{sv}\" direction=\"in\"/></method>"
                "<method name=\"UnregisterApplication\"><arg name=\"application\" type=\"o\" direction=\"in\"/></method>"
                "</interface>");
        }
        if (remoteGattChars.contains(mp)) {
            return propsXml + QStringLiteral(
                "<interface name=\"org.bluez.GattCharacteristic1\">"
                "<method name=\"ReadValue\"><arg name=\"options\" type=\"a{sv}\" direction=\"in\"/>"
                "<arg name=\"value\" type=\"ay\" direction=\"out\"/></method>"
                "<property name=\"UUID\" type=\"s\" access=\"read\"/>"
                "<property name=\"Service\" type=\"o\" access=\"read\"/>"
                "<property name=\"Flags\" type=\"as\" access=\"read\"/>"
                "</interface>");
        }
        if (remoteGattSvcs.contains(mp)) {
            return propsXml + QStringLiteral(
                "<interface name=\"org.bluez.GattService1\">"
                "<property name=\"UUID\" type=\"s\" access=\"read\"/>"
                "<property name=\"Primary\" type=\"b\" access=\"read\"/>"
                "<property name=\"Device\" type=\"o\" access=\"read\"/>"
                "</interface>");
        }
        if (hasDevice(mp)) {
            return propsXml + QStringLiteral(
                "<interface name=\"org.bluez.Device1\">"
                "<method name=\"Connect\"/>"
                "<method name=\"Disconnect\"/>"
                "<method name=\"ConnectProfile\"><arg name=\"UUID\" type=\"s\" direction=\"in\"/></method>"
                "<method name=\"DisconnectProfile\"><arg name=\"UUID\" type=\"s\" direction=\"in\"/></method>"
                "<property name=\"Address\" type=\"s\" access=\"read\"/>"
                "<property name=\"Name\" type=\"s\" access=\"read\"/>"
                "<property name=\"Alias\" type=\"s\" access=\"readwrite\"/>"
                "<property name=\"Paired\" type=\"b\" access=\"read\"/>"
                "<property name=\"Connected\" type=\"b\" access=\"read\"/>"
                "<property name=\"ServicesResolved\" type=\"b\" access=\"read\"/>"
                "<property name=\"ServiceData\" type=\"a{sv}\" access=\"read\"/>"
                "</interface>");
        }
        return {};
    }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &connection) override {
        const QString mp = msg.path(), iface = msg.interface(), member = msg.member();

        if (iface == "org.freedesktop.DBus.Introspectable" && member == "Introspect" && msg.arguments().isEmpty()) {
            const QString xml = QStringLiteral("<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
                                               "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n<node>\n")
                              + introspect(mp) + QStringLiteral("\n</node>\n");
            return connection.send(msg.createReply(xml));
        }

        // 1. Root ObjectManager
        if (mp == "/" && iface == manager && member == "GetManagedObjects" && msg.arguments().isEmpty()) {
            Objects objects{{QDBusObjectPath("/org/bluez"), managers}};
            if (!fields.isEmpty()) {
                Interfaces adIfaces{{adapter, fields}};
                if (hasLe) {
                    adIfaces.insert(advMgr, advMgrProps());
                    adIfaces.insert(gattMgr, QVariantMap{});
                }
                objects[QDBusObjectPath(path)] = adIfaces;
            }
            QSet<QString> allDevs;
            for (const auto &k : pairedDevices.keys()) allDevs.insert(k);
            for (const auto &k : scannedDevices.keys()) allDevs.insert(k);
            for (const auto &devPath : allDevs)
                objects[QDBusObjectPath(devPath)] = Interfaces{{deviceIface, mergedDeviceProps(devPath)}};
            for (auto it = remoteGattSvcs.cbegin(); it != remoteGattSvcs.cend(); ++it)
                objects[QDBusObjectPath(it.key())] = Interfaces{{gattSvcIface, it.value()}};
            for (auto it = remoteGattChars.cbegin(); it != remoteGattChars.cend(); ++it) {
                objects[QDBusObjectPath(it.key())] = Interfaces{{gattChrIface, {
                    {"UUID", it->chrUuid},
                    {"Service", QVariant::fromValue(QDBusObjectPath(it->svcPath))},
                    {"Flags", QStringList{"read"}}
                }}};
            }
            return connection.send(msg.createReply(QVariant::fromValue(objects)));
        }

        // 2. /org/bluez ProfileManager1 & AgentManager1
        if (mp == "/org/bluez") {
            if (iface == props && member == "GetAll" && msg.signature() == "s"
                    && managers.contains(msg.arguments().first().toString()))
                return connection.send(msg.createReply(QVariantMap()));
            if (iface == profMgr && member == "RegisterProfile" && msg.arguments().size() >= 3) {
                const QString owner = msg.service();
                const QString profPath = extractObjPath(msg.arguments().at(0));
                const QString uuid = msg.arguments().at(1).toString().toLower();
                const QVariantMap opts = unpackVariantMap(msg.arguments().at(2));
                const QString role = opts.value("Role").toString().toLower();
                const QString name = opts.value("Name", "Sailfish").toString();
                const QString key = owner + "|" + profPath;
                watchOwner(owner);
                if (role == "client") {
                    regProfs[key] = {owner, profPath, uuid, role, false};
                    return connection.send(msg.createReply());
                }
                msg.setDelayedReply(true);
                QDBusMessage pendingMsg = msg;
                QDBusConnection c = connection;
                sendBridgeReq(QJsonObject{{"cmd", "rfcomm_listen"}, {"uuid", uuid}, {"name", name}},
                    [this, owner, profPath, uuid, role, key, pendingMsg, c](bool ok, QString err, QString, int) {
                        if (ok) {
                            regProfs[key] = {owner, profPath, uuid, role, true};
                            c.send(pendingMsg.createReply());
                        } else {
                            c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", err));
                        }
                    });
                return true;
            }
            if (iface == profMgr && member == "UnregisterProfile" && msg.arguments().size() >= 1) {
                const QString key = msg.service() + "|" + extractObjPath(msg.arguments().at(0));
                if (regProfs.contains(key)) {
                    const auto p = regProfs.take(key);
                    if (p.listening) sendBridge({{"cmd", "rfcomm_unlisten"}, {"uuid", p.uuid}});
                }
                return !msg.isReplyRequired() || connection.send(msg.createReply());
            }
            if (!managers.contains(iface)) return false;
            return !msg.isReplyRequired() || connection.send(msg.createErrorReply("org.bluez.Error.NotSupported",
                    "Android manages pairing agents"));
        }

        // 3. Adapter (/org/bluez/hci0)
        if (mp == path) {
            if (fields.isEmpty()) return false;
            if (iface == props) {
                const QString targetIface = msg.arguments().value(0).toString();
                QVariantMap vals;
                if (targetIface == adapter) vals = fields;
                else if (targetIface == advMgr) vals = advMgrProps();
                else if (targetIface == gattMgr) vals = QVariantMap{};
                else return false;
                if (member == "GetAll" && msg.signature() == "s") return connection.send(msg.createReply(vals));
                if (member == "Get" && msg.signature() == "ss") {
                    const QString k = msg.arguments().at(1).toString();
                    if (vals.contains(k)) return connection.send(msg.createReply(QVariant::fromValue(QDBusVariant(vals.value(k)))));
                }
                return false;
            }
            if (iface == advMgr) {
                if (member == "RegisterAdvertisement" && msg.arguments().size() >= 2) {
                    handleRegisterAdvertisement(msg, connection);
                    return true;
                }
                if (member == "UnregisterAdvertisement" && msg.arguments().size() >= 1) {
                    const QString key = msg.service() + "|" + extractObjPath(msg.arguments().at(0));
                    if (regAdvs.remove(key) > 0) sendBridge({{"cmd", "adv_stop"}, {"key", key}});
                    return !msg.isReplyRequired() || connection.send(msg.createReply());
                }
            }
            if (iface == gattMgr) {
                if (member == "RegisterApplication" && msg.arguments().size() >= 2) {
                    handleRegisterApplication(msg, connection);
                    return true;
                }
                if (member == "UnregisterApplication" && msg.arguments().size() >= 1) {
                    const QString key = msg.service() + "|" + extractObjPath(msg.arguments().at(0));
                    if (regGatts.remove(key) > 0) sendBridge({{"cmd", "gatt_srv_clear"}, {"key", key}});
                    return !msg.isReplyRequired() || connection.send(msg.createReply());
                }
            }
            if (iface == adapter) {
                if (member == "SetDiscoveryFilter" && msg.arguments().size() >= 1) {
                    const QVariantMap f = unpackVariantMap(msg.arguments().first());
                    discoveryUuids.clear();
                    for (const QString &u : f.value("UUIDs").toStringList()) discoveryUuids.append(u.toLower());
                    return !msg.isReplyRequired() || connection.send(msg.createReply());
                }
                if (member == "StartDiscovery") {
                    const QString owner = msg.service();
                    watchOwner(owner);
                    msg.setDelayedReply(true);
                    QDBusMessage pendingMsg = msg;
                    QDBusConnection c = connection;
                    QJsonArray uuids;
                    for (const QString &u : discoveryUuids) uuids.append(u);
                    sendBridgeReq(QJsonObject{{"cmd", "scan_start"}, {"uuids", uuids}},
                        [this, owner, pendingMsg, c](bool ok, QString err, QString, int) {
                            if (ok) {
                                discovering = true;
                                discoveryOwner = owner;
                                updateAdapterProp("Discovering", true);
                                c.send(pendingMsg.createReply());
                            } else {
                                c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", err));
                            }
                        });
                    return true;
                }
                if (member == "StopDiscovery") {
                    discovering = false;
                    discoveryOwner.clear();
                    sendBridge({{"cmd", "scan_stop"}});
                    updateAdapterProp("Discovering", false);
                    return !msg.isReplyRequired() || connection.send(msg.createReply());
                }
            }
            if (!iface.startsWith("org.bluez.")) return false;
            return !msg.isReplyRequired() || connection.send(msg.createErrorReply("org.bluez.Error.NotSupported", "Managed by Android"));
        }

        // 4. Remote GATT Characteristics
        if (remoteGattChars.contains(mp)) {
            const auto info = remoteGattChars.value(mp);
            if (iface == props && msg.arguments().value(0).toString() == gattChrIface) {
                const QVariantMap vals{
                    {"UUID", info.chrUuid},
                    {"Service", QVariant::fromValue(QDBusObjectPath(info.svcPath))},
                    {"Flags", QStringList{"read"}}
                };
                if (member == "GetAll") return connection.send(msg.createReply(vals));
                if (member == "Get") {
                    const QString k = msg.arguments().value(1).toString();
                    if (vals.contains(k)) return connection.send(msg.createReply(QVariant::fromValue(QDBusVariant(vals.value(k)))));
                }
                return false;
            }
            if (iface == gattChrIface && member == "ReadValue") {
                const QVariantMap opts = msg.arguments().isEmpty() ? QVariantMap{} : unpackVariantMap(msg.arguments().first());
                const int offset = opts.value("offset", 0).toInt();
                const QString mac = macFromDevPath(path, info.devPath);
                msg.setDelayedReply(true);
                QDBusMessage pendingMsg = msg;
                QDBusConnection c = connection;
                sendBridgeReq(QJsonObject{{"cmd", "gatt_read"}, {"addr", mac}, {"svc", info.svcUuid}, {"chr", info.chrUuid}},
                    [this, offset, pendingMsg, c](bool ok, QString err, QString b64, int) {
                        if (!ok) {
                            c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", err));
                            return;
                        }
                        const QByteArray raw = QByteArray::fromBase64(b64.toLatin1());
                        inspectNearbyMac(raw);
                        if (offset < 0 || offset > raw.size()) {
                            c.send(pendingMsg.createErrorReply("org.bluez.Error.InvalidOffset", "Invalid offset"));
                            return;
                        }
                        c.send(pendingMsg.createReply(raw.mid(offset)));
                    });
                return true;
            }
            return false;
        }

        // 5. Remote GATT Services
        if (remoteGattSvcs.contains(mp)) {
            if (iface == props && msg.arguments().value(0).toString() == gattSvcIface) {
                const auto vals = remoteGattSvcs.value(mp);
                if (member == "GetAll") return connection.send(msg.createReply(vals));
                if (member == "Get") {
                    const QString k = msg.arguments().value(1).toString();
                    if (vals.contains(k)) return connection.send(msg.createReply(QVariant::fromValue(QDBusVariant(vals.value(k)))));
                }
            }
            return false;
        }

        // 6. Devices (/org/bluez/hci0/dev_XX_XX_XX_XX_XX_XX)
        if (!fields.isEmpty() && hasDevice(mp)) {
            if (iface == props && msg.arguments().value(0).toString() == deviceIface) {
                const auto values = mergedDeviceProps(mp);
                if (member == "GetAll" && msg.signature() == "s") return connection.send(msg.createReply(values));
                if (member == "Get" && msg.signature() == "ss") {
                    const QString key = msg.arguments().at(1).toString();
                    if (values.contains(key)) return connection.send(msg.createReply(QVariant::fromValue(QDBusVariant(values.value(key)))));
                }
                return false;
            }
            if (iface == deviceIface) {
                const QString mac = macFromDevPath(path, mp);
                if (member == "Connect") {
                    msg.setDelayedReply(true);
                    QDBusMessage pendingMsg = msg;
                    QDBusConnection c = connection;
                    sendBridgeReq(QJsonObject{{"cmd", "gatt_connect"}, {"addr", mac}},
                        [pendingMsg, c](bool ok, QString err, QString, int) {
                            if (ok) c.send(pendingMsg.createReply());
                            else c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", err));
                        });
                    return true;
                }
                if (member == "Disconnect") {
                    sendBridge({{"cmd", "gatt_disconnect"}, {"addr", mac}});
                    return !msg.isReplyRequired() || connection.send(msg.createReply());
                }
                if (member == "ConnectProfile" && msg.arguments().size() >= 1) {
                    const QString uuid = msg.arguments().first().toString().toLower();
                    const QString caller = msg.service();
                    RegProfile chosen;
                    bool found = false;
                    for (const auto &p : regProfs) {
                        if (p.uuid == uuid && p.owner == caller) { chosen = p; found = true; break; }
                    }
                    if (!found) {
                        for (const auto &p : regProfs) {
                            if (p.uuid == uuid) { chosen = p; found = true; break; }
                        }
                    }
                    if (!found) {
                        return connection.send(msg.createErrorReply("org.bluez.Error.Failed", "No Profile1 registered for UUID"));
                    }
                    msg.setDelayedReply(true);
                    QDBusMessage pendingMsg = msg;
                    QDBusConnection c = connection;
                    sendBridgeReq(QJsonObject{{"cmd", "rfcomm_connect"}, {"addr", mac}, {"uuid", uuid}},
                        [this, chosen, mp, pendingMsg, c](bool ok, QString err, QString, int fd) {
                            if (!ok || fd < 0) {
                                if (fd >= 0) ::close(fd);
                                c.send(pendingMsg.createErrorReply("org.bluez.Error.Failed", err));
                                return;
                            }
                            deliverNewConnection(chosen, mp, fd);
                            ::close(fd);
                            c.send(pendingMsg.createReply());
                        });
                    return true;
                }
            }
            if (!iface.startsWith("org.bluez.")) return false;
            return !msg.isReplyRequired() || connection.send(msg.createErrorReply("org.bluez.Error.NotSupported", "Managed by Android"));
        }

        return false;
    }
};
