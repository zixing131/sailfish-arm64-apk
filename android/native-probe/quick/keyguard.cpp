#include "keyguard.h"
#include <QtCore/qdir.h>
#include <QtCore/qvariant.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbusconnection.h>
#include <cstdio>

AndroidKeyguard::AndroidKeyguard(QObject *parent) : QObject(parent) {}

bool AndroidKeyguard::listen() {
    QDir dir = QDir::current();
    if (!dir.mkpath("rt/nemo-devicelock")) return false;
    server = new QDBusServer("unix:path=" + dir.absoluteFilePath("rt/nemo-devicelock/socket"), this);
    server->setAnonymousAuthenticationAllowed(false);
    if (!server->isConnected()) return false;
    connect(server, &QDBusServer::newConnection, this, [this](QDBusConnection peer) {
        if (!peer.registerObject("/devicelock/lock", this, QDBusConnection::ExportAllProperties)) {
            QDBusConnection::disconnectFromPeer(peer.name());
            return;
        }
        peers.append(peer.name());
        fprintf(stderr, "SFOS_KEYGUARD=connected\n");
    });
    return true;
}

void AndroidKeyguard::update(unsigned flags) {
    const bool wasSecure = secured, wasLocked = locked;
    secured = (flags & 1u) != 0;
    locked = !secured || flags != 1u;
    if (secured == wasSecure && locked == wasLocked) return;
    if (locked != wasLocked) emit stateChanged(state());
    auto message = QDBusMessage::createSignal("/devicelock/lock", "org.freedesktop.DBus.Properties", "PropertiesChanged");
    QVariantMap properties;
    properties.insert("Enabled", enabled());
    properties.insert("State", state());
    message << QStringLiteral("org.nemomobile.devicelock.DeviceLock") << properties << QStringList();
    for (int i = peers.size() - 1; i >= 0; --i) {
        QDBusConnection peer(peers.at(i));
        if (!peer.isConnected() || !peer.send(message)) {
            QDBusConnection::disconnectFromPeer(peers.takeAt(i));
        }
    }
}
