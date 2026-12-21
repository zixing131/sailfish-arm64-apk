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
    bool video;
    QMap<QString, QPair<qint64, qint64>> indexed;
    guint pending = 0;

    bool add(const QFileInfo &entry) {
        QSize size;
        const char *orientation = "nfo:orientation-top";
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
            QImageReader reader(entry.filePath(), "jpeg");
            size = reader.size();
            if (!reader.canRead() || size.isEmpty() || qint64(size.width()) * size.height() > 13000000) return false;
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
        auto *item = tracker_resource_new(qPrintable("urn:sfos:media:" + entry.fileName()));
        tracker_resource_set_uri(item, "rdf:type", video ? "nmm:Video" : "nmm:Photo");
        tracker_resource_set_take_relation(item, "nie:isStoredAs", file);
        tracker_resource_set_string(item, "nie:title", qPrintable(entry.completeBaseName()));
        tracker_resource_set_string(item, "nie:mimeType", video ? "video/mp4" : "image/jpeg");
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
        // Only the host's final camera names are eligible, never temporary files, symlinks or Android media.
        static const QRegularExpression allowed("\\A[0-9]{8}_[0-9]{6}_[0-9]{3}\\.(jpg|mp4)\\z");
        auto removed = indexed.keys().toSet();
        folder.refresh();
        for (const auto &entry : folder.entryInfoList({video ? "*.mp4" : "*.jpg"}, QDir::Files | QDir::Readable | QDir::NoSymLinks)) {
            const auto name = entry.fileName();
            if (!allowed.match(name).hasMatch() || entry.canonicalPath() != folder.absolutePath()) continue;
            const auto version = qMakePair(entry.size(), entry.lastModified().toMSecsSinceEpoch());
            if (indexed.value(name) != version) {
                if (!add(entry)) continue;
                indexed.insert(name, version);
            }
            removed.remove(name);
        }
        for (const auto &name : removed) {
            GError *error = nullptr;
            const auto uri = QUrl::fromLocalFile(folder.absoluteFilePath(name)).toEncoded();
            const auto query = QString("DELETE WHERE { GRAPH tracker:%1 { <urn:sfos:media:%2> ?p ?o } };"
                                       "DELETE WHERE { GRAPH tracker:%1 { <%3> ?p ?o } }")
                               .arg(video ? "Video" : "Pictures", name, QString::fromLatin1(uri));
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
    Album photos{db, QDir(home + "/Pictures/Camera"), false, {}};
    Album videos{db, QDir(home + "/Videos/Camera"), true, {}};
    for (auto *album : {&photos, &videos}) {
        const auto path = album->folder.absolutePath();
        if (!QDir().mkpath(path) || album->folder.canonicalPath() != path) return 2;
        auto *dir = g_file_new_for_path(qPrintable(path));
        auto *monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE, nullptr, &error);
        g_object_unref(dir);
        if (!monitor) { failed("watch", error); return 6; }
        g_signal_connect(monitor, "changed", G_CALLBACK(changed), album);
        // Don't delay service registration while scanning an existing album.
        g_idle_add([](gpointer data) -> gboolean {
            static_cast<Album *>(data)->refresh();
            return G_SOURCE_REMOVE;
        }, album);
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
