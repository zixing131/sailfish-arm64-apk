#include <QtCore/qcoreapplication.h>
#include <QtCore/qdatetime.h>
#include <QtCore/qdatastream.h>
#include <QtCore/qdir.h>
#include <QtCore/qmap.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qset.h>
#include <QtCore/qurl.h>
#include <QtGui/qimagereader.h>
#include <QtNetwork/qlocalsocket.h>
#include <tinysparql.h>
#include <cstdio>

namespace {
constexpr auto service = "org.freedesktop.Tracker3.Miner.Files";

bool failed(const char *step, GError *error) {
    fprintf(stderr, "SFOS_PICTURES_ERROR=%s code=%d\n", step, error ? error->code : -1);
    if (error && qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS")) fprintf(stderr, "%s\n", error->message);
    g_clear_error(&error);
    return false;
}

struct Album {
    TrackerSparqlConnection *db;
    QDir folder;
    QString tag;
    bool video;
    QMap<QString, QPair<qint64, qint64>> indexed;
    guint pending = 0;

    QByteArray itemUrn(const QString &name) const {
        return QByteArray("urn:sfos:media:") + tag.toUtf8() + ":" + name.toUtf8().toPercentEncoding();
    }

    bool add(const QFileInfo &entry) {
        QSize size;
        const char *orientation = "nfo:orientation-top";
        const char *mime = video ? "video/mp4" : "image/jpeg";
        qint64 duration = 0;
        if (video) {
            QLocalSocket socket;
            socket.connectToServer(QDir::current().absoluteFilePath("video"));
            const auto request = QByteArray(1, 'I') + entry.fileName().toLatin1();
            if (!socket.waitForConnected(1000) || socket.write(request) != request.size() || !socket.flush()) return false;
            while (socket.bytesAvailable() < 20) if (!socket.waitForReadyRead(4000)) return false;
            qint32 width, height, rotation;
            QDataStream data(&socket);
            data >> width >> height >> rotation >> duration;
            if (data.status() != QDataStream::Ok || width < 640 || width > 1280 || height < 1 || height > 720
                    || width * 9 != height * 16 || duration <= 0 || duration > 2147483647000LL
                    || rotation < 0 || rotation >= 360 || rotation % 90) return false;
            size = QSize(width, height);
            // Tracker restricts nfo:orientation to images; Android has already rotated the poster.
            if (rotation == 90 || rotation == 270) size.transpose();
        } else {
            QImageReader reader(entry.filePath());
            size = reader.size();
            if (!reader.canRead() || size.isEmpty() || qint64(size.width()) * size.height() > 100000000LL) return false;
            const QByteArray fmt = reader.format().toLower();
            if (fmt == "png") mime = "image/png";
            else if (fmt == "webp") mime = "image/webp";
            else if (fmt == "gif") mime = "image/gif";
            else mime = "image/jpeg";
            switch (reader.transformation()) {
            case QImageIOHandler::TransformationRotate90: orientation = "nfo:orientation-right"; break;
            case QImageIOHandler::TransformationRotate180: orientation = "nfo:orientation-bottom"; break;
            case QImageIOHandler::TransformationRotate270: orientation = "nfo:orientation-left"; break;
            default: break;
            }
        }
        const auto url = QUrl::fromLocalFile(entry.absoluteFilePath()).toEncoded();
        auto *source = tracker_resource_new("urn:sfos:camera");
        tracker_resource_set_uri(source, "rdf:type", "tracker:IndexedFolder");
        tracker_resource_set_boolean(source, "tracker:available", TRUE);
        auto *file = tracker_resource_new(url.constData());
        tracker_resource_set_uri(file, "rdf:type", "nfo:FileDataObject");
        tracker_resource_set_take_relation(file, "nie:dataSource", source);
        tracker_resource_set_string(file, "nie:url", url.constData());
        tracker_resource_set_string(file, "nfo:fileName", qPrintable(entry.fileName()));
        tracker_resource_set_int64(file, "nfo:fileSize", entry.size());
        auto *stamp = g_date_time_new_from_unix_utc(entry.lastModified().toMSecsSinceEpoch() / 1000);
        tracker_resource_set_datetime(file, "nfo:fileLastModified", stamp);
        const QByteArray urn = itemUrn(entry.fileName());
        auto *item = tracker_resource_new(urn.constData());
        tracker_resource_set_uri(item, "rdf:type", video ? "nmm:Video" : "nmm:Photo");
        tracker_resource_set_take_relation(item, "nie:isStoredAs", file);
        tracker_resource_set_string(item, "nie:title", qPrintable(entry.completeBaseName()));
        tracker_resource_set_string(item, "nie:mimeType", mime);
        tracker_resource_set_datetime(item, "nie:contentCreated", stamp);
        if (!video) tracker_resource_set_uri(item, "nfo:orientation", orientation);
        tracker_resource_set_int(item, "nfo:width", size.width());
        tracker_resource_set_int(item, "nfo:height", size.height());
        if (video) tracker_resource_set_int64(item, "nfo:duration", qMax<qint64>(1, duration / 1000));
        g_date_time_unref(stamp);
        GError *error = nullptr;
        const char *graph = video ? TRACKER_PREFIX_TRACKER "Video" : TRACKER_PREFIX_TRACKER "Pictures";
        const auto ok = tracker_sparql_connection_update_resource(db, graph, item, nullptr, &error);
        g_object_unref(item);
        return ok || failed("insert", error);
    }

    void refresh() {
        static const QRegularExpression allowedVideo("\\A[0-9]{8}_[0-9]{6}_[0-9]{3}\\.mp4\\z");
        const QStringList filters = video
            ? QStringList{"*.mp4"}
            : QStringList{"*.jpg", "*.jpeg", "*.JPG", "*.JPEG", "*.png", "*.PNG"};
        auto removed = indexed.keys().toSet();
        folder.refresh();
        for (const auto &entry : folder.entryInfoList(filters, QDir::Files | QDir::Readable | QDir::NoSymLinks)) {
            const auto name = entry.fileName();
            if (name.startsWith('.') || entry.size() <= 0 || entry.canonicalPath() != folder.absolutePath()) continue;
            if (video && !allowedVideo.match(name).hasMatch()) continue;
            const auto version = qMakePair(entry.size(), entry.lastModified().toMSecsSinceEpoch());
            if (indexed.value(name) != version) {
                if (!add(entry)) continue;
                indexed.insert(name, version);
            }
            removed.remove(name);
        }
        for (const auto &name : removed) {
            GError *error = nullptr;
            const QByteArray urn = itemUrn(name);
            const auto uri = QUrl::fromLocalFile(folder.absoluteFilePath(name)).toEncoded();
            const auto query = QString("DELETE WHERE { GRAPH tracker:%1 { <%2> ?p ?o } };"
                                       "DELETE WHERE { GRAPH tracker:%1 { <%3> ?p ?o } }")
                               .arg(video ? "Video" : "Pictures", QString::fromLatin1(urn), QString::fromLatin1(uri));
            tracker_sparql_connection_update(db, qPrintable(query), nullptr, &error);
            if (error) failed("remove", error);
            else {
                indexed.remove(name);
                if (video) QFile::remove(name + ".jpg");
            }
        }
    }
};

void changed(GFileMonitor *, GFile *, GFile *, GFileMonitorEvent, gpointer data) {
    auto *album = static_cast<Album *>(data);
    if (album->pending) return;
    album->pending = g_timeout_add(100, [](gpointer data) -> gboolean {
        auto *album = static_cast<Album *>(data);
        album->pending = 0;
        album->refresh();
        return G_SOURCE_REMOVE;
    }, data);
}

struct DocumentFolder {
    TrackerSparqlConnection *db;
    QDir folder;
    QString tag;
    QMap<QString, QPair<qint64, qint64>> indexed;
    guint pending = 0;

    static const char *mimeForExt(const QString &ext, bool &isText) {
        isText = false;
        if (ext == "pdf") return "application/pdf";
        if (ext == "doc") return "application/msword";
        if (ext == "docx") return "application/vnd.openxmlformats-officedocument.wordprocessingml.document";
        if (ext == "odt") return "application/vnd.oasis.opendocument.text";
        if (ext == "rtf") return "application/rtf";
        if (ext == "xls") return "application/vnd.ms-excel";
        if (ext == "xlsx") return "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";
        if (ext == "ods") return "application/vnd.oasis.opendocument.spreadsheet";
        if (ext == "ppt") return "application/vnd.ms-powerpoint";
        if (ext == "pptx") return "application/vnd.openxmlformats-officedocument.presentationml.presentation";
        if (ext == "odp") return "application/vnd.oasis.opendocument.presentation";
        if (ext == "txt") { isText = true; return "text/plain"; }
        return nullptr;
    }

    bool add(const QFileInfo &entry, const char *mime, bool isText) {
        const auto url = QUrl::fromLocalFile(entry.absoluteFilePath()).toEncoded();
        auto *source = tracker_resource_new("urn:sfos:documents");
        tracker_resource_set_uri(source, "rdf:type", "tracker:IndexedFolder");
        tracker_resource_set_boolean(source, "tracker:available", TRUE);
        auto *file = tracker_resource_new(url.constData());
        tracker_resource_set_uri(file, "rdf:type", "nfo:FileDataObject");
        tracker_resource_set_take_relation(file, "nie:dataSource", source);
        tracker_resource_set_string(file, "nie:url", url.constData());
        tracker_resource_set_string(file, "nfo:fileName", qPrintable(entry.fileName()));
        tracker_resource_set_int64(file, "nfo:fileSize", entry.size());
        auto *stamp = g_date_time_new_from_unix_utc(entry.lastModified().toMSecsSinceEpoch() / 1000);
        tracker_resource_set_datetime(file, "nfo:fileLastModified", stamp);
        const QByteArray urn = QByteArray("urn:sfos:doc:") + tag.toUtf8() + ":" + entry.fileName().toUtf8().toPercentEncoding();
        auto *item = tracker_resource_new(urn.constData());
        tracker_resource_set_uri(item, "rdf:type", isText ? "nfo:PlainTextDocument" : "nfo:PaginatedTextDocument");
        tracker_resource_set_take_relation(item, "nie:isStoredAs", file);
        tracker_resource_set_string(item, "nie:title", qPrintable(entry.completeBaseName()));
        tracker_resource_set_string(item, "nie:mimeType", mime);
        tracker_resource_set_datetime(item, "nie:contentCreated", stamp);
        g_date_time_unref(stamp);
        GError *error = nullptr;
        const auto ok = tracker_sparql_connection_update_resource(db, TRACKER_PREFIX_TRACKER "Documents", item, nullptr, &error);
        g_object_unref(item);
        return ok || failed("doc-insert", error);
    }

    void refresh() {
        auto removed = indexed.keys().toSet();
        folder.refresh();
        for (const auto &entry : folder.entryInfoList(QDir::Files | QDir::Readable | QDir::NoSymLinks)) {
            const QString name = entry.fileName();
            if (name.startsWith('.')) continue;
            bool isText = false;
            const char *mime = mimeForExt(entry.suffix().toLower(), isText);
            if (!mime) continue;
            const auto version = qMakePair(entry.size(), entry.lastModified().toMSecsSinceEpoch());
            if (indexed.value(name) != version) {
                if (!add(entry, mime, isText)) continue;
                indexed.insert(name, version);
            }
            removed.remove(name);
        }
        for (const auto &name : removed) {
            GError *error = nullptr;
            const QByteArray urn = QByteArray("urn:sfos:doc:") + tag.toUtf8() + ":" + name.toUtf8().toPercentEncoding();
            const auto uri = QUrl::fromLocalFile(folder.absoluteFilePath(name)).toEncoded();
            const auto query = QString("DELETE WHERE { GRAPH tracker:Documents { <%1> ?p ?o } };"
                                       "DELETE WHERE { GRAPH tracker:Documents { <%2> ?p ?o } }")
                               .arg(QString::fromLatin1(urn), QString::fromLatin1(uri));
            tracker_sparql_connection_update(db, qPrintable(query), nullptr, &error);
            if (error) failed("doc-remove", error);
            else indexed.remove(name);
        }
    }
};

void docsChanged(GFileMonitor *, GFile *, GFile *, GFileMonitorEvent, gpointer data) {
    auto *docs = static_cast<DocumentFolder *>(data);
    if (docs->pending) return;
    docs->pending = g_timeout_add(150, [](gpointer data) -> gboolean {
        auto *docs = static_cast<DocumentFolder *>(data);
        docs->pending = 0;
        docs->refresh();
        return G_SOURCE_REMOVE;
    }, data);
}
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto home = QDir::home().canonicalPath();
    if (home.isEmpty()) return 1;
    GError *error = nullptr;
    auto *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (!bus) { failed("bus", error); return 3; }
    auto *ontology = tracker_sparql_get_ontology_nepomuk();
    auto *db = tracker_sparql_connection_new(TRACKER_SPARQL_CONNECTION_FLAGS_NONE, nullptr, ontology, nullptr, &error);
    g_object_unref(ontology);
    if (!db) { failed("database", error); return 4; }
    auto *endpoint = tracker_endpoint_dbus_new(db, bus, nullptr, nullptr, &error);
    if (!endpoint) { failed("endpoint", error); return 5; }
    const char *services[] = {nullptr};
    tracker_endpoint_set_readonly(TRACKER_ENDPOINT(endpoint), TRUE);
    tracker_endpoint_set_allowed_services(TRACKER_ENDPOINT(endpoint), services);
    tracker_sparql_connection_update(db, "CREATE SILENT GRAPH tracker:Documents", nullptr, &error);
    if (error) g_clear_error(&error);
    Album photos{db, QDir(home + "/Pictures/Camera"), "cam", false, {}};
    Album rootPhotos{db, QDir(home + "/Pictures"), "pic", false, {}};
    Album screenshots{db, QDir(home + "/Pictures/Screenshots"), "scr", false, {}};
    Album videos{db, QDir(home + "/Videos/Camera"), "vid", true, {}};
    DocumentFolder docHome{db, QDir(home + "/Documents"), "docs", {}};
    DocumentFolder docDownloads{db, QDir(home + "/Downloads"), "dl", {}};
    DocumentFolder docQuickShare{db, QDir(home + "/Downloads/QuickShare"), "qs", {}};
    for (auto *album : {&photos, &rootPhotos, &screenshots, &videos}) {
        const auto path = album->folder.absolutePath();
        if (!QDir().mkpath(path) || album->folder.canonicalPath() != path) {
            if (album == &photos || album == &videos) return 2;
            continue;
        }
        auto *dir = g_file_new_for_path(qPrintable(path));
        auto *monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE, nullptr, &error);
        g_object_unref(dir);
        if (!monitor) {
            if (album == &photos || album == &videos) { failed("watch", error); return 6; }
            if (error) g_clear_error(&error);
        } else {
            g_signal_connect(monitor, "changed", G_CALLBACK(changed), album);
        }
        // Index existing photos synchronously so Gallery sees every capture immediately on open.
        album->refresh();
    }
    for (auto *docs : {&docHome, &docDownloads, &docQuickShare}) {
        const auto path = docs->folder.absolutePath();
        if (!QDir().mkpath(path)) continue;
        auto *dir = g_file_new_for_path(qPrintable(path));
        auto *monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE, nullptr, &error);
        g_object_unref(dir);
        if (monitor) {
            g_signal_connect(monitor, "changed", G_CALLBACK(docsChanged), docs);
        } else if (error) {
            g_clear_error(&error);
        }
        docs->refresh();
    }
    auto *loop = g_main_loop_new(nullptr, FALSE);
    g_bus_own_name_on_connection(bus, service, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
        [](GDBusConnection *, const gchar *, gpointer) {
            fprintf(stderr, "SFOS_PICTURES=ready\n");
            puts("ready"); fflush(stdout);
        }, [](GDBusConnection *, const gchar *, gpointer data) { g_main_loop_quit(static_cast<GMainLoop *>(data)); }, loop, nullptr);
    g_main_loop_run(loop);
    return 0;
}
