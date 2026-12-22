#pragma once
#include <QtCore/qdir.h>
#include <QtCore/qfile.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qtimer.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <cstdio>

// Only the installed-app query used by Jolla Store. No repository or installation operations.
class InstalledApps final : public QDBusVirtualObject {
    const QString service = "org.freedesktop.PackageKit", transaction = service + ".Transaction";
    const QString root = "/org/freedesktop/PackageKit";
    QMap<QString, QString> packages, owners;
    quint64 next = 0;
public:
    explicit InstalledApps(QObject *parent) : QDBusVirtualObject(parent) {}
    bool start(QDBusConnection bus) {
        QFile file("usr/share/sailfish-native/applications.tsv");
        if (!file.open(QIODevice::ReadOnly) || file.size() > 16384) return false;
        const QRegularExpression row("\\A([A-Za-z0-9_+.-]+)\\t([A-Za-z0-9_+.-]+)\\t([A-Za-z0-9_+.:~^-]+)\\t(aarch64|noarch)\\n\\z");
        while (!file.atEnd()) {
            const auto match = row.match(QString::fromLatin1(file.readLine()));
            const auto app = match.captured(1);
            if (!match.hasMatch() || packages.contains(app) || app.startsWith('.') || !QFileInfo(app).isFile()
                    || !QFileInfo("usr/share/applications/" + app + ".desktop").isFile()) return false;
            packages[app] = match.captured(2) + ";" + match.captured(3) + ";" + match.captured(4) + ";installed";
        }
        const auto entries = QDir("usr/share/applications").entryList({"*.desktop"}, QDir::Files);
        return !packages.isEmpty() && packages.size() == entries.size()
            && bus.registerVirtualObject(root, this, QDBusConnection::SubPath) && bus.registerService(service);
    }
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &bus) override {
        const auto path = msg.path();
        const bool manager = path == root;
        if (!manager && (!owners.contains(path) || owners.value(path) != msg.service())) return false;
        if (msg.interface() == "org.freedesktop.DBus.Properties" && msg.member() == "GetAll" && msg.signature() == "s"
                && msg.arguments().first().toString() == (manager ? service : transaction)) {
            QVariantMap properties;
            if (manager) properties.insert("BackendName", "sailfish-native");
            return bus.send(msg.createReply(QVariant::fromValue(properties)));
        }
        if (manager && msg.interface() == service && msg.member() == "CreateTransaction" && msg.arguments().isEmpty()) {
            if (owners.size() >= 16) return bus.send(msg.createErrorReply(QDBusError::LimitsExceeded, "Too many queries"));
            const auto id = root + "/transactions/" + QString::number(++next);
            owners[id] = msg.service();
            QTimer::singleShot(15000, this, [this, id] { owners.remove(id); });
            return bus.send(msg.createReply(QVariant::fromValue(QDBusObjectPath(id))));
        }
        if (!manager && msg.interface() == transaction) {
            if (msg.member() == "SetHints" && msg.signature() == "as") return bus.send(msg.createReply());
            owners.remove(path);
            if (msg.member() == "GetPackages" && msg.signature() == "t" && msg.arguments().first().toULongLong() == 4) {
                if (!bus.send(msg.createReply())) return false;
                for (auto it = packages.cbegin(); it != packages.cend(); ++it) {
                    auto signal = QDBusMessage::createSignal(path, transaction, "Package");
                    signal << uint(1) << it.value() << it.key();
                    if (!bus.send(signal)) return false;
                }
                auto done = QDBusMessage::createSignal(path, transaction, "Finished");
                done << uint(1) << uint(0);
                if (!bus.send(done)) return false;
                fprintf(stderr, "SFOS_INSTALLED_APPS=%d\n", packages.size());
                return true;
            }
        }
        return bus.send(msg.createErrorReply(QDBusError::NotSupported, "Only installed Sailfish applications are available"));
    }
};
