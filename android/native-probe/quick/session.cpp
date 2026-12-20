#include "session.h"
#include <QtCore/qdir.h>
#include <QtCore/qfile.h>
#include <QtCore/qvariant.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbuserror.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qopenglcontext.h>
#include <QtGui/qoffscreensurface.h>
#include <cstdio>

namespace {
const char name[] = "org.sailfishos.NativeQuick";

void checkGraphics() {
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGLES);
    format.setVersion(2, 0);
    QOpenGLContext context;
    context.setFormat(format);
    bool ok = context.create();
    if (ok) {
        QOffscreenSurface surface;
        surface.setFormat(context.format());
        surface.create();
        ok = surface.isValid() && context.makeCurrent(&surface);
        if (ok) context.doneCurrent();
    }
    fprintf(stderr, "SFOS_QT_GLES platform=%s context=%s\n", qPrintable(QGuiApplication::platformName()),
            ok ? "current" : "unavailable");
}

bool dependencies(const QString &executable) {
    QProcess probe;
    const auto dir = QDir::current();
    probe.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    probe.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                {"--inhibit-cache", "--list", dir.absoluteFilePath(executable)});
    const bool ok = probe.waitForFinished(4000) && probe.exitStatus() == QProcess::NormalExit
            && probe.exitCode() == 0 && !probe.readAllStandardOutput().contains("not found");
    fprintf(stderr, "SFOS_ELF_LIST %s=%s\n", qPrintable(executable), ok ? "ok" : "failed");
    return ok;
}
}

bool SessionBus::start() {
    const auto dir = QDir::current();
    for (const auto &binary : {"lipstick", "jolla-settings", "mce", "dbus-daemon"})
        if (!dependencies(binary)) return false;
    // Only processes in this private app directory can reach the bus. No service activation.
    const QByteArray address = "unix:path=" + dir.absoluteFilePath("user-bus").toUtf8();
    QFile config("user-bus.conf");
    QByteArray xml = "<busconfig><type>session</type><listen>" + address + "</listen>"
        "<auth>EXTERNAL</auth><policy context=\"default\"><allow own=\"org.sailfishos.NativeQuick\"/>"
        "<allow send_destination=\"org.freedesktop.DBus\"/><allow receive_sender=\"org.freedesktop.DBus\"/>"
        "</policy></busconfig>";
    if (!config.open(QIODevice::WriteOnly) || config.write(xml) != xml.size() || !config.flush()) return false;
    config.close();
    daemon.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    daemon.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                 {"--inhibit-cache", dir.absoluteFilePath("dbus-daemon"), "--nofork", "--nopidfile",
                  "--config-file=user-bus.conf", "--print-address=1"});
    if (!daemon.waitForReadyRead(5000) || !daemon.readLine().startsWith(address)) return false;
    qputenv("DBUS_SESSION_BUS_ADDRESS", address);
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || !bus.registerService(name)) {
        fprintf(stderr, "Session registration failed: %s\n", qPrintable(bus.lastError().message()));
        return false;
    }
    fprintf(stderr, "SFOS_DBUS=private owner=%s\n", qPrintable(bus.baseService()));
    checkGraphics();
    return true;
}

bool SessionBus::checkOwner() {
    auto bus = QDBusConnection::sessionBus();
    auto lookup = QDBusMessage::createMethodCall("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                "org.freedesktop.DBus", "GetNameOwner");
    lookup << QString::fromLatin1(name);
    const auto reply = bus.call(lookup, QDBus::Block, 2000);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() != 1) return false;
    const auto owner = reply.arguments().first().toString();
    fprintf(stderr, "SFOS_DBUS_CLIENT=%s owner=%s\n", qPrintable(bus.baseService()), qPrintable(owner));
    checkGraphics();
    return !owner.isEmpty() && owner != bus.baseService();
}

SessionBus::~SessionBus() {
    if (daemon.state() != QProcess::NotRunning) {
        daemon.terminate();
        if (!daemon.waitForFinished(500)) { daemon.kill(); daemon.waitForFinished(500); }
    }
}
