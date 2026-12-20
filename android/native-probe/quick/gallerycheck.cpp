#include "pictures.h"
#include <QtCore/qabstractitemmodel.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qthread.h>
#include <QtGui/qimage.h>
#include <QtQml/qqmlcomponent.h>
#include <QtQml/qqmlengine.h>
#include <cstdio>
#include <memory>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto root = QDir::current().absoluteFilePath("gallery-test");
    if (QDir::home().canonicalPath() != root || !qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS")) return 1;
    PictureIndex index;
    if (!index.start()) return 2;
    QQmlEngine engine;
    QQmlComponent probe(&engine);
    probe.setData(R"qml(
        import QtQuick 2.0
        import QtDocGallery 5.0
        DocumentGalleryModel {
            rootType: DocumentGallery.Image
            properties: ["url", "mimeType", "title", "orientation", "dateTaken", "width", "height"]
            sortProperties: ["-dateTaken"]
            autoUpdate: true
        }
    )qml", QUrl());
    std::unique_ptr<QObject> object(probe.create());
    auto *model = qobject_cast<QAbstractItemModel *>(object.get());
    if (!model) { fprintf(stderr, "%s\n", qPrintable(probe.errorString())); return 3; }
    auto wait = [model](int count) {
        QElapsedTimer t;
        t.start();
        while (model->rowCount() != count && t.elapsed() < 4000) {
            QCoreApplication::processEvents();
            QThread::msleep(20);
        }
        fprintf(stderr, "gallery rows=%d status=%d\n", model->rowCount(), model->property("status").toInt());
        return model->rowCount() == count;
    };
    if (!wait(1)) return 4;
    const auto roles = model->roleNames();
    auto get = [model, &roles](QByteArray role) { return model->data(model->index(0, 0), roles.key(role, -1)); };
    const auto file = get("url").toUrl().toLocalFile();
    const auto directory = root + "/Pictures/Camera";
    if (QFileInfo(file).canonicalPath() != directory || get("mimeType").toString() != "image/jpeg"
            || get("width").toInt() != 8 || get("height").toInt() != 6 || get("title").toString().isEmpty()) return 5;
    QImage decoded(file);
    if (decoded.size() != QSize(8, 6) || qGreen(decoded.pixel(0, 0)) < 245) return 6;
    // Only the private generated test fixture is moved, never a file from the user's HOME.
    if (!QFile::rename(file, file + ".tmp") || !wait(0)) return 7;
    if (!QFile::rename(file + ".tmp", file) || !wait(1)) return 8;
    puts("SFOS_GALLERY=verified");
    return 0;
}
