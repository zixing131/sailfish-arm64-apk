#include <QtCore/qurl.h>
#include <QtNetwork/qhostaddress.h>
#include "network.h"
#include <QtCore/qcoreapplication.h>
#include <QtCore/qdir.h>
#include <QtDBus/qdbusargument.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusconnectioninterface.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbusreply.h>
#include <QtCore/qeventloop.h>
#include <QtQml/qqmlengine.h>
#include <QtQml/qqmlcomponent.h>
#include <memory>
#include <QtCore/qcryptographichash.h>
#include <QtCore/qtimer.h>
#include <QtCore/qtemporaryfile.h>
#include <QtNetwork/qhostinfo.h>
#include <QtNetwork/qnetworkaccessmanager.h>
#include <QtNetwork/qnetworkconfigmanager.h>
#include <QtNetwork/qnetworkreply.h>
#include <cstdio>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (argc == 2 && QByteArray(argv[1]) == "--browser-test" && qgetenv("SFOS_DEVICE_TESTS") == "1") {
        qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + QDir::current().absoluteFilePath("user-bus").toUtf8());
        auto request = QDBusMessage::createMethodCall("org.sailfishos.browser.ui", "/ui", "org.sailfishos.browser.ui", "openUrl");
        const QString html = "<!doctype html><meta name='viewport' content='width=device-width'><title>SFOS page</title>"
                             "<style>body{margin:0;background:#12c544}div{position:fixed;right:0;top:0;width:50%;height:100%;background:#a825e8}"
                             "body.flip{background:#a825e8}body.flip div{background:#12c544}</style><div></div>"
                             "<script>let count=0;const t=setInterval(()=>{document.body.classList.toggle('flip');"
                             "if(++count===7)clearInterval(t)},900)</script>";
        QTemporaryFile page(QDir::current().absoluteFilePath("browser-test/local-XXXXXX.html"));
        const auto bytes = html.toUtf8();
        if (!page.open() || page.write(bytes) != bytes.size() || !page.flush()) return 21;
        page.setAutoRemove(false); // The browser loads asynchronously. The isolated work directory owns the page.
        page.close();
        request << QStringList{QUrl::fromLocalFile(page.fileName()).toString()};
        const auto reply = QDBusConnection::sessionBus().call(request, QDBus::Block, 4000);
        if (reply.type() != QDBusMessage::ReplyMessage) return 20;
        puts("SFOS_BROWSER_REQUEST=sent");
        return 0;
    }
    if (argc == 2 && QByteArray(argv[1]) == "--fileops-test" && qgetenv("SFOS_DEVICE_TESTS") == "1") {
        qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + QDir::current().absoluteFilePath("user-bus").toUtf8());
        auto bus = QDBusConnection::sessionBus();
        const QString svc = "org.nemomobile.FileOperations";
        if (!bus.isConnected() || bus.interface()->isServiceRegistered(svc).value()) return 30;
        QDBusReply<QString> xml = bus.call(QDBusMessage::createMethodCall(svc, "/",
                "org.freedesktop.DBus.Introspectable", "Introspect"), QDBus::Block, 5000);
        if (!xml.isValid() || !xml.value().contains("org.nemomobile.FileOperations")
                || !xml.value().contains("Copy") || !xml.value().contains("Rename") || !xml.value().contains("Delete"))
            return 31;
        const auto pid = bus.interface()->servicePid(svc);
        if (!pid.isValid() || pid.value() == 0) return 32;
        QFile cmdline(QString("/proc/%1/cmdline").arg(pid.value()));
        if (!cmdline.open(QIODevice::ReadOnly) || !cmdline.readAll().contains("fileoperationsd")) return 33;
        // Exercise real operations strictly inside an ephemeral session subdir, never host/user files.
        QDir dir(QDir::current().absoluteFilePath("fileops-test"));
        dir.removeRecursively();
        if (!QDir::current().mkpath("fileops-test/dst")) return 34;
        const QString src = dir.absoluteFilePath("a.txt");
        QFile f(src);
        if (!f.open(QIODevice::WriteOnly) || f.write("sfos") != 4) return 35;
        f.close();
        auto callOp = [&](const QString &method, const QVariantList &args) {
            auto m = QDBusMessage::createMethodCall(svc, "/", svc, method);
            m.setArguments(args);
            QDBusReply<uint> r = bus.call(m, QDBus::Block, 4000);
            return r.isValid() ? int(r.value()) : -1;
        };
        if (callOp("Copy", {QStringList{src}, dir.absoluteFilePath("dst")}) < 0) return 36;
        const QString copied = dir.absoluteFilePath("dst/a.txt");
        for (int i = 0; i < 40 && !QFile::exists(copied); ++i) {
            QEventLoop loop;
            QTimer::singleShot(25, &loop, &QEventLoop::quit);
            loop.exec();
        }
        QFile cf(copied);
        if (!cf.open(QIODevice::ReadOnly) || cf.readAll() != "sfos") return 37;
        cf.close();
        const QString renamed = dir.absoluteFilePath("dst/b.txt");
        if (callOp("Rename", {copied, renamed}) < 0) return 38;
        for (int i = 0; i < 40 && !QFile::exists(renamed); ++i) {
            QEventLoop loop;
            QTimer::singleShot(25, &loop, &QEventLoop::quit);
            loop.exec();
        }
        if (!QFile::exists(renamed) || QFile::exists(copied)) return 39;
        if (callOp("Delete", {QStringList{src, renamed}}) < 0) return 40;
        for (int i = 0; i < 40 && (QFile::exists(src) || QFile::exists(renamed)); ++i) {
            QEventLoop loop;
            QTimer::singleShot(25, &loop, &QEventLoop::quit);
            loop.exec();
        }
        const bool deleted = !QFile::exists(src) && !QFile::exists(renamed);
        dir.removeRecursively();
        if (!deleted) return 41;
        printf("SFOS_FILEOPS_CHECK=on-demand-verified pid=%u\n", pid.value());
        return 0;
    }
    if (argc == 2 && QByteArray(argv[1]) == "--accounts-test" && qgetenv("SFOS_DEVICE_TESTS") == "1") {
        qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + QDir::current().absoluteFilePath("user-bus").toUtf8());
        auto bus = QDBusConnection::sessionBus();
        const QString sso = "com.google.code.AccountsSSO.SingleSignOn";
        const QString ssoPath = "/com/google/code/AccountsSSO/SingleSignOn";
        if (!bus.isConnected() || bus.interface()->isServiceRegistered(sso).value()) return 42;
        QDBusReply<QStringList> methods = bus.call(QDBusMessage::createMethodCall(sso, ssoPath,
                sso + ".AuthService", "queryMethods"), QDBus::Block, 8000);
        if (!methods.isValid() || !methods.value().contains("oauth2") || !methods.value().contains("password")) {
            fprintf(stderr, "SFOS_ACCOUNTS_ERR=methods valid=%d err=%s list=%s\n", int(methods.isValid()),
                    qPrintable(methods.error().message()), qPrintable(methods.value().join(",")));
            return 43;
        }
        auto mechCall = QDBusMessage::createMethodCall(sso, ssoPath, sso + ".AuthService", "queryMechanisms");
        mechCall << QStringLiteral("oauth2");
        QDBusReply<QStringList> mechs = bus.call(mechCall, QDBus::Block, 6000);
        if (!mechs.isValid() || !mechs.value().contains("web_server")) {
            fprintf(stderr, "SFOS_ACCOUNTS_ERR=mechs valid=%d err=%s list=%s\n", int(mechs.isValid()),
                    qPrintable(mechs.error().message()), qPrintable(mechs.value().join(",")));
            return 44;
        }
        const auto pid = bus.interface()->servicePid(sso);
        if (!pid.isValid() || pid.value() == 0) return 45;
        QFile osRel(QDir::current().absoluteFilePath("etc/os-release"));
        QFile mid(QDir::current().absoluteFilePath("var/lib/dbus/machine-id"));
        QFile uidFile(QDir::current().absoluteFilePath("etc/unique-id"));
        if (!osRel.open(QIODevice::ReadOnly) || !osRel.readAll().contains("5.2.0.22")) return 46;
        if (!mid.open(QIODevice::ReadOnly) || mid.readAll().trimmed().size() != 32) return 47;
        if (QFile::exists(QDir::current().absoluteFilePath("etc/machine-id"))) return 47;
        const QByteArray imei = uidFile.open(QIODevice::ReadOnly) ? uidFile.readAll().trimmed() : QByteArray();
        if (imei.size() != 15) return 47;
        for (char c : imei) if (c < '0' || c > '9') return 47;
        // Confirm Qt bearer plugin (libqconnmanbearer.so) reports online via net.connman.
        QNetworkConfigurationManager ncm;
        if (!ncm.isOnline()) {
            QEventLoop loop;
            QObject::connect(&ncm, &QNetworkConfigurationManager::updateCompleted, &loop, &QEventLoop::quit);
            QTimer::singleShot(3000, &loop, &QEventLoop::quit);
            ncm.updateConfigurations();
            loop.exec();
        }
        if (!ncm.isOnline()) return 51;
        // Confirm Jolla provider + jolla-store service + SSU DeviceInfo + storedkeys load cleanly.
        const QString keysPath = QDir::homePath() + "/.local/share/system/privileged/Keys/storedkeys.ini";
        if (!QFile::exists(keysPath)) return 49;
        QFile iso(QDir::current().absoluteFilePath("usr/share/zoneinfo/iso3166.tab"));
        QFile zones(QDir::current().absoluteFilePath("usr/share/zoneinfo/zone.tab"));
        QDir langs(QDir::current().absoluteFilePath("usr/share/jolla-supported-languages"));
        if (!iso.exists() || !zones.exists() || langs.entryList({"*.conf"}, QDir::Files).size() < 10) return 50;
        QQmlEngine engine;
        QQmlComponent check(&engine);
        check.setData(R"qml(
            import QtQml 2.2
            import Sailfish.Accounts 1.0
            import Sailfish.Policy 1.0
            import Nemo.Ssu 1.1
            QtObject {
                property AccountManager mgr: AccountManager {}
                property var providers: mgr.providerNames
                property var services: mgr.serviceNames
                property var jolla: mgr.provider("jolla")
                property var storeSvc: mgr.service("jolla-store")
                readonly property string jollaName: jolla ? (jolla.name || "") : ""
                readonly property string storeName: storeSvc ? (storeSvc.name || "") : ""
                readonly property bool policyOk: AccessPolicy.accountCreationEnabled
                readonly property string model: DeviceInfo.deviceModel()
                readonly property bool ok: jollaName === "jolla" && storeName === "jolla-store" && policyOk
                                           && model.length > 0 && model !== "UNKNOWN"
            }
        )qml", QUrl());
        std::unique_ptr<QObject> obj(check.create());
        if (!obj || !obj->property("ok").toBool()) {
            fprintf(stderr, "SFOS_ACCOUNTS_ERR=qml err=%s providers=%s services=%s jolla=%s store=%s model=%s\n",
                    qPrintable(check.errorString()),
                    obj ? qPrintable(obj->property("providers").toStringList().join(",")) : "",
                    obj ? qPrintable(obj->property("services").toStringList().join(",")) : "",
                    obj ? qPrintable(obj->property("jollaName").toString()) : "",
                    obj ? qPrintable(obj->property("storeName").toString()) : "",
                    obj ? qPrintable(obj->property("model").toString()) : "");
            return 48;
        }
        printf("SFOS_ACCOUNTS_CHECK=signond-oauth2-password-jolla-ready pid=%u methods=%s mechs=%s model=%s imeiLen=%d\n",
               pid.value(), qPrintable(methods.value().join(",")), qPrintable(mechs.value().join(",")),
               qPrintable(obj->property("model").toString()), int(imei.size()));
        return 0;
    }
    if (argc != 1 || !configureNetwork()) return 1;
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", "unix:path=" + QDir::current().absoluteFilePath("device-bus").toUtf8());
    qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + QDir::current().absoluteFilePath("user-bus").toUtf8());
    QQmlEngine engine;
    QQmlComponent probe(&engine);
    probe.setData(R"qml(
        import QtQml 2.2
        import Connman 0.2
        import org.kde.bluezqt 1.0 as BluezQt
        import org.nemomobile.systemsettings 1.0
        import Nemo.Mce 1.0
        import Nemo.Alarms 1.0
        NetworkManager {
            property AlarmsModel alarms: AlarmsModel {}
            property AlarmsModel timers: AlarmsModel { onlyCountdown: true }
            property ProfileControl soundProfile: ProfileControl {}
            property DisplaySettings screen: DisplaySettings {}
            readonly property bool displayReady: screen.populated
            readonly property int brightness: screen.brightness
            readonly property bool automatic: screen.autoBrightnessEnabled
            readonly property bool timeReady: alarms.populated && timers.populated
            readonly property bool profileReady: soundProfile.profile.length > 0 && soundProfile.ringerVolume >= 0 && soundProfile.ringerVolume <= 100
            property BatteryStatus battery: BatteryStatus {}
            property MceBatteryLevel gauge: MceBatteryLevel {}
            property MceBatteryState power: MceBatteryState {}
            property MceChargerState cable: MceChargerState {}
            property MceChargerType charger: MceChargerType {}
            property McePowerSaveMode saving: McePowerSaveMode {}
            readonly property bool powerReady: gauge.valid && power.valid && cable.valid && charger.valid && saving.valid
                                               && gauge.percent === battery.chargePercentage
                                               && (battery.chargerStatus === BatteryStatus.Connected) === cable.charging
            readonly property string powerState: [gauge.percent, power.value, charger.type, saving.active].join(":")
            property NetworkTechnology bluetooth: NetworkTechnology { path: Connman.bluetoothTechnologyPath }
            readonly property QtObject bluez: BluezQt.Manager
            readonly property int adapters: BluezQt.Manager.adapters.length
            readonly property int devices: BluezQt.Manager.devices.length
            readonly property int btState: !bluetooth.available ? 0 : !adapters ? 1 : bluetooth.powered ? 3 : 2
            readonly property bool btMatches: !adapters || (adapters === 1 && BluezQt.Manager.adapters[0].powered === bluetooth.powered)
            readonly property string routeType: defaultRoute ? defaultRoute.type : ""
            property NetworkTechnology cellular: NetworkTechnology { path: Connman.cellularTechnologyPath }
            readonly property bool mobileConnected: cellular.available && cellular.powered && cellular.connected
            property NetworkTechnology radio: NetworkTechnology { path: Connman.wifiTechnologyPath }
            readonly property bool wifiActive: radio.available && radio.powered && radio.connected
                                               && connectedWifi != null && connectedWifi.connected
                                               && connectedWifi.name === "Android Wi-Fi"
                                               && connectedWifi.state === state
        }
    )qml", QUrl());
    std::unique_ptr<QObject> manager(probe.create());
    if (!manager) { fprintf(stderr, "%s\n", qPrintable(probe.errorString())); return 5; }
    QEventLoop wait;
    QTimer::singleShot(1500, &wait, &QEventLoop::quit);
    wait.exec();
    const bool timeReady = manager->property("timeReady").toBool();
    const bool profileReady = manager->property("profileReady").toBool();
    fprintf(stderr, "SFOS_QML_SERVICES=alarms:%d profile:%d\n", int(timeReady), int(profileReady));
    if (!timeReady || !profileReady) return 10;
    auto get = QDBusMessage::createMethodCall("com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request", "get_config_all");
    auto device = QDBusConnection::systemBus();
    const auto modems = device.call(QDBusMessage::createMethodCall("org.ofono", "/", "org.ofono.Manager", "GetModems"), QDBus::Block, 1000);
    if (modems.type() != QDBusMessage::ReplyMessage || modems.signature() != "a(oa{sv})") return 13;
    const auto list = qvariant_cast<QDBusArgument>(modems.arguments().first());
    list.beginArray();
    if (!list.atEnd()) return 14;
    list.endArray();
    puts("SFOS_OFONO_MODEMS=empty");
    const auto user = QDBusConnection::sessionBus();
    auto property = [&](const QString &name, const QString &path, const QString &iface, const QString &key) {
        auto query = QDBusMessage::createMethodCall(name, path, "org.freedesktop.DBus.Properties", "Get");
        query << iface << key;
        QDBusReply<QDBusVariant> reply = user.call(query, QDBus::Block, 1500);
        return reply.isValid() ? reply.value().variant() : QVariant();
    };
    const QString accountManager = "org.freedesktop.Telepathy.AccountManager";
    const auto accounts = property(accountManager, "/org/freedesktop/Telepathy/AccountManager", accountManager, "ValidAccounts");
    if (accounts.userType() != qMetaTypeId<QDBusArgument>()) return 15;
    const auto names = qvariant_cast<QDBusArgument>(accounts);
    if (names.currentSignature() != "ao") return 16;
    names.beginArray();
    if (!names.atEnd()) return 17;
    names.endArray();
    const auto providers = property("org.nemomobile.voicecall", "/", "org.nemomobile.voicecall.VoiceCallManager", "providers");
    if (providers.type() != QVariant::StringList || !providers.toStringList().isEmpty()) return 18;
    QDBusReply<QString> history = user.call(QDBusMessage::createMethodCall("org.nemomobile.CommHistory", "/org/nemomobile/CommHistory",
            "org.freedesktop.DBus.Introspectable", "Introspect"), QDBus::Block, 1500);
    if (!history.isValid() || !history.value().contains("org.nemomobile.CommHistory")) return 19;
    puts("SFOS_COMMUNICATIONS=empty-accounts-no-provider-history-ready");
    QDBusReply<QVariantMap> settings = device.call(get, QDBus::Block, 1000);
    if (!settings.isValid() || !manager->property("displayReady").toBool()) return 11;
    int values[] = {255, 255};
    for (int i = 0; i < 2; ++i) {
        const QString key = i ? "/system/osso/dsm/display/als_autobrightness" : "/system/osso/dsm/display/display_brightness";
        if (!settings.value().contains(key)) continue;
        auto one = QDBusMessage::createMethodCall("com.nokia.mce", "/com/nokia/mce/request", "com.nokia.mce.request", "get_config");
        one << (i ? QVariant(key) : QVariant::fromValue(QDBusObjectPath(key)));
        QDBusReply<QDBusVariant> value = device.call(one, QDBus::Block, 1000);
        const auto expected = settings.value().value(key);
        if (!value.isValid() || expected.type() != (i ? QVariant::Bool : QVariant::Int) || value.value().variant() != expected
                || manager->property(i ? "automatic" : "brightness") != expected) return 12;
        values[i] = expected.toInt();
    }
    fprintf(stderr, "SFOS_DISPLAY_CONFIG=%d:%d\n", values[0], values[1]);
    const auto route = manager->property("routeType").toString();
    const auto state = manager->property("state").toString();
    fprintf(stderr, "SFOS_NETWORK_STATE=%s type=%s\n", qPrintable(state), qPrintable(route));
    if (!manager->property("valid").toBool() || !manager->property("connected").toBool()
            || (state != "online" && state != "ready") || route.isEmpty()
            || (route == "wifi" && !manager->property("wifiActive").toBool())) return 6;
    const bool mobile = manager->property("mobileConnected").toBool();
    if (route == "cellular" && !mobile) return 9;
    fprintf(stderr, "SFOS_CELLULAR=%d default=%d\n", int(mobile), int(route == "cellular"));
    fprintf(stderr, "SFOS_BLUETOOTH_STATE=%d adapters=%d\n", manager->property("btState").toInt(), manager->property("adapters").toInt());
    auto *bluez = manager->property("bluez").value<QObject *>();
    if (!bluez || !bluez->property("initialized").toBool() || !bluez->property("operational").toBool()
            || !manager->property("btMatches").toBool() || manager->property("devices").toInt() != 0) return 7;
    puts("SFOS_BLUETOOTH_PRIVATE=empty");
    fprintf(stderr, "SFOS_POWER=%s\n", qPrintable(manager->property("powerState").toString()));
    if (!manager->property("powerReady").toBool()) return 8;
    auto host = QHostInfo::fromName("releases.jolla.com");
    if (host.addresses().isEmpty()) {
        fprintf(stderr, "DNS: %s\n", qPrintable(host.errorString()));
        return 2;
    }
    QNetworkAccessManager network;
    auto *reply = network.get(QNetworkRequest(QUrl("https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/repodata/repomd.xml")));
    QTimer::singleShot(16000, reply, &QNetworkReply::abort);
    QObject::connect(reply, &QNetworkReply::finished, [&] {
        if (reply->error() != QNetworkReply::NoError || reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) {
            fprintf(stderr, "HTTPS: %s\n", qPrintable(reply->errorString()));
            return app.exit(3);
        }
        auto hash = QCryptographicHash::hash(reply->readAll(), QCryptographicHash::Sha256).toHex();
        if (hash != "d0d733df4cf9670818ec75b061ed22c20085dd0b3335008cbae5bd3cf941f090") return app.exit(4);
        puts("SFOS_DNS_TLS=verified");
        app.quit();
    });
    return app.exec();
}
