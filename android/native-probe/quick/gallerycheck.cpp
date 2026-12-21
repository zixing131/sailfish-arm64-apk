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

int checkAlbum(QQmlEngine &engine, const QString &root, qint64 videoMs) {
    QQmlComponent probe(&engine);
    QByteArray source = R"qml(
        import QtQuick 2.0
        import QtDocGallery 5.0
        DocumentGalleryModel {
            rootType: DocumentGallery.Image
            properties: ["url", "mimeType", "title", "orientation", "dateTaken", "width", "height"]
            sortProperties: ["-dateTaken"]
            autoUpdate: true
        }
    )qml";
    if (videoMs) {
        source.replace("DocumentGallery.Image", "DocumentGallery.Video");
        source.replace("\"dateTaken\"", "\"duration\", \"lastModified\"");
        source.replace("-dateTaken", "-lastModified");
    }
    probe.setData(source, QUrl());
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
    const auto directory = root + (videoMs ? "/Videos/Camera" : "/Pictures/Camera");
    const QFileInfo info(file);
    if (info.isSymLink() || info.canonicalPath() != directory || get("title").toString() != info.completeBaseName()) return 5;
    const auto poster = info.fileName() + ".jpg";
    if (videoMs) {
        if (get("mimeType").toString() != "video/mp4" || get("duration").toLongLong() != videoMs / 1000
                || get("height").toInt() < 640 || get("width").toInt() * 16 != get("height").toInt() * 9
                || !get("lastModified").isValid()) {
            fprintf(stderr, "video size=%dx%d seconds=%lld modified=%d\n", get("width").toInt(), get("height").toInt(),
                    get("duration").toLongLong(), get("lastModified").isValid());
            return 9;
        }
        QImage decoded(poster);
        const auto center = decoded.isNull() ? 0u : decoded.pixel(decoded.width() / 2, decoded.height() / 2);
        if (decoded.isNull() || decoded.width() >= decoded.height() || decoded.height() > 480 || qRed(center) < 200) {
            fprintf(stderr, "poster size=%dx%d center=%08x\n", decoded.width(), decoded.height(), center);
            return 10;
        }
    } else {
        if (get("mimeType").toString() != "image/jpeg" || get("width").toInt() != 8 || get("height").toInt() != 6) return 6;
        QImage decoded(file);
        if (decoded.size() != QSize(8, 6) || qGreen(decoded.pixel(0, 0)) < 245) return 6;
    }
    // Only the private generated test fixture is moved, never a file from the user's HOME.
    if (!QFile::rename(file, file + ".tmp") || !wait(0) || (videoMs && QFile::exists(poster))) return 7;
    if (!QFile::rename(file + ".tmp", file) || !wait(1) || (videoMs && !QFile::exists(poster))) return 8;
    puts(videoMs ? "SFOS_VIDEO_GALLERY=verified" : "SFOS_GALLERY=verified");
    return 0;
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto root = QDir::current().absoluteFilePath("gallery-test");
    if (QDir::home().canonicalPath() != root || !qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS")) return 1;
    PictureIndex index;
    if (!index.start()) return 2;
    QQmlEngine engine;
    if (int result = checkAlbum(engine, root, 0)) return result;
    qint64 duration = app.arguments().value(1).toLongLong();
    if (duration > 0) return checkAlbum(engine, root, duration);
    return 0;
}
