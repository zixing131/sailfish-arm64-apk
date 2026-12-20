#include <QtCore/qcoreapplication.h>
#include <QtCore/qdatetime.h>
#include <QtCore/qdir.h>
#include <QtCore/qmap.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qset.h>
#include <QtCore/qurl.h>
#include <QtGui/qimagereader.h>
#include <tinysparql.h>
#include <cstdio>

namespace {
constexpr auto graph = TRACKER_PREFIX_TRACKER "Pictures";
constexpr auto service = "org.freedesktop.Tracker3.Miner.Files";

bool failed(const char *step, GError *error) {
    fprintf(stderr, "SFOS_PICTURES_ERROR=%s code=%d\n", step, error ? error->code : -1);
    if (error && qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS")) fprintf(stderr, "%s\n", error->message);
    g_clear_error(&error);
    return false;
}

struct Pictures {
    TrackerSparqlConnection *db = nullptr;
    QDir folder;
    QMap<QString, QPair<qint64, qint64>> indexed;
    guint pending = 0;

    bool add(const QFileInfo &entry) {
        QImageReader reader(entry.filePath(), "jpeg");
        const QSize size = reader.size();
        if (!reader.canRead() || size.isEmpty() || qint64(size.width()) * size.height() > 13000000) return false;
        const char *orientation = "nfo:orientation-top";
        switch (reader.transformation()) {
        case QImageIOHandler::TransformationRotate90: orientation = "nfo:orientation-right"; break;
        case QImageIOHandler::TransformationRotate180: orientation = "nfo:orientation-bottom"; break;
        case QImageIOHandler::TransformationRotate270: orientation = "nfo:orientation-left"; break;
        default: break;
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
        auto *photo = tracker_resource_new(qPrintable("urn:sfos:photo:" + entry.fileName()));
        tracker_resource_set_uri(photo, "rdf:type", "nmm:Photo");
        tracker_resource_set_take_relation(photo, "nie:isStoredAs", file);
        tracker_resource_set_string(photo, "nie:title", qPrintable(entry.completeBaseName()));
        tracker_resource_set_string(photo, "nie:mimeType", "image/jpeg");
        tracker_resource_set_datetime(photo, "nie:contentCreated", stamp);
        tracker_resource_set_uri(photo, "nfo:orientation", orientation);
        tracker_resource_set_int(photo, "nfo:width", size.width());
        tracker_resource_set_int(photo, "nfo:height", size.height());
        g_date_time_unref(stamp);
        GError *error = nullptr;
        const auto ok = tracker_sparql_connection_update_resource(db, graph, photo, nullptr, &error);
        g_object_unref(photo);
        return ok || failed("insert", error);
    }

    void refresh() {
        // Only HostCamera's final JPEG names are eligible, never temporary files, symlinks or Android media.
        static const QRegularExpression allowed("\\A[0-9]{8}_[0-9]{6}_[0-9]{3}\\.jpg\\z");
        auto removed = indexed.keys().toSet();
        folder.refresh();
        for (const auto &entry : folder.entryInfoList({"*.jpg"}, QDir::Files | QDir::Readable | QDir::NoSymLinks)) {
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
            const auto query = QString("DELETE WHERE { GRAPH tracker:Pictures { <urn:sfos:photo:%1> ?p ?o } };"
                                       "DELETE WHERE { GRAPH tracker:Pictures { <%2> ?p ?o } }").arg(name, QString::fromLatin1(uri));
            tracker_sparql_connection_update(db, qPrintable(query), nullptr, &error);
            if (error) failed("remove", error);
            else indexed.remove(name);
        }
    }
};

void changed(GFileMonitor *, GFile *, GFile *, GFileMonitorEvent, gpointer data) {
    auto *pictures = static_cast<Pictures *>(data);
    if (pictures->pending) return;
    pictures->pending = g_timeout_add(100, [](gpointer data) -> gboolean {
        auto *pictures = static_cast<Pictures *>(data);
        pictures->pending = 0;
        pictures->refresh();
        return G_SOURCE_REMOVE;
    }, data);
}
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto home = QDir::home().canonicalPath();
    if (home.isEmpty() || !QDir(home).mkpath("Pictures/Camera")) return 1;
    Pictures pictures;
    pictures.folder = QDir(home + "/Pictures/Camera");
    if (pictures.folder.canonicalPath() != pictures.folder.absolutePath()) return 2;
    GError *error = nullptr;
    auto *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (!bus) { failed("bus", error); return 3; }
    auto *ontology = tracker_sparql_get_ontology_nepomuk();
    pictures.db = tracker_sparql_connection_new(TRACKER_SPARQL_CONNECTION_FLAGS_NONE, nullptr, ontology, nullptr, &error);
    g_object_unref(ontology);
    if (!pictures.db) { failed("database", error); return 4; }
    auto *endpoint = tracker_endpoint_dbus_new(pictures.db, bus, nullptr, nullptr, &error);
    if (!endpoint) { failed("endpoint", error); return 5; }
    const char *services[] = {nullptr};
    tracker_endpoint_set_readonly(TRACKER_ENDPOINT(endpoint), TRUE);
    tracker_endpoint_set_allowed_services(TRACKER_ENDPOINT(endpoint), services);
    auto *dir = g_file_new_for_path(qPrintable(pictures.folder.absolutePath()));
    auto *monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE, nullptr, &error);
    g_object_unref(dir);
    if (!monitor) { failed("watch", error); return 6; }
    g_signal_connect(monitor, "changed", G_CALLBACK(changed), &pictures);
    auto *loop = g_main_loop_new(nullptr, FALSE);
    g_bus_own_name_on_connection(bus, service, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
        [](GDBusConnection *, const gchar *, gpointer) {
            fprintf(stderr, "SFOS_PICTURES=ready\n");
            puts("ready"); fflush(stdout);
        }, [](GDBusConnection *, const gchar *, gpointer data) { g_main_loop_quit(static_cast<GMainLoop *>(data)); }, loop, nullptr);
    // Don't delay service registration while scanning an existing album.
    g_idle_add([](gpointer data) -> gboolean {
        static_cast<Pictures *>(data)->refresh();
        return G_SOURCE_REMOVE;
    }, &pictures);
    g_main_loop_run(loop);
    return 0;
}
