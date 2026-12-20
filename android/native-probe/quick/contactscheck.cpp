#include <QtCore/qcoreapplication.h>
#include <QtCore/qdir.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qthread.h>
#include <QtQml/qqmlcomponent.h>
#include <QtQml/qqmlengine.h>
#include <cstdio>
#include <memory>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto home = QDir::current().absoluteFilePath("contacts-test");
    if (!qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS") || QDir::home().canonicalPath() != home
            || QDir(QString::fromUtf8(qgetenv("XDG_DATA_HOME"))).canonicalPath() != home || argc != 2) return 1;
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
    QElapsedTimer timer;
    timer.start();
    const bool write = QByteArray(argv[1]) == "write";
    bool requested = false;
    while (timer.elapsed() < 7000) {
        QCoreApplication::processEvents();
        if (people->property("rejected").toBool()) return 3;
        if (people->property("populated").toBool()) {
            if (write && !requested) {
                if (people->property("count").toInt() || !QMetaObject::invokeMethod(people.get(), "createEntry")) return 4;
                requested = true;
            }
            QVariant matches;
            if ((!write || people->property("written").toBool()) && QMetaObject::invokeMethod(people.get(), "matches", Q_RETURN_ARG(QVariant, matches))
                    && matches.toBool()) {
                puts(write ? "SFOS_CONTACT_WRITTEN" : "SFOS_CONTACT_READ");
                return 0;
            }
        }
        QThread::msleep(25);
    }
    fprintf(stderr, "Contacts check failed: write=%d requested=%d completed=%d count=%d\n", write, requested,
            people->property("written").toBool(), people->property("count").toInt());
    return 5;
}
