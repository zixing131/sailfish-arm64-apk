#include <QtCore/qcoreapplication.h>
#include <QtCore/qdir.h>
#include <QtCore/qeventloop.h>
#include <QtCore/qtimer.h>
#include <QtQml/qqmlcomponent.h>
#include <QtQml/qqmlengine.h>
#include <cstdio>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto home = QDir::current().absoluteFilePath("contacts-test");
    if (argc != 2 || qgetenv("SFOS_DEVICE_TESTS") != "1" || QDir::home().canonicalPath() != home
            || QDir(QString::fromUtf8(qgetenv("XDG_DATA_HOME"))).canonicalPath() != home) return 1;
    const QByteArray mode(argv[1]);
    const bool write = mode == "write", watch = mode == "watch", warm = mode == "warm";
    if (!write && !watch && !warm && mode != "read") return 1;
    if (warm || watch || qgetenv("SFOS_CONTACTS_IPC") == "1") {
        struct stat ipc{};
        if (qgetenv("SFOS_CONTACTS_IPC") != "1" || lstat("ipc", &ipc) || !S_ISDIR(ipc.st_mode)
                || ipc.st_uid != geteuid() || (ipc.st_mode & 07777) != 0700) return 1;
    }
    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.setData(R"qml(
        import QtQml 2.2
        import org.nemomobile.contacts 1.0
        PeopleModel {
            filterType: PeopleModel.FilterAll
            property Person sample: Person { firstName: "Native"; lastName: "Fixture" }
            property bool written: false
            property bool rejected: false
            onSavePersonSucceeded: written = true
            onSavePersonFailed: rejected = true
            function createEntry() { if (!savePerson(sample)) rejected = true }
            function matches() {
                var person = count === 1 ? personByRow(0) : null
                return !!person && person.firstName === sample.firstName && person.lastName === sample.lastName
            }
        }
    )qml", QUrl());
    std::unique_ptr<QObject> people(component.create());
    if (!people) { fprintf(stderr, "%s\n", qPrintable(component.errorString())); return 2; }
    QTimer timeout;
    timeout.setSingleShot(true);
    timeout.start(watch ? 20000 : 8000);
    bool loaded = false;
    while (timeout.isActive()) {
        if (people->property("rejected").toBool()) return 3;
        if (people->property("populated").toBool()) {
            if (!loaded) {
                loaded = true;
                if (mode != "read" && people->property("count") != QVariant(0)) return 4;
                if (warm) { puts("SFOS_CONTACT_EMPTY"); return 0; }
                if (watch) {
                    puts("SFOS_CONTACT_READY");
                    if (fflush(stdout)) return 4;
                }
                if (write && !QMetaObject::invokeMethod(people.get(), "createEntry")) return 4;
            }
            QVariant matches;
            if ((!write || people->property("written").toBool()) && QMetaObject::invokeMethod(people.get(), "matches", Q_RETURN_ARG(QVariant, matches))
                    && matches.toBool()) {
                puts(write ? "SFOS_CONTACT_WRITTEN" : "SFOS_CONTACT_READ");
                return 0;
            }
        }
        QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents);
    }
    fprintf(stderr, "Contacts check failed: write=%d loaded=%d completed=%d count=%d\n", write, loaded,
            people->property("written").toBool(), people->property("count").toInt());
    return 5;
}
