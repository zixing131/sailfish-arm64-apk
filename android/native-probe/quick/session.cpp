#include "session.h"
#include "connman.h"
#include "geoclue.h"
#include "packages.h"
#include <QtCore/qdir.h>
#include <QtCore/qeventloop.h>
#include <QtCore/qfile.h>
#include <QtCore/qfilesystemwatcher.h>
#include <QtCore/qvariant.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusconnectioninterface.h>
#include <QtDBus/qdbusreply.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbuserror.h>
#include <QtDBus/qdbusmetatype.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <QtDBus/qdbusservicewatcher.h>
#include <QtDBus/qdbuspendingcall.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qopenglcontext.h>
#include <QtGui/qoffscreensurface.h>
#include <QtNetwork/qlocalsocket.h>
#include <cstdio>
#include <elf.h>
#include <unistd.h>

namespace {
const char name[] = "org.sailfishos.NativeQuick";

bool modemManagerReady(const QDBusConnection &bus, qint64 pid) {
    const auto owner = bus.interface()->servicePid("org.ofono");
    if (!owner.isValid() || owner.value() != pid) return false;
    auto request = QDBusMessage::createMethodCall("org.ofono", "/", "org.nemomobile.ofono.ModemManager", "GetAll5");
    const auto reply = bus.call(request, QDBus::Block, 500);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() != 12
            || !reply.arguments().last().toBool()) return false;
    const int version = reply.arguments().first().toInt();
    fprintf(stderr, "SFOS_OFONO=ready version=%d\n", version);
    return version >= 5;
}

// Only Android can change the device's charging and power-saving policies.
class Display : public QDBusVirtualObject {
    QDBusConnection bus;
    QDBusServiceWatcher compositor;
    bool visible = true;
    QFileSystemWatcher powerWatcher;
    QVariantMap power, config;
    void updatePower() {
        QFile file("power/state");
        if (!file.open(QIODevice::ReadOnly)) return;
        const auto data = file.read(7);
        if (data.size() != 6) return;
        const int level = qint8(data.at(0)), status = uchar(data.at(1)), plugged = qint8(data.at(2)), flags = uchar(data.at(3));
        if (level < -1 || level > 100 || status < 1 || status > 5 || plugged < -1 || plugged > 15 || flags > 3) return;
        const char *states[] = {"unknown", "unknown", "charging", "discharging", "not_charging", "full"};
        const QString charge = level < 0 ? "unknown" : status == 5 ? "full" : !level ? "empty" : flags & 1 ? "low" : "ok";
        const QString source = plugged == 2 ? "usb" : plugged == 4 ? "wireless" : plugged > 0 ? "other" : "none";
        QVariantMap next{{"battery_level", level}, {"battery_state", states[status]}, {"battery_status", charge},
                         {"charger_state", plugged < 0 ? "unknown" : plugged ? "on" : "off"},
                         {"charger_type", source}, {"psm_state", bool(flags & 2)}};
        if (!power.isEmpty()) {
            for (auto it = next.cbegin(); it != next.cend(); ++it) {
                if (power.value(it.key()) == it.value()) continue;
                auto signal = QDBusMessage::createSignal("/com/nokia/mce/signal", "com.nokia.mce.signal", it.key() + "_ind");
                signal << it.value();
                bus.send(signal);
            }
        }
        power.swap(next);
        const int brightness = uchar(data.at(4)), automatic = uchar(data.at(5));
        QVariantMap settings = config;
        settings.insert("/system/osso/dsm/display/als_enabled", true);
        settings.insert("/system/osso/dsm/display/max_display_brightness_levels", 100);
        if (brightness >= 1 && brightness <= 100) settings.insert("/system/osso/dsm/display/display_brightness", brightness);
        if (automatic <= 1) settings.insert("/system/osso/dsm/display/als_autobrightness", bool(automatic));
        for (auto it = settings.cbegin(); it != settings.cend(); ++it) {
            if (config.value(it.key()) == it.value()) continue;
            auto signal = QDBusMessage::createSignal("/com/nokia/mce/signal", "com.nokia.mce.signal", "config_change_ind");
            signal << it.key() << QVariant::fromValue(QDBusVariant(it.value()));
            bus.send(signal);
        }
        config.swap(settings);
    }
    void sendPowerControl(quint8 op, quint8 val) {
        QLocalSocket sock;
        sock.connectToServer(QDir::current().absoluteFilePath("power-ctl"));
        if (!sock.waitForConnected(250)) return;
        const char pkt[2] = {char(op), char(val)};
        sock.write(pkt, 2);
        sock.flush();
        sock.waitForBytesWritten(250);
    }
    void showLockScreen() {
        auto show = QDBusMessage::createMethodCall("org.nemomobile.lipstick", "/screenlock",
                                                   "org.nemomobile.lipstick.screenlock", "tklock_open");
        show << QStringLiteral("com.nokia.mce") << QStringLiteral("/com/nokia/mce/request")
             << QStringLiteral("com.nokia.mce.request") << QStringLiteral("tklock_callback")
             << uint(1) << true << false;
        auto call = new QDBusPendingCallWatcher(bus.asyncCall(show, 3000), this);
        connect(call, &QDBusPendingCallWatcher::finished, this, [](QDBusPendingCallWatcher *done) {
            fprintf(stderr, "SFOS_LOCKSCREEN_REQUEST=%s\n", done->isError() ? qPrintable(done->error().message()) : "sent");
            done->deleteLater();
        });
    }
public:
    void setVisible(bool on) {
        if (visible == on) return;
        visible = on;
        auto status = QDBusMessage::createSignal("/com/nokia/mce/signal", "com.nokia.mce.signal", "display_status_ind");
        status << (on ? QStringLiteral("on") : QStringLiteral("off"));
        bus.send(status);
        if (!on) showLockScreen();
    }
    Display(const QDBusConnection &connection, QObject *parent)
        : QDBusVirtualObject(parent), bus(connection),
          compositor("org.nemomobile.compositor", bus, QDBusServiceWatcher::WatchForRegistration) {
        connect(&powerWatcher, &QFileSystemWatcher::directoryChanged, this, [this] { updatePower(); });
        if (!powerWatcher.addPath("power")) fprintf(stderr, "SFOS_BATTERY_WATCH=unavailable\n");
        updatePower();
        connect(&compositor, &QDBusServiceWatcher::serviceRegistered, this, [this](const QString &service) {
            auto update = QDBusMessage::createMethodCall(service, "/", service, "setUpdatesEnabled");
            update << true;
            auto call = new QDBusPendingCallWatcher(bus.asyncCall(update, 5000), this);
            connect(call, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *done) {
                fprintf(stderr, "SFOS_DISPLAY_UPDATES=%s\n", done->isError() ? qPrintable(done->error().message()) : "on");
                if (!done->isError()) {
                    QFile marker("init-done");
                    if (!marker.open(QIODevice::WriteOnly)) qFatal("Could not publish session initialization");
                    if (QDir::home().exists(".config/jolla-startupwizard-usersession-done")) showLockScreen();
                }
                done->deleteLater();
            });
        });
    }
    QString introspect(const QString &) const override { return {}; }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override {
        if (message.interface() != "com.nokia.mce.request") return false;
        const auto method = message.member();
        if (method == "get_config_all" && message.arguments().isEmpty())
            return connection.send(message.createReply(QVariant::fromValue(config)));
        if (method == "get_config" && (message.signature() == "o" || message.signature() == "s")) {
            const auto arg = message.arguments().first();
            const auto key = message.signature() == "o" ? arg.value<QDBusObjectPath>().path() : arg.toString();
            if (!config.contains(key)) return connection.send(message.createErrorReply(QDBusError::UnknownProperty, "No Android setting"));
            return connection.send(message.createReply(QVariant::fromValue(QDBusVariant(config.value(key)))));
        }
        if (method == "set_config" && (message.signature() == "ov" || message.signature() == "sv")) {
            const auto arg = message.arguments().at(0);
            const auto key = message.signature().startsWith('o') ? arg.value<QDBusObjectPath>().path() : arg.toString();
            QVariant val = message.arguments().at(1);
            if (val.canConvert<QDBusVariant>()) val = val.value<QDBusVariant>().variant();
            if (key == "/system/osso/dsm/display/display_brightness") {
                const int pct = qBound(1, val.toInt(), 100);
                val = pct;
                if (config.value(key).toInt() != pct) sendPowerControl(1, quint8(pct));
            } else if (key == "/system/osso/dsm/display/als_autobrightness") {
                const bool on = val.toBool();
                val = on;
                if (!config.contains(key) || config.value(key).toBool() != on) sendPowerControl(2, quint8(on ? 1 : 0));
            }
            if (config.value(key) != val) {
                config.insert(key, val);
                auto signal = QDBusMessage::createSignal("/com/nokia/mce/signal", "com.nokia.mce.signal", "config_change_ind");
                signal << key << QVariant::fromValue(QDBusVariant(val));
                bus.send(signal);
            }
            return !message.isReplyRequired() || connection.send(message.createReply(true));
        }
        if (method.startsWith("get_") && message.arguments().isEmpty()) {
            auto value = power.constFind(method.mid(4));
            if (value != power.cend()) return connection.send(message.createReply(value.value()));
            if (method == "get_charging_suspendable") return connection.send(message.createReply(QVariant(false)));
            if (method == "get_forced_charging" || method == "get_charging_state")
                return connection.send(message.createReply(QStringLiteral("unknown")));
        }
        if (method == "keyboard_available_state_req") return connection.send(message.createReply(QStringLiteral("not-available")));
        if (method == "get_display_status") return connection.send(message.createReply(visible ? QStringLiteral("on") : QStringLiteral("off")));
        if (method == "tklock_callback") return !message.isReplyRequired() || connection.send(message.createReply());
        if (method == "req_display_state_off") {
            showLockScreen();
            return !message.isReplyRequired() || connection.send(message.createReply());
        }
        if (method == "get_touch_input_policy" || method == "get_keypad_input_policy")
            return connection.send(message.createReply(QStringLiteral("enabled")));
        return false;
    }
};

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

bool SessionBus::startCommunications() {
    auto bus = QDBusConnection::sessionBus();
    const auto dir = QDir::current();
    const auto loader = dir.absoluteFilePath("ld-linux-aarch64.so.1");
    const QStringList contactsArgs{"--inhibit-cache", "--preload", dir.absoluteFilePath("libsfoscontacts.so")};
    auto contactsEnv = QProcessEnvironment::systemEnvironment();
    contactsEnv.insert("SFOS_CONTACTS_IPC", "1");
    Child init;
    init.setProcessEnvironment(contactsEnv);
    init.start(loader, contactsArgs + QStringList{dir.absoluteFilePath("contacts-init"), "--init-private-contacts"});
    if (!init.waitForFinished(12000) || init.exitStatus() != QProcess::NormalExit || init.exitCode()) {
        fprintf(stderr, "SFOS_CONTACTS_INIT_ERROR=%d\n", init.exitCode());
        return false;
    }
    // No Android accounts, call intents or physical radio transports are exposed on this bus.
    auto startService = [&](Child &child, const QString &binary, const QString &name, bool contacts) {
        if (contacts) child.setProcessEnvironment(contactsEnv);
        child.setStandardOutputFile(QProcess::nullDevice());
        if (qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS")) child.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        else child.setStandardErrorFile(QProcess::nullDevice());
        child.start(loader, (contacts ? contactsArgs : QStringList{"--inhibit-cache"}) + QStringList{dir.absoluteFilePath(binary)});
        if (!child.waitForStarted(3000)) return false;
        for (int i = 0; i < 100; ++i) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 10);
            const auto pid = bus.interface()->servicePid(name);
            if (pid.isValid() && pid.value() == child.processId()) return true;
            if (child.waitForFinished(20)) break;
        }
        fprintf(stderr, "SFOS_SERVICE_FAILED=%s exit=%d state=%d\n", qPrintable(binary), child.exitCode(), int(child.state()));
        return false;
    };
    if (!startService(accounts, "mission-control-5", "org.freedesktop.Telepathy.AccountManager", false)
            || !startService(history, "commhistoryd", "org.nemomobile.CommHistory", true)
            || !startService(voice, "voicecall-manager", "org.nemomobile.voicecall", true)) return false;
    fprintf(stderr, "SFOS_COMMUNICATIONS=ready\n");
    return true;
}

bool SessionBus::start() {
    qputenv("SFOS_SUPERVISOR_PID", QByteArray::number(qint64(getpid())));
    const auto dir = QDir::current();
    for (const auto &binary : {"lipstick", "jolla-settings", "mce", "dbus-daemon"})
        if (!dependencies(binary)) return false;
    // Only processes in this private app directory can reach the bus. Activation is limited to explicit session services.
    const QByteArray address = "unix:path=" + dir.absoluteFilePath("user-bus").toUtf8();
    QByteArray xml = "<busconfig><type>session</type><listen>" + address + "</listen>"
        "<auth>EXTERNAL</auth><policy context=\"default\"><allow own=\"org.sailfishos.NativeQuick\"/>"
        "<allow send_destination=\"org.freedesktop.DBus\"/><allow receive_sender=\"org.freedesktop.DBus\"/>"
        "</policy></busconfig>";
    if (qEnvironmentVariableIsSet("SFOS_DESKTOP")) {
        xml.replace("</policy>", "<allow own=\"ca.desrt.dconf\"/><allow own=\"org.nemomobile.lipstick\"/><allow own=\"org.nemomobile.compositor\"/>"
            "<allow own=\"org.freedesktop.Notifications\"/><allow own=\"com.jolla.settings\"/><allow own=\"ui.jolla.startupwizard\"/>"
            "<allow own=\"com.jolla.clock\"/><allow own=\"com.jolla.gallery\"/><allow own=\"com.jolla.camera\"/>"
            "<allow own=\"com.jolla.jollastore\"/><allow own=\"org.freedesktop.PackageKit\"/><allow own=\"org.nemo.ssu\"/>"
            "<allow own=\"org.sailfishos.browser.ui\"/><allow own=\"org.sailfishos.browser\"/>"
            "<allow own=\"org.freedesktop.Telepathy.MissionControl5\"/><allow own=\"org.freedesktop.Telepathy.AccountManager\"/>"
            "<allow own=\"org.freedesktop.Telepathy.ChannelDispatcher\"/><allow own=\"org.freedesktop.Telepathy.Client.CommHistory\"/>"
            "<allow own=\"org.freedesktop.Telepathy.Client.qmlmessages\"/><allow own=\"org.nemomobile.CommHistory\"/>"
            "<allow own=\"org.nemomobile.AccountPresence\"/><allow own=\"org.nemomobile.MmsHandler\"/>"
            "<allow own=\"org.ofono.SmartMessagingAgent\"/><allow own=\"org.nemomobile.FileOperations\"/>"
            "<allow own=\"com.google.code.AccountsSSO.SingleSignOn\"/><allow own=\"com.nokia.singlesignonui\"/>"
            "<allow own_prefix=\"com.google.code.AccountsSSO.Accounts\"/>"
            "<allow own=\"org.nemomobile.voicecall\"/><allow own=\"com.jolla.voicecall.ui\"/><allow own=\"org.sailfishos.Messages\"/>"
            "<allow own=\"com.nokia.time\"/><allow own=\"com.nokia.voland\"/><allow own=\"com.nokia.profiled\"/><allow own=\"com.jolla.ambienced\"/>"
            "<allow own=\"org.freedesktop.Tracker3.Miner.Files\"/><allow own=\"com.jolla.contacts.ui\"/>"
            "<allow own=\"org.maliit.server\"/><allow own=\"com.jolla.keyboard\"/><allow own=\"org.freedesktop.systemd1\"/>"
            "<allow own_prefix=\"com.nokia.commhistory\"/><allow own_prefix=\"org.nemomobile.contacts.sqlite\"/>"
            "<allow own=\"com.jolla.PinQuery\"/><allow own=\"com.jolla.lipstick\"/><allow own=\"com.nokia.mce\"/>"
            "<allow own=\"org.sailfishos.lipstick\"/><allow own=\"org.nemomobile.lipstick.screenlock\"/>"
            "<allow own=\"org.nemomobile.devicelock\"/><allow own=\"org.ofono\"/><allow own=\"net.connman\"/><allow own=\"org.bluez\"/>"
            "<allow own=\"*\"/><allow send_destination=\"*\"/><allow receive_sender=\"*\"/>"
            "<deny send_path=\"/com/nokia/time\" send_member=\"wall_clock_settings\"/></policy>");
    }
    QByteArray deviceXml = xml;
    if (qEnvironmentVariableIsSet("SFOS_DESKTOP")) {
        dir.mkpath("dbus-services");
        dir.mkpath("system-dbus-services");
        auto addService = [&](const QString &serviceName, const QString &binary) {
            if (!dir.exists(binary)) return true;
            QFile svc(dir.absoluteFilePath("dbus-services/" + serviceName + ".service"));
            const QByteArray body = "[D-BUS Service]\nName=" + serviceName.toUtf8() + "\nExec="
                    + dir.absoluteFilePath("ld-linux-aarch64.so.1").toUtf8() + " --inhibit-cache "
                    + dir.absoluteFilePath(binary).toUtf8() + "\n";
            return svc.open(QIODevice::WriteOnly | QIODevice::Truncate) && svc.write(body) == body.size() && svc.flush();
        };
        if (!addService("org.nemomobile.FileOperations", "fileoperationsd")
                || !addService("com.google.code.AccountsSSO.SingleSignOn", "signond-bin")
                || !addService("org.freedesktop.Tracker3.Miner.Files", "pictures"))
            return false;
        syncInstalledDbusServices(false);
        xml.replace("</busconfig>", "<servicedir>" + dir.absoluteFilePath("dbus-services").toUtf8() + "</servicedir></busconfig>");
        deviceXml.replace("</busconfig>", "<servicedir>" + dir.absoluteFilePath("system-dbus-services").toUtf8() + "</servicedir></busconfig>");
    }
    auto writeConfig = [](const QString &name, const QByteArray &data) {
        QFile f(name);
        return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(data) == data.size() && f.flush();
    };
    if (!writeConfig("user-bus.conf", xml)) return false;
    if (qEnvironmentVariableIsSet("SFOS_DESKTOP") && !writeConfig("device-bus.conf", deviceXml)) return false;
    auto startBus = [&](QProcess &process, const char *variable, const QString &configFile, const QByteArray &endpoint) {
        if (!qputenv(variable, endpoint)) return false;
        process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        process.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                      {"--inhibit-cache", dir.absoluteFilePath("dbus-daemon"), "--nofork", "--nopidfile",
                       "--config-file=" + configFile, "--address=" + QString::fromUtf8(endpoint), "--print-address=1"});
        return process.waitForReadyRead(5000) && process.readLine().startsWith(endpoint);
    };
    const QByteArray sysAddr = "unix:path=" + dir.absoluteFilePath("device-bus").toUtf8();
    if (qEnvironmentVariableIsSet("SFOS_DESKTOP")) {
        // Export system bus address BEFORE launching the session bus so session-activated
        // daemons (e.g. org.sailfishos.QuickShare) inherit DBUS_SYSTEM_BUS_ADDRESS.
        if (!qputenv("DBUS_SYSTEM_BUS_ADDRESS", sysAddr)) return false;
    }
    if (!startBus(daemon, "DBUS_SESSION_BUS_ADDRESS", "user-bus.conf", address)) return false;
    if (qEnvironmentVariableIsSet("SFOS_DESKTOP") && !startBus(system, "DBUS_SYSTEM_BUS_ADDRESS", "device-bus.conf",
            sysAddr)) return false;
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected() || !bus.registerService(name)) {
        fprintf(stderr, "Session registration failed: %s\n", qPrintable(bus.lastError().message()));
        return false;
    }
    fprintf(stderr, "SFOS_DBUS=private owner=%s\n", qPrintable(bus.baseService()));
    checkGraphics();
    if (qEnvironmentVariableIsSet("SFOS_DESKTOP")) {
        auto device = QDBusConnection::connectToBus(QString::fromUtf8(qgetenv("DBUS_SYSTEM_BUS_ADDRESS")), "sfos-display");
        if (!keyguard.listen() || !device.registerObject("/devicelock", "org.nemomobile.lipstick.devicelock", &keyguard,
                QDBusConnection::ExportScriptableSlots | QDBusConnection::ExportScriptableSignals)
                || !device.registerService("org.nemomobile.devicelock")) {
            fprintf(stderr, "SFOS_KEYGUARD=unavailable\n");
            return false;
        }
        qDBusRegisterMetaType<BusEntry>();
        qDBusRegisterMetaType<QList<QDBusObjectPath>>();
        // The Android radio stays under host control. Only load the original D-Bus access policy plugin.
        ofono.setStandardOutputFile(QProcess::nullDevice());
        ofono.setStandardErrorFile(QProcess::nullDevice());
        ofono.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"), {"--inhibit-cache", dir.absoluteFilePath("ofonod"),
                    "--nodetach", "--nobacktrace", "--plugin=sailfish_access"});
        if (!ofono.waitForStarted(3000)) return false;
        auto installed = new InstalledApps(&system);
        if (!installed->start(device)) {
            fprintf(stderr, "SFOS_REGISTRY=unavailable\n");
            return false;
        }
        auto network = QDBusConnection::connectToBus(QString::fromUtf8(qgetenv("DBUS_SYSTEM_BUS_ADDRESS")), "sfos-network");
        auto connman = new Connman(network, &system);
        if (!connman->start()) fprintf(stderr, "SFOS_CONNMAN=unavailable\n");
        auto geoclue = new Geoclue(&system);
        geoclue->setStateCallback([connman](bool enabled) { connman->setGpsPowered(enabled); });
        if (!geoclue->start()) fprintf(stderr, "SFOS_GEOCLUE=unavailable\n");
        auto display = new Display(device, &system);
        QObject::connect(&keyguard, &AndroidKeyguard::stateChanged, display, [display](uint state) {
            display->setVisible(state == 0);
        });
        if (!device.registerVirtualObject("/com/nokia/mce/request", display) || !device.registerService("com.nokia.mce")) {
            fprintf(stderr, "SFOS_DISPLAY_ERROR=%s\n", qPrintable(device.lastError().message()));
            return false;
        }
        auto timeEnv = QProcessEnvironment::systemEnvironment();
        // timed passes paths relative to its working directory to glibc as zone names.
        timeEnv.insert("TZDIR", dir.absolutePath());
        const auto zone = timeEnv.value("TZ");
        if (dir.exists("usr/share/zoneinfo/" + zone)) timeEnv.insert("TZ", "usr/share/zoneinfo/" + zone);
        // The windowless test alone ships alarmcheck. Give timed a fresh, non-persistent event store there.
        if (dir.dirName() == "alarm-test" && dir.exists("alarmcheck")) timeEnv.insert("HOME", dir.absolutePath());
        timed.setProcessEnvironment(timeEnv);
        for (auto *service : {&timed, &profiled}) {
            service->setStandardOutputFile(QProcess::nullDevice());
            service->setStandardErrorFile(QProcess::nullDevice());
            service->start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                           {"--inhibit-cache", dir.absoluteFilePath(service == &timed ? "timed" : "profiled")});
            if (!service->waitForStarted(3000)) return false;
        }
        // Scale controls in quarter steps independently of the physical Wayland framebuffer.
        if (!dir.mkpath("display.d/locks")) return false;
        const QByteArray rawCutouts = qgetenv("SFOS_CUTOUTS").trimmed();
        const QByteArray rawCorners = qgetenv("SFOS_ROUNDED_CORNERS").trimmed();
        auto validIntMatrix = [](const QByteArray &s) {
            if (s.size() < 4 || !s.startsWith("[[") || !s.endsWith("]]")) return false;
            for (char c : s) {
                if (!((c >= '0' && c <= '9') || c == '[' || c == ']' || c == ',' || c == ' ' || c == '-')) return false;
            }
            return true;
        };
        const bool hasCutouts = validIntMatrix(rawCutouts);
        const bool hasCorners = validIntMatrix(rawCorners);
        QFile physical("display.d/locks/00-output");
        QByteArray keys = "/desktop/sailfish/silica/theme_pixel_ratio\n/desktop/sailfish/silica/theme_icon_subdir\n";
        if (hasCutouts) keys += "/desktop/sailfish/silica/cutouts\n";
        if (hasCorners) keys += "/desktop/sailfish/silica/rounded_corners\n";
        if (!physical.open(QIODevice::WriteOnly) || physical.write(keys) != keys.size() || !physical.flush()) return false;
        physical.close();
        QFile theme("display.d/00-native");
        // Match official Sailfish phone logical width (~576-617px, e.g. 1080/1.75=617, 1216/2.0=608, 720/1.25=576).
        const double ratio = qMax(4, qRound(qMin(qgetenv("SFOS_WIDTH").toInt() / 600.0,
                                                 qgetenv("SFOS_HEIGHT").toInt() / 1200.0) * 4)) / 4.0;
        QByteArray scale = "[desktop/sailfish/silica]\ntheme_pixel_ratio=" + QByteArray::number(ratio, 'f', 2)
                         + "\ntheme_icon_subdir='z2.0'\n";
        if (hasCutouts) scale += "cutouts=" + rawCutouts + "\n";
        if (hasCorners) scale += "rounded_corners=" + rawCorners + "\n";
        scale += "[meegotouch/theme]\nname='sailfish-default'\n"
                 "[desktop/lipstick-jolla-home]\nallow_homescreen_rotation=true\n";
        if (hasCutouts || hasCorners)
            fprintf(stderr, "SFOS_CUTOUT_DCONF cutouts=%s corners=%s\n",
                    hasCutouts ? rawCutouts.constData() : "none",
                    hasCorners ? rawCorners.constData() : "none");
        if (!theme.open(QIODevice::WriteOnly) || theme.write(scale) != scale.size() || !theme.flush()) return false;
        theme.close();
        QProcess setup;
        setup.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        setup.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"), {"--inhibit-cache", dir.absoluteFilePath("dconf-cli"),
            "compile", "display.db", "display.d"});
        if (!setup.waitForFinished(3000) || setup.exitCode() != 0) return false;
        dconf.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        dconf.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"), {"--inhibit-cache", dir.absoluteFilePath("dconf-service")});
        if (!dconf.waitForStarted(3000)) return false;
        auto request = QDBusMessage::createMethodCall("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                     "org.freedesktop.DBus", "NameHasOwner");
        request << QStringLiteral("ca.desrt.dconf");
        for (int i = 0; i < 60; ++i) {
            const auto reply = bus.call(request, QDBus::Block, 500);
            if (reply.type() == QDBusMessage::ReplyMessage && reply.arguments().value(0).toBool()) {
                if (qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS") || qEnvironmentVariableIsSet("SFOS_TRACE_TIMERS")) {
                    for (const auto *key : {"/desktop/sailfish/silica/theme_pixel_ratio", "/desktop/sailfish/silica/theme_icon_subdir", "/meegotouch/theme/name", "/desktop/sailfish/silica/hints_enabled"}) {
                        setup.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"), {"--inhibit-cache", dir.absoluteFilePath("dconf-cli"), "read", key});
                        if (!setup.waitForFinished(1500) || setup.exitCode()) return false;
                        fprintf(stderr, "SFOS_THEME %s=%s\n", key, setup.readAllStandardOutput().trimmed().constData());
                    }
                }
                fprintf(stderr, "SFOS_DCONF=ready\n");
                // Launch ambienced in parallel with timed/profiled/ofono readiness checks.
                bool ambStarted = false;
                if (dir.exists("ambienced")) {
                    auto ambEnv = QProcessEnvironment::systemEnvironment();
                    ambEnv.insert("QT_QPA_PLATFORM", "offscreen");
                    ambEnv.insert("QT_QPA_GENERIC_PLUGINS", "sfosdata");
                    if (dir.exists("libsfosfs.so")) ambEnv.insert("LD_PRELOAD", dir.absoluteFilePath("libsfosfs.so"));
                    ambience.setProcessEnvironment(ambEnv);
                    ambience.setStandardOutputFile(QProcess::nullDevice());
                    ambience.setProcessChannelMode(QProcess::ForwardedErrorChannel);
                    ambience.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                                   {"--inhibit-cache", dir.absoluteFilePath("ambienced")});
                    ambStarted = ambience.waitForStarted(3000);
                }
                auto mode = QDBusMessage::createMethodCall("com.nokia.time", "/com/nokia/time", "com.nokia.time", "mode");
                mode << QStringLiteral("USER");
                auto volume = QDBusMessage::createMethodCall("com.nokia.profiled", "/com/nokia/profiled", "com.nokia.profiled", "get_value");
                volume << QString() << QStringLiteral("ringing.alert.volume");
                bool timeReady = false, profileReady = false, modemReady = false, ambReady = !ambStarted;
                for (int attempt = 0; attempt < 60; ++attempt) {
                    if (!timeReady) {
                        const auto result = device.call(mode, QDBus::Block, 500);
                        timeReady = result.type() == QDBusMessage::ReplyMessage && result.arguments().value(0).toBool();
                    }
                    if (!profileReady) {
                        const auto result = bus.call(volume, QDBus::Block, 500);
                        bool valid = false;
                        const int level = result.arguments().value(0).toInt(&valid);
                        profileReady = result.type() == QDBusMessage::ReplyMessage && valid && level >= 0 && level <= 100;
                    }
                    if (!modemReady) modemReady = modemManagerReady(device, ofono.processId());
                    if (!ambReady) {
                        const auto pid = bus.interface()->servicePid("com.jolla.ambienced");
                        ambReady = pid.isValid() && pid.value() == ambience.processId();
                    }
                    if (timeReady && profileReady && modemReady && ambReady) break;
                    if ((!timeReady && timed.waitForFinished(15)) || (!profileReady && profiled.waitForFinished(15))
                            || (!modemReady && ofono.waitForFinished(15))) break;
                    if (!ambReady && ambience.waitForFinished(5)) break;
                }
                fprintf(stderr, "SFOS_SERVICES=timed:%d profiled:%d\n", int(timeReady), int(profileReady));
                if (ambStarted) {
                    if (ambReady) {
                        auto refresh = QDBusMessage::createMethodCall("com.jolla.ambienced", "/com/jolla/ambienced",
                                                                      "com.jolla.ambienced", "refreshAmbiences");
                        bus.asyncCall(refresh, 5000);
                        fprintf(stderr, "SFOS_AMBIENCED=ready\n");
                    } else {
                        fprintf(stderr, "SFOS_AMBIENCED=unavailable\n");
                    }
                }
                return timeReady && profileReady && modemReady && startCommunications();
            }
            if (dconf.waitForFinished(25)) break;
        }
        fprintf(stderr, "SFOS_DCONF=unavailable\n");
        return false;
    }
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

void SessionBus::syncInstalledDbusServices(bool reloadDaemons) {
    const auto dir = QDir::current();
    const QString work = dir.absolutePath();
    auto syncDir = [&](const QString &srcRel, const QString &dstRel) {
        QDir srcDir(work + "/" + srcRel);
        if (!srcDir.exists()) return;
        dir.mkpath(dstRel);
        int synced = 0;
        for (const auto &fi : srcDir.entryInfoList({"*.service"}, QDir::Files | QDir::Readable)) {
            QFile f(fi.absoluteFilePath());
            if (!f.open(QIODevice::ReadOnly)) continue;
            QString svcName, execLine;
            while (!f.atEnd()) {
                const QString line = QString::fromUtf8(f.readLine()).trimmed();
                if (line.startsWith("Name=")) svcName = line.mid(5).trimmed();
                else if (line.startsWith("Exec=")) execLine = line.mid(5).trimmed();
            }
            if (svcName.isEmpty() || execLine.isEmpty()) continue;
            if (svcName == "org.nemomobile.FileOperations"
                    || svcName == "com.google.code.AccountsSSO.SingleSignOn"
                    || svcName == "org.freedesktop.Geoclue.Master"
                    || svcName.startsWith("org.freedesktop.Geoclue.Providers.")) continue;
            const QStringList parts = execLine.split(QRegularExpression("\\s+"), QString::SkipEmptyParts);
            if (parts.isEmpty()) continue;
            QString exe = parts.first();
            const QStringList tail = parts.mid(1);
            if (exe == "/bin/false" || exe == "/usr/bin/false") continue;
            if (exe.startsWith("/usr/bin/")) {
                const QString cand = work + "/bin/" + exe.mid(9);
                if (QFileInfo::exists(cand)) exe = cand;
            } else if (exe.startsWith("/usr/libexec/")) {
                const QString cand = work + exe;
                if (QFileInfo::exists(cand)) exe = cand;
            }
            if (!QFileInfo::exists(exe)) continue;
            QString wrapped;
            QFile ef(exe);
            QByteArray head;
            if (ef.open(QIODevice::ReadOnly)) head = ef.read(160);
            if (head.startsWith("#!")) {
                const int nl = head.indexOf('\n');
                const QByteArray sh = (nl > 0 ? head.left(nl) : head);
                if (sh.contains("python") && QFileInfo::exists(work + "/bin/python3")) {
                    wrapped = work + "/bin/python3 " + exe;
                } else if ((sh.contains("/sh") || sh.contains("bash")) && QFileInfo::exists(work + "/bin/sh")) {
                    wrapped = work + "/bin/sh " + exe;
                } else {
                    wrapped = exe;
                }
            } else if (head.size() >= int(sizeof(Elf64_Ehdr)) && head.at(0) == 0x7f && head.at(1) == 'E'
                       && head.at(2) == 'L' && head.at(3) == 'F') {
                // Check ELF64 PT_INTERP header to distinguish glibc dynamic ELFs from static musl binaries (e.g. invoker).
                Elf64_Ehdr eh{};
                memcpy(&eh, head.constData(), sizeof(eh));
                bool isGlibcDyn = false;
                if (eh.e_ident[EI_CLASS] == ELFCLASS64 && eh.e_machine == EM_AARCH64
                        && eh.e_phnum > 0 && eh.e_phnum <= 64 && eh.e_phentsize >= sizeof(Elf64_Phdr)) {
                    for (uint16_t i = 0; i < eh.e_phnum; ++i) {
                        Elf64_Phdr ph{};
                        if (!ef.seek(qint64(eh.e_phoff + uint64_t(i) * eh.e_phentsize))
                                || ef.read(reinterpret_cast<char *>(&ph), sizeof(ph)) != sizeof(ph)) break;
                        if (ph.p_type == PT_INTERP && ph.p_filesz > 0 && ph.p_filesz < 256) {
                            if (ef.seek(qint64(ph.p_offset)) && ef.read(qint64(ph.p_filesz)).contains("ld-linux-aarch64"))
                                isGlibcDyn = true;
                            break;
                        }
                    }
                }
                if (isGlibcDyn) {
                    wrapped = work + "/ld-linux-aarch64.so.1 --inhibit-cache";
                    if (QFileInfo::exists(work + "/libsfosfs.so"))
                        wrapped += " --preload " + work + "/libsfosfs.so";
                    wrapped += " " + exe;
                } else {
                    wrapped = exe;
                }
            } else {
                wrapped = exe;
            }
            if (!tail.isEmpty()) wrapped += " " + tail.join(' ');
            QFile out(work + "/" + dstRel + "/" + svcName + ".service");
            const QByteArray body = "[D-BUS Service]\nName=" + svcName.toUtf8() + "\nExec=" + wrapped.toUtf8() + "\n";
            if (out.open(QIODevice::WriteOnly | QIODevice::Truncate) && out.write(body) == body.size()) {
                ++synced;
                fprintf(stderr, "SFOS_DBUS_SVC=%s exec=%s\n", qPrintable(svcName), qPrintable(wrapped));
            }
        }
        if (synced > 0) fprintf(stderr, "SFOS_DBUS_SYNC=%s count=%d\n", qPrintable(dstRel), synced);
    };
    syncDir("usr/share/dbus-1/services", "dbus-services");
    syncDir("usr/share/dbus-1/system-services", "system-dbus-services");
    if (reloadDaemons) {
        auto reload = [](QDBusConnection conn) {
            if (!conn.isConnected()) return;
            auto m = QDBusMessage::createMethodCall("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                    "org.freedesktop.DBus", "ReloadConfig");
            conn.asyncCall(m, 3000);
        };
        reload(QDBusConnection::sessionBus());
        const QString sysAddr = QString::fromUtf8(qgetenv("DBUS_SYSTEM_BUS_ADDRESS"));
        if (!sysAddr.isEmpty()) reload(QDBusConnection::connectToBus(sysAddr, "sfos-dbus-reload"));
    }
}

SessionBus::~SessionBus() {
    for (auto *process : {&voice, &history, &accounts, &ambience, &profiled, &timed, &ofono, &dconf, &system, &daemon}) {
        if (process->state() == QProcess::NotRunning) continue;
        process->terminate();
        if (!process->waitForFinished(500)) { process->kill(); process->waitForFinished(500); }
    }
}
