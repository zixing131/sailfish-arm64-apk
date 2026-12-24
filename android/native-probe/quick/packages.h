#pragma once
#include "network.h"
#include "wayland.h"
#include <QtCore/qdatetime.h>
#include <QtCore/qdir.h>
#include <QtCore/qdiriterator.h>
#include <QtCore/qfile.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qprocess.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qset.h>
#include <QtCore/qstandardpaths.h>
#include <QtCore/qtimer.h>
#include <QtCore/qurl.h>
#include <QtCore/qxmlstream.h>
#include <QtDBus/qdbusconnection.h>
#include <QtDBus/qdbusmessage.h>
#include <QtDBus/qdbuspendingcall.h>
#include <QtDBus/qdbusvirtualobject.h>
#include <QtNetwork/qnetworkaccessmanager.h>
#include <QtNetwork/qnetworkreply.h>
#include <QtNetwork/qnetworkrequest.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <spawn.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char **environ;

// Minimal org.nemo.ssu D-Bus service for community stores (Sailfish Club, Chum, Storeman).
class SsuRepoManager final : public QDBusVirtualObject {
    const QString service = "org.nemo.ssu", path = "/org/nemo/ssu";

    static bool validRepo(const QString &s) {
        static const QRegularExpression re("\\A[A-Za-z0-9_+.-]{1,128}\\z");
        return !s.isEmpty() && !s.startsWith('.') && re.match(s).hasMatch();
    }

    QString persistFile() const {
        const QString dir = QDir::homePath() + "/.local/share/sailfish-native";
        QDir().mkpath(dir);
        return dir + "/custom-repos.tsv";
    }

    void writeRepoFile(const QString &name, const QString &url, bool enabled = true) {
        QDir().mkpath("etc/zypp/repos.d");
        QFile f("etc/zypp/repos.d/" + name + ".repo");
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            const QByteArray body = "[" + name.toUtf8() + "]\nname=" + name.toUtf8()
                + "\nenabled=" + (enabled ? "1" : "0") + "\nautorefresh=0\nbaseurl="
                + url.toUtf8() + "\ntype=rpm-md\n";
            f.write(body);
        }
        // Also mirror into etc/ssu/ssu.ini [repository-urls] so apps inspecting ssu.ini see it.
        QFile ini("etc/ssu/ssu.ini");
        QString content;
        if (ini.open(QIODevice::ReadOnly)) {
            content = QString::fromUtf8(ini.readAll());
            ini.close();
        }
        const QString entry = name + "=" + url;
        if (!content.contains(name + "=")) {
            if (!content.contains("[repository-urls]")) {
                if (!content.isEmpty() && !content.endsWith('\n')) content += '\n';
                content += "[repository-urls]\n";
            }
            const int idx = content.indexOf("[repository-urls]");
            const int nl = content.indexOf('\n', idx);
            if (nl >= 0) content.insert(nl + 1, entry + "\n");
            else content += "\n" + entry + "\n";
            if (ini.open(QIODevice::WriteOnly | QIODevice::Truncate)) ini.write(content.toUtf8());
        }
    }

    void saveRepos(const QMap<QString, QString> &repos) {
        QFile f(persistFile());
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return;
        for (auto it = repos.cbegin(); it != repos.cend(); ++it)
            f.write((it.key() + "\t" + it.value() + "\n").toUtf8());
    }

    QMap<QString, QString> loadRepos() {
        QMap<QString, QString> repos;
        QFile f(persistFile());
        if (!f.open(QIODevice::ReadOnly)) return repos;
        while (!f.atEnd()) {
            const auto cols = QString::fromUtf8(f.readLine()).trimmed().split('\t');
            if (cols.size() >= 2 && validRepo(cols[0])) repos[cols[0]] = cols[1];
        }
        return repos;
    }

public:
    std::function<void()> onReposChanged;
    explicit SsuRepoManager(QObject *parent) : QDBusVirtualObject(parent) {}

    bool start(QDBusConnection bus) {
        QDir().mkpath("etc/zypp/repos.d");
        const auto saved = loadRepos();
        for (auto it = saved.cbegin(); it != saved.cend(); ++it)
            writeRepoFile(it.key(), it.value(), true);
        return bus.registerVirtualObject(path, this, QDBusConnection::SubPath) && bus.registerService(service);
    }

    QString introspect(const QString &) const override { return {}; }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &bus) override {
        const auto member = msg.member();
        if (member == "addRepo" && msg.signature() == "ss") {
            const QString repo = msg.arguments().at(0).toString().trimmed();
            const QString url = msg.arguments().at(1).toString().trimmed();
            if (!validRepo(repo) || (!url.startsWith("https://") && !url.startsWith("http://")))
                return bus.send(msg.createErrorReply(QDBusError::InvalidArgs, "Invalid repo name or URL"));
            auto repos = loadRepos();
            repos[repo] = url;
            saveRepos(repos);
            writeRepoFile(repo, url, true);
            if (onReposChanged) onReposChanged();
            fprintf(stderr, "SFOS_SSU_ADD_REPO=%s url=%s\n", qPrintable(repo), qPrintable(url));
            return bus.send(msg.createReply());
        }
        if (member == "modifyRepo" && msg.signature() == "is") {
            const int action = msg.arguments().at(0).toInt();
            const QString repo = msg.arguments().at(1).toString().trimmed();
            if (validRepo(repo)) {
                auto repos = loadRepos();
                if (action == 2) {
                    repos.remove(repo);
                    saveRepos(repos);
                    QFile::remove("etc/zypp/repos.d/" + repo + ".repo");
                } else if (repos.contains(repo)) {
                    writeRepoFile(repo, repos[repo], action != 1);
                }
                if (onReposChanged) onReposChanged();
            }
            return bus.send(msg.createReply());
        }
        if (member == "removeRepo" && msg.signature() == "s") {
            const QString repo = msg.arguments().at(0).toString().trimmed();
            if (validRepo(repo)) {
                auto repos = loadRepos();
                repos.remove(repo);
                saveRepos(repos);
                QFile::remove("etc/zypp/repos.d/" + repo + ".repo");
                if (onReposChanged) onReposChanged();
            }
            return bus.send(msg.createReply());
        }
        if (member == "updateRepos") return bus.send(msg.createReply());
        if (member == "listRepos") {
            const auto repos = loadRepos();
            return bus.send(msg.createReply(QStringList(repos.keys())));
        }
        if (member == "release") return bus.send(msg.createReply(QStringLiteral("5.2.0.22")));
        if (member == "deviceModel") {
            QFile hw("etc/hw-release");
            QString model = QStringLiteral("SailfishNative");
            if (hw.open(QIODevice::ReadOnly)) {
                while (!hw.atEnd()) {
                    const QString l = QString::fromUtf8(hw.readLine()).trimmed();
                    if (l.startsWith("PRETTY_NAME=")) {
                        model = l.mid(12).trimmed().remove('"');
                        break;
                    }
                }
            }
            return bus.send(msg.createReply(model));
        }
        return bus.send(msg.createReply());
    }
};

// PackageKit D-Bus backend: serves installed apps and downloads/installs Sailfish 5.2.0.22 packages on demand.
class InstalledApps final : public QDBusVirtualObject {
    const QString service = "org.freedesktop.PackageKit", transaction = service + ".Transaction";
    const QString root = "/org/freedesktop/PackageKit";
    const QString appsBase = "https://releases.jolla.com/jolla-apps/5.2.0.22/aarch64/";
    const QString jollaBase = "https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/";
    const QString storeBase = "https://store-repository.jolla.com/ginkgo/aarch64/";
    const QString storeQuery = "?version=5.2.0.22";

    struct RepoPkg {
        QString name, version, arch, repo, baseUrl, query, href, summary;
        QStringList requiresList, recommendsList, providesList;
        bool useStoreAuth = false;
    };

    QMap<QString, QString> packages, pkgToApp, owners;
    QMap<QString, QStringList> installedFiles;
    QMap<QString, RepoPkg> repoByName;
    QMap<QString, QStringList> provideToPkgs;
    QSet<QString> bundledPkgs, sharedPkgs, customReposLoaded;
    QNetworkAccessManager net{this};
    QDBusConnection busConn{QDBusConnection::sessionBus()};
    quint64 next = 0;
    bool netReady = false, appsLoaded = false, jollaLoaded = false, storeLoaded = false;
    QByteArray storeAuthHeader; // Kept in memory only; never written to disk or logs.

    static constexpr quint32 PK_INFO_INSTALLED = 1;
    static constexpr quint32 PK_INFO_AVAILABLE = 2;
    static constexpr quint32 PK_EXIT_SUCCESS = 1;
    static constexpr quint32 PK_EXIT_FAILED = 2;
    static constexpr quint32 PK_STATUS_DOWNLOAD = 8;
    static constexpr quint32 PK_STATUS_INSTALL = 9;
    static constexpr quint32 PK_ERR_INTERNAL = 2;
    static constexpr quint32 PK_ERR_PKG_NOT_FOUND = 8;
    static constexpr quint32 PK_ERR_NO_NETWORK = 4;

    bool ensureNet() {
        if (!netReady) netReady = configureNetwork();
        return netReady;
    }

    static bool validId(const QString &s) {
        static const QRegularExpression re("\\A[A-Za-z0-9_+.-]+\\z");
        return !s.isEmpty() && !s.startsWith('.') && re.match(s).hasMatch();
    }

    static quint32 readBe32(const QByteArray &b, int off) {
        return (quint32(uchar(b[off])) << 24) | (quint32(uchar(b[off + 1])) << 16)
             | (quint32(uchar(b[off + 2])) << 8) | quint32(uchar(b[off + 3]));
    }

    bool decompressToFile(const QString &compressor, const char *data, qint64 len, const QString &outPath) const {
        if (len <= 0) return false;
        if (compressor == "gzip" && len >= 5 && (memcmp(data, "<?xml", 5) == 0 || (len >= 9 && memcmp(data, "<metadata", 9) == 0))) {
            QFile outFile(outPath);
            if (!outFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            qint64 off = 0;
            while (off < len) {
                const qint64 w = outFile.write(data + off, len - off);
                if (w <= 0) return false;
                off += w;
            }
            return true;
        }
        static quint64 decSeq = 0;
        const auto dir = QDir::current();
        const QString inPath = cacheDir() + "/dec-" + QString::number(quint64(QDateTime::currentMSecsSinceEpoch()))
                             + "-" + QString::number(++decSeq) + ".in";
        QFile inFile(inPath);
        if (!inFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            QFile::remove(inPath);
            return false;
        }
        qint64 off = 0;
        while (off < len) {
            const qint64 w = inFile.write(data + off, len - off);
            if (w <= 0) { inFile.close(); QFile::remove(inPath); return false; }
            off += w;
        }
        inFile.close();
        QProcess p;
        p.setWorkingDirectory(dir.absolutePath());
        p.setStandardInputFile(inPath);
        p.setStandardOutputFile(outPath);
        p.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        p.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"),
                {"--inhibit-cache", dir.absoluteFilePath("rpmdec"), compressor});
        const bool ok = p.waitForStarted(5000)
                     && (p.state() == QProcess::NotRunning || p.waitForFinished(180000))
                     && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0
                     && QFileInfo(outPath).size() > 0;
        if (!ok) {
            fprintf(stderr, "SFOS_PK_DEC_ERR=comp=%s in=%lld exit=%d out=%lld\n",
                    qPrintable(compressor), (long long)len, p.exitCode(), (long long)QFileInfo(outPath).size());
            QFile::remove(outPath);
        }
        QFile::remove(inPath);
        return ok;
    }

    QByteArray decompress(const QString &compressor, const QByteArray &data) const {
        if (compressor == "gzip" && (data.startsWith("<?xml") || data.startsWith("<metadata")))
            return data;
        static quint64 memSeq = 0;
        const QString outPath = cacheDir() + "/dec-mem-" + QString::number(quint64(QDateTime::currentMSecsSinceEpoch()))
                              + "-" + QString::number(++memSeq) + ".out";
        QByteArray out;
        if (decompressToFile(compressor, data.constData(), data.size(), outPath)) {
            QFile outFile(outPath);
            if (outFile.open(QIODevice::ReadOnly)) out = outFile.readAll();
        }
        QFile::remove(outPath);
        return out;
    }

    void emitSignal(const QString &path, const QString &member, const QVariantList &args) {
        auto sig = QDBusMessage::createSignal(path, transaction, member);
        sig.setArguments(args);
        busConn.send(sig);
    }

    void finishTx(const QString &path, quint32 exitCode = PK_EXIT_SUCCESS) {
        owners.remove(path);
        emitSignal(path, "Finished", {exitCode, quint32(0)});
    }

    void failTx(const QString &path, quint32 errCode, const QString &msg) {
        fprintf(stderr, "SFOS_PK_ERR=%s\n", qPrintable(msg));
        emitSignal(path, "ErrorCode", {errCode, msg});
        finishTx(path, PK_EXIT_FAILED);
    }

    QString cacheDir() const {
        const QString base = QString::fromUtf8(qgetenv("XDG_CACHE_HOME"));
        const QString dir = (base.isEmpty() ? QDir::tempPath() : base) + "/store-pk";
        QDir().mkpath(dir);
        return dir;
    }

    static int rpmVerSegCmp(const QString &a, const QString &b) {
        int ia = 0, ib = 0;
        const int na = a.size(), nb = b.size();
        while (ia < na || ib < nb) {
            while (ia < na && !a[ia].isLetterOrNumber() && a[ia] != '~') ++ia;
            while (ib < nb && !b[ib].isLetterOrNumber() && b[ib] != '~') ++ib;
            if ((ia < na && a[ia] == '~') || (ib < nb && b[ib] == '~')) {
                if (ia >= na || a[ia] != '~') return 1;
                if (ib >= nb || b[ib] != '~') return -1;
                ++ia; ++ib; continue;
            }
            if (ia >= na || ib >= nb) break;
            const bool da = a[ia].isDigit(), db = b[ib].isDigit();
            if (da != db) return da ? 1 : -1;
            int sa = ia, sb = ib;
            if (da) {
                while (ia < na && a[ia].isDigit()) ++ia;
                while (ib < nb && b[ib].isDigit()) ++ib;
                while (sa < ia && a[sa] == '0') ++sa;
                while (sb < ib && b[sb] == '0') ++sb;
                if (ia - sa != ib - sb) return (ia - sa > ib - sb) ? 1 : -1;
                const int c = QStringRef(&a, sa, ia - sa).compare(QStringRef(&b, sb, ib - sb));
                if (c != 0) return c > 0 ? 1 : -1;
            } else {
                while (ia < na && a[ia].isLetter()) ++ia;
                while (ib < nb && b[ib].isLetter()) ++ib;
                const int c = QStringRef(&a, sa, ia - sa).compare(QStringRef(&b, sb, ib - sb));
                if (c != 0) return c > 0 ? 1 : -1;
            }
        }
        if (ia >= na && ib >= nb) return 0;
        return ia < na ? 1 : -1;
    }

    static int rpmVerCmp(const QString &a, const QString &b) {
        const int da = a.lastIndexOf('-'), db = b.lastIndexOf('-');
        const QString va = da > 0 ? a.left(da) : a, ra = da > 0 ? a.mid(da + 1) : QString();
        const QString vb = db > 0 ? b.left(db) : b, rb = db > 0 ? b.mid(db + 1) : QString();
        const int vc = rpmVerSegCmp(va, vb);
        return vc != 0 ? vc : rpmVerSegCmp(ra, rb);
    }

    void indexPkg(const RepoPkg &pkg) {
        // Prefer apps/store/custom repos over jolla base repo, aarch64 over noarch, and higher RPM version.
        if (repoByName.contains(pkg.name)) {
            const auto &cur = repoByName[pkg.name];
            if (cur.repo != "jolla" && pkg.repo == "jolla") return;
            if (cur.repo == pkg.repo || (cur.repo != "jolla" && pkg.repo != "jolla")) {
                if (cur.arch == "aarch64" && pkg.arch != "aarch64") return;
                if (cur.arch == pkg.arch && rpmVerCmp(pkg.version, cur.version) < 0) return;
            }
        }
        repoByName[pkg.name] = pkg;
        for (const auto &prov : pkg.providesList) {
            auto &list = provideToPkgs[prov];
            if (list.contains(pkg.name)) continue;
            if (pkg.repo != "jolla") {
                int pos = 0;
                while (pos < list.size() && repoByName.value(list[pos]).repo != "jolla") ++pos;
                list.insert(pos, pkg.name);
            } else {
                list.append(pkg.name);
            }
        }
    }

    QMap<QString, QString> listCustomRepos() const {
        QMap<QString, QString> repos;
        auto addRepo = [&](const QString &name, QString url) {
            if (!validId(name) || name == "apps" || name == "jolla" || name == "store") return;
            if (!url.startsWith("https://") && !url.startsWith("http://")) return;
            if (!url.endsWith('/')) url += '/';
            repos[name] = url;
        };
        QFile pf(QDir::homePath() + "/.local/share/sailfish-native/custom-repos.tsv");
        if (pf.open(QIODevice::ReadOnly)) {
            while (!pf.atEnd()) {
                const auto cols = QString::fromUtf8(pf.readLine()).trimmed().split('\t');
                if (cols.size() >= 2) addRepo(cols[0].trimmed(), cols[1].trimmed());
            }
        }
        for (const auto &fi : QDir("etc/zypp/repos.d").entryInfoList({"*.repo"}, QDir::Files | QDir::Readable)) {
            QFile rf(fi.absoluteFilePath());
            if (!rf.open(QIODevice::ReadOnly)) continue;
            QString rname = fi.completeBaseName(), rurl;
            bool enabled = true;
            while (!rf.atEnd()) {
                const QString ln = QString::fromUtf8(rf.readLine()).trimmed();
                if (ln.startsWith('[') && ln.endsWith(']') && ln.size() > 2) rname = ln.mid(1, ln.size() - 2).trimmed();
                else if (ln.startsWith("enabled=")) enabled = (ln.mid(8).trimmed() != "0");
                else if (ln.startsWith("baseurl=")) rurl = ln.mid(8).trimmed();
            }
            if (enabled) addRepo(rname, rurl);
            else repos.remove(rname);
        }
        return repos;
    }

    void markRepoLoaded(const QString &repoId) {
        if (repoId == "apps") appsLoaded = true;
        else if (repoId == "store") storeLoaded = true;
        else if (repoId == "jolla") jollaLoaded = true;
        else customReposLoaded.insert(repoId);
    }

    bool loadIndexCache(const QString &repoId, const QString &baseUrl, const QString &query, bool useAuth, bool force) {
        if (force) return false;
        const QString path = cacheDir() + "/" + repoId + "-index-v2.tsv";
        QFileInfo fi(path);
        const qint64 maxAge = (repoId == "apps" || repoId == "jolla") ? 86400 : 3600;
        if (!fi.isFile() || fi.size() == 0 || fi.lastModified().secsTo(QDateTime::currentDateTime()) > maxAge)
            return false;
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return false;
        int count = 0;
        while (!f.atEnd()) {
            QString line = QString::fromUtf8(f.readLine());
            while (line.endsWith('\n') || line.endsWith('\r')) line.chop(1);
            const auto cols = line.split('\t');
            if (cols.size() < 8) continue;
            RepoPkg p;
            p.name = cols[0]; p.version = cols[1]; p.arch = cols[2]; p.repo = repoId;
            p.baseUrl = baseUrl; p.query = query; p.href = cols[3]; p.summary = cols[4];
            p.useStoreAuth = useAuth;
            if (!cols[5].isEmpty()) p.requiresList = cols[5].split(',');
            if (!cols[6].isEmpty()) p.providesList = cols[6].split(',');
            if (!cols[7].isEmpty()) p.recommendsList = cols[7].split(',');
            indexPkg(p);
            ++count;
        }
        if (count > 0) {
            markRepoLoaded(repoId);
            fprintf(stderr, "SFOS_PK_CACHE=%s pkgs=%d\n", qPrintable(repoId), count);
            return true;
        }
        return false;
    }

    void parsePrimaryXml(const QString &repoId, const QString &baseUrl, const QString &query, bool useAuth, const QByteArray &xml) {
        QXmlStreamReader xr(xml);
        QByteArray cacheOut;
        int count = 0;
        while (!xr.atEnd()) {
            if (xr.readNext() != QXmlStreamReader::StartElement || xr.name() != "package") continue;
            RepoPkg p;
            p.repo = repoId;
            p.baseUrl = baseUrl;
            p.query = query;
            p.useStoreAuth = useAuth;
            bool inReq = false, inProv = false, inRec = false;
            while (!xr.atEnd()) {
                const auto tok = xr.readNext();
                if (tok == QXmlStreamReader::EndElement && xr.name() == "package") break;
                if (tok == QXmlStreamReader::EndElement) {
                    if (xr.name() == "requires") inReq = false;
                    else if (xr.name() == "provides") inProv = false;
                    else if (xr.name() == "recommends") inRec = false;
                    continue;
                }
                if (tok != QXmlStreamReader::StartElement) continue;
                const auto tag = xr.name();
                if (tag == "name") p.name = xr.readElementText();
                else if (tag == "arch") p.arch = xr.readElementText();
                else if (tag == "summary") p.summary = xr.readElementText().replace('\t', ' ').replace('\n', ' ');
                else if (tag == "version") {
                    const auto a = xr.attributes();
                    p.version = a.value("ver").toString() + "-" + a.value("rel").toString();
                } else if (tag == "location") {
                    p.href = xr.attributes().value("href").toString();
                } else if (tag == "requires") inReq = true;
                else if (tag == "provides") inProv = true;
                else if (tag == "recommends") inRec = true;
                else if (tag == "entry" && (inReq || inProv || inRec)) {
                    const QString ename = xr.attributes().value("name").toString();
                    if (!ename.isEmpty() && !ename.contains('\t') && !ename.contains(',')) {
                        if (inReq && !ename.startsWith("rpmlib(")) p.requiresList.append(ename);
                        if (inProv) p.providesList.append(ename);
                        if (inRec && !ename.startsWith("rpmlib(")) p.recommendsList.append(ename);
                    }
                }
            }
            if ((p.arch == "aarch64" || p.arch == "noarch") && validId(p.name) && !p.href.isEmpty()) {
                p.requiresList.removeDuplicates();
                p.providesList.removeDuplicates();
                p.recommendsList.removeDuplicates();
                indexPkg(p);
                cacheOut += (p.name + "\t" + p.version + "\t" + p.arch + "\t" + p.href + "\t" + p.summary + "\t"
                             + p.requiresList.join(',') + "\t" + p.providesList.join(',') + "\t"
                             + p.recommendsList.join(',') + "\n").toUtf8();
                ++count;
            }
        }
        QFile out(cacheDir() + "/" + repoId + "-index-v2.tsv");
        if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) out.write(cacheOut);
        markRepoLoaded(repoId);
        fprintf(stderr, "SFOS_PK_INDEX=%s pkgs=%d\n", qPrintable(repoId), count);
    }

    void acquireStoreAuth(bool forceRefresh, std::function<void(bool)> done) {
        if (!forceRefresh && !storeAuthHeader.isEmpty()) { done(true); return; }
        auto call = QDBusMessage::createMethodCall("com.jolla.jollastore", "/StoreClient",
                                                   "com.jolla.jollastore", "storeCredentials");
        auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(call, 6000), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, done](QDBusPendingCallWatcher *) {
            watcher->deleteLater();
            const QDBusMessage reply = watcher->reply();
            if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() < 2) {
                fprintf(stderr, "SFOS_PK_AUTH_ERR=%s\n", qPrintable(reply.errorMessage()));
                done(false);
                return;
            }
            const QString user = reply.arguments().at(0).toString();
            const QString pass = reply.arguments().at(1).toString();
            if (user.isEmpty() || pass.isEmpty()) {
                fprintf(stderr, "SFOS_PK_AUTH_ERR=empty credentials\n");
                done(false);
                return;
            }
            storeAuthHeader = "Basic " + (user + ":" + pass).toUtf8().toBase64();
            fprintf(stderr, "SFOS_PK_AUTH=ready\n");
            done(true);
        });
    }

    QNetworkRequest makeRequest(const QString &url, bool useAuth) {
        ensureNet();
        QNetworkRequest req((QUrl(url)));
        req.setAttribute(QNetworkRequest::FollowRedirectsAttribute, true);
        req.setRawHeader("User-Agent", "SailfishNative/5.2.0.22");
        if (useAuth && !storeAuthHeader.isEmpty()) req.setRawHeader("Authorization", storeAuthHeader);
        return req;
    }

    void fetchRepo(const QString &repoId, const QString &baseUrl, const QString &query, bool useAuth, bool force,
                   std::function<void(bool, QString)> done) {
        if (loadIndexCache(repoId, baseUrl, query, useAuth, force)) { done(true, {}); return; }
        if (!ensureNet()) { done(false, "Network TLS not initialized"); return; }
        auto startHttp = [this, repoId, baseUrl, query, useAuth, done]() {
            auto *reply = net.get(makeRequest(baseUrl + "repodata/repomd.xml" + query, useAuth));
            connect(reply, &QNetworkReply::finished, this, [this, reply, repoId, baseUrl, query, useAuth, done] {
                reply->deleteLater();
                if (reply->error() != QNetworkReply::NoError) {
                    if (useAuth && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 401)
                        storeAuthHeader.clear();
                    fprintf(stderr, "SFOS_PK_REPO_ERR=%s http=%d %s\n", qPrintable(repoId),
                            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
                            qPrintable(reply->errorString()));
                    done(false, reply->errorString());
                    return;
                }
                QXmlStreamReader xr(reply->readAll());
                QString primaryHref;
                bool inPrimary = false;
                while (!xr.atEnd()) {
                    const auto tok = xr.readNext();
                    if (tok == QXmlStreamReader::StartElement && xr.name() == "data")
                        inPrimary = xr.attributes().value("type") == "primary";
                    else if (tok == QXmlStreamReader::EndElement && xr.name() == "data")
                        inPrimary = false;
                    else if (inPrimary && tok == QXmlStreamReader::StartElement && xr.name() == "location")
                        primaryHref = xr.attributes().value("href").toString();
                }
                if (primaryHref.isEmpty() || primaryHref.contains("..")) { done(false, "Invalid repomd.xml"); return; }
                auto *pReply = net.get(makeRequest(baseUrl + primaryHref + query, useAuth));
                connect(pReply, &QNetworkReply::finished, this, [this, pReply, repoId, baseUrl, query, useAuth, done] {
                    pReply->deleteLater();
                    if (pReply->error() != QNetworkReply::NoError) { done(false, pReply->errorString()); return; }
                    const QByteArray raw = pReply->readAll();
                    const QByteArray xml = decompress("gzip", raw);
                    if (xml.isEmpty()) { done(false, "Failed to decompress primary.xml.gz"); return; }
                    parsePrimaryXml(repoId, baseUrl, query, useAuth, xml);
                    done(true, {});
                });
            });
        };
        if (useAuth) {
            acquireStoreAuth(force, [startHttp, done](bool ok) {
                if (!ok) { done(false, "Store credentials unavailable"); return; }
                startHttp();
            });
        } else {
            startHttp();
        }
    }

    // Load apps + jolla + all enabled custom repos (+ optional store) before resolving transitive RPM Requires.
    // Never abort loading custom repos (e.g. Sailfish Club) when overseas releases.jolla.com is unreachable.
    void ensureReposLoaded(bool includeStore, bool force, std::function<void(bool, QString)> done) {
        auto anyOk = std::make_shared<bool>(appsLoaded || jollaLoaded || !customReposLoaded.isEmpty());
        auto lastErr = std::make_shared<QString>();
        auto loadStore = [this, includeStore, force, anyOk, lastErr, done]() {
            if (includeStore && (force || !storeLoaded)) {
                fetchRepo("store", storeBase, storeQuery, true, force, [anyOk, lastErr, done](bool sOk, const QString &sErr) {
                    if (sOk) *anyOk = true;
                    else if (!sErr.isEmpty() && lastErr->isEmpty()) *lastErr = sErr;
                    done(*anyOk, *anyOk ? QString() : *lastErr);
                });
            } else {
                done(*anyOk, *anyOk ? QString() : *lastErr);
            }
        };
        auto loadCustoms = [this, force, anyOk, lastErr, loadStore]() {
            const auto customs = listCustomRepos();
            QList<QPair<QString, QString>> pending;
            for (auto it = customs.cbegin(); it != customs.cend(); ++it) {
                if (force || !customReposLoaded.contains(it.key()))
                    pending.append({it.key(), it.value()});
                else
                    *anyOk = true;
            }
            if (pending.isEmpty()) { loadStore(); return; }
            auto idx = std::make_shared<int>(0);
            auto nextCustom = std::make_shared<std::function<void()>>();
            *nextCustom = [this, pending, idx, force, anyOk, lastErr, loadStore, nextCustom]() {
                if (*idx >= pending.size()) { loadStore(); return; }
                const auto entry = pending[*idx];
                fetchRepo(entry.first, entry.second, QString(), false, force,
                          [entry, idx, anyOk, lastErr, nextCustom](bool ok, const QString &err) {
                    if (ok) *anyOk = true;
                    else {
                        fprintf(stderr, "SFOS_PK_CUSTOM_REPO_ERR=%s %s\n", qPrintable(entry.first), qPrintable(err));
                        if (!err.isEmpty() && lastErr->isEmpty()) *lastErr = err;
                    }
                    (*idx)++;
                    (*nextCustom)();
                });
            };
            (*nextCustom)();
        };
        auto loadJolla = [this, force, anyOk, lastErr, loadCustoms](bool appsOk, const QString &appsErr) {
            if (appsOk) *anyOk = true;
            else if (!appsErr.isEmpty() && lastErr->isEmpty()) *lastErr = appsErr;
            if (force || !jollaLoaded) {
                fetchRepo("jolla", jollaBase, QString(), false, force, [anyOk, lastErr, loadCustoms](bool jOk, const QString &jErr) {
                    if (jOk) *anyOk = true;
                    else if (!jErr.isEmpty() && lastErr->isEmpty()) *lastErr = jErr;
                    loadCustoms();
                });
            } else {
                *anyOk = true;
                loadCustoms();
            }
        };
        if (force || !appsLoaded) fetchRepo("apps", appsBase, QString(), false, force, loadJolla);
        else loadJolla(true, {});
    }

    QString resolveProvide(const QString &req) const {
        if (repoByName.contains(req)) return req;
        const auto cands = provideToPkgs.value(req);
        if (!cands.isEmpty()) return cands.first();
        if (req.startsWith("lib") && req.contains(".so")) {
            const int paren = req.indexOf('(');
            const QString so = paren > 0 ? req.left(paren) : req;
            const auto c64 = provideToPkgs.value(so + "()(64bit)");
            if (!c64.isEmpty()) return c64.first();
            for (auto it = provideToPkgs.cbegin(); it != provideToPkgs.cend(); ++it) {
                if (it.key().startsWith(so + "(") && !it.value().isEmpty()) return it.value().first();
            }
        }
        return {};
    }

    QSet<QString> installedProvidesSet() const {
        QSet<QString> out;
        auto addPkg = [&](const QString &name) {
            out.insert(name);
            if (repoByName.contains(name)) {
                for (const QString &pr : repoByName[name].providesList) out.insert(pr);
            }
        };
        for (auto it = packages.cbegin(); it != packages.cend(); ++it) addPkg(it.key());
        for (const QString &p : sharedPkgs) addPkg(p);
        for (const QString &p : bundledPkgs) addPkg(p);
        return out;
    }

    bool shouldSkipReq(const QString &req) const {
        if (req.isEmpty() || req.startsWith('/') || req.startsWith("rpmlib(") || req.startsWith("config(")) return true;
        if (packages.contains(req) || sharedPkgs.contains(req)) return true;
        // Core runtime libs & host-bridged packages already satisfied in work directory.
        static const QStringList prefixes = {
            "libc.so", "libm.so", "libdl.so", "libpthread.so", "librt.so", "libstdc++", "libgcc", "ld-linux",
            "libGLESv2", "libEGL", "libwayland", "libQt5Core", "libQt5Gui", "libQt5Qml", "libQt5Quick",
            "libQt5Network", "libQt5DBus", "libQt5Sql", "libQt5Xml", "libQt5Concurrent", "libQt5Multimedia",
            "libz.so", "libglib-2.0", "libgobject-2.0", "libgio-2.0", "libsqlite3", "libssl.so", "libcrypto.so",
            "libicu", "libmdeclarativecache5", "libkeepalive", "libsailfishapp", "libsailfishsilica",
            "python3", "libpython3", "pyotherside", "gobject-introspection", "libgirepository", "libcrypt.so",
            "xulrunner-qt5", "qtmozembed-qt5", "embedlite-components-qt5", "sailfish-browser",
            "sailfish-components-media-qt5", "sailfish-components-telephony-qt5", "sailfish-components-accounts-qt5",
            "sailfish-components-textlinking", "sailfish-components-pickers-qt5", "sailfish-components-gallery-qt5",
            "sailfish-components-contacts-qt5", "sailfish-components-timezone-qt5", "sailfish-components-webview-qt5",
            "nemo-transferengine-qt5", "declarative-transferengine-qt5", "libnemotransferengine",
            "nemo-qml-plugin-filemanager", "nemo-qml-plugin-folderlistmodel", "nemo-qml-plugin-models",
            "nemo-qml-plugin-social", "nemo-qml-plugin-contextkit", "nemo-qml-plugin-devicelock",
            "nemo-qml-plugin-policy", "nemo-qml-plugin-signon", "nemo-qml-plugin-accounts",
            "ambienced", "qt5-qtcore", "qt5-qtgui", "qt5-qtnetwork", "qt5-qtdbus", "qt5-qtsql", "qt5-qtxml",
            "qt5-qtconcurrent", "qt5-qtdeclarative", "qt5-qtmultimedia", "qt5-qtgraphicaleffects", "qt5-qtsvg",
            "qt5-qtxmlpatterns", "qt5-qtpositioning", "qt5-qtsensors", "qt5-qtquickcontrols", "qt5-qtfeedback",
            "sailfish-access-control", "libngf-qt5", "libmlite5", "libmpris-qt5", "libcontentaction5",
            "libsignon-qt5", "libaccounts-qt5", "libdbus-glib", "libpulse", "libgstreamer", "gstreamer1.0",
            "bluez5", "connman", "ofono", "timed-qt5", "profiled",
            "sailjail", "mapplauncherd", "lipstick", "jolla-settings", "jolla-keyboard", "sailfishsilica", "sailfish-content-graphics",
            "nemo-qml-plugin-configuration", "nemo-qml-plugin-connectivity", "nemo-qml-plugin-systemsettings",
            "nemo-qml-plugin-dbus", "nemo-qml-plugin-notifications", "nemo-qml-plugin-time", "nemo-qml-plugin-thumbnailer",
            "nemo-qml-plugin-contacts-qt5", "nemo-qml-plugin-messages-internal-qt5", "libcommhistory-qt5",
            "maliit-framework-wayland", "voicecall-qt5", "qtcontacts-sqlite-qt5",
            "qt5-qtdeclarative-import-qtquick2plugin", "qt5-qtdeclarative-import-localstorageplugin", "qt5-plugin-sqldriver-sqlite",
            "oneshot", "shadow-utils", "systemd", "coreutils", "glibc", "sailfish-version", "dconf", "ca-certificates",
            "zlib", "glib2", "freetype", "mesa-", "libxml2", "sqlite", "openssl",
            "libfribidi.so", "libharfbuzz.so", "libgraphite2.so", "fribidi", "harfbuzz", "graphite2",
            "droidmedia", "libhybris-", "pulseaudio"
        };
        for (const auto &p : prefixes) if (req.startsWith(p)) return true;
        if (req.startsWith("lib") && req.contains(".so")) {
            const int paren = req.indexOf('(');
            const QString soname = paren > 0 ? req.left(paren) : req;
            if (QFileInfo(soname).exists()) return true;
        }
        return false;
    }

    QStringList resolveDepPlan(const QString &mainPkg, const QStringList &extraPkgs = {}) {
        QStringList plan;
        QSet<QString> seen;
        QSet<QString> satisfied = installedProvidesSet();
        auto markSatisfied = [&](const QString &pkgName) {
            satisfied.insert(pkgName);
            if (repoByName.contains(pkgName)) {
                for (const QString &pr : repoByName[pkgName].providesList) satisfied.insert(pr);
            }
        };
        QStringList queue{mainPkg};
        for (const QString &ep : extraPkgs) {
            if (!ep.isEmpty() && ep != mainPkg && repoByName.contains(ep) && !queue.contains(ep))
                queue.append(ep);
        }
        for (const QString &q : queue) markSatisfied(q);
        while (!queue.isEmpty() && plan.size() < 64) {
            const QString name = queue.takeFirst();
            if (seen.contains(name) || !repoByName.contains(name)) continue;
            seen.insert(name);
            markSatisfied(name);
            plan.append(name);
            const auto &pkg = repoByName[name];
            // 1. Pull official companion translation packs (which Sailfish normally selects via RPM Supplements).
            for (const QString &suffix : {"-all-translations-pack", "-l10n-all-translations"}) {
                const QString trPkg = name + suffix;
                if (repoByName.contains(trPkg) && !seen.contains(trPkg) && !bundledPkgs.contains(trPkg)
                        && !packages.contains(trPkg) && !sharedPkgs.contains(trPkg)) {
                    markSatisfied(trPkg);
                    queue.append(trPkg);
                }
            }
            // 2. Process RPM Recommends first (like libzypp/zypper) so recommended providers satisfy virtual Requires
            //    (e.g. harbour-moyu recommends harbour-moyu-data-pinyin which satisfies moyu-rime-chinese-data).
            for (const auto &rec : pkg.recommendsList) {
                if (shouldSkipReq(rec) || satisfied.contains(rec)) continue;
                const QString target = resolveProvide(rec);
                if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target)
                        && !packages.contains(target) && !sharedPkgs.contains(target)) {
                    markSatisfied(target);
                    queue.append(target);
                }
            }
            // 3. Process RPM Requires (skipping virtual provides already satisfied by installed/recommended packages).
            for (const auto &req : pkg.requiresList) {
                if (shouldSkipReq(req) || satisfied.contains(req)) continue;
                const QString target = resolveProvide(req);
                if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target)
                        && !packages.contains(target) && !sharedPkgs.contains(target)) {
                    markSatisfied(target);
                    queue.append(target);
                }
            }
        }
        return plan;
    }

    QStringList resolveDepsFromReqs(const QStringList &reqs, const QSet<QString> &exclude,
                                    QStringList *unresolved = nullptr, const QStringList &recommends = {}) {
        QStringList plan;
        QSet<QString> seen = exclude;
        QSet<QString> satisfied = installedProvidesSet();
        auto markSatisfied = [&](const QString &pkgName) {
            satisfied.insert(pkgName);
            if (repoByName.contains(pkgName)) {
                for (const QString &pr : repoByName[pkgName].providesList) satisfied.insert(pr);
            }
        };
        for (const QString &ex : exclude) markSatisfied(ex);
        QStringList queue;
        for (const QString &rec : recommends) {
            if (shouldSkipReq(rec) || satisfied.contains(rec)) continue;
            const QString target = resolveProvide(rec);
            if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target)
                    && !packages.contains(target) && !sharedPkgs.contains(target)) {
                seen.insert(target);
                markSatisfied(target);
                queue.append(target);
            }
        }
        for (const QString &req : reqs) {
            if (shouldSkipReq(req) || satisfied.contains(req)) continue;
            const QString target = resolveProvide(req);
            if (target.isEmpty()) {
                if (unresolved) unresolved->append(req);
                continue;
            }
            if (!seen.contains(target) && !bundledPkgs.contains(target)
                    && !packages.contains(target) && !sharedPkgs.contains(target)) {
                seen.insert(target);
                markSatisfied(target);
                queue.append(target);
            }
        }
        while (!queue.isEmpty() && plan.size() < 64) {
            const QString dep = queue.takeFirst();
            if (!repoByName.contains(dep)) continue;
            plan.append(dep);
            const auto &dp = repoByName[dep];
            for (const QString &rc : dp.recommendsList) {
                if (shouldSkipReq(rc) || satisfied.contains(rc)) continue;
                const QString t = resolveProvide(rc);
                if (!t.isEmpty() && !seen.contains(t) && !bundledPkgs.contains(t)
                        && !packages.contains(t) && !sharedPkgs.contains(t)) {
                    seen.insert(t);
                    markSatisfied(t);
                    queue.append(t);
                }
            }
            for (const QString &r : dp.requiresList) {
                if (shouldSkipReq(r) || satisfied.contains(r)) continue;
                const QString t = resolveProvide(r);
                if (!t.isEmpty() && !seen.contains(t) && !bundledPkgs.contains(t)
                        && !packages.contains(t) && !sharedPkgs.contains(t)) {
                    seen.insert(t);
                    markSatisfied(t);
                    queue.append(t);
                }
            }
        }
        if (unresolved) unresolved->removeDuplicates();
        return plan;
    }

    static void saveAppReqsFile(const QString &destDir, const QStringList &reqs, bool verified) {
        const QString reqPath = destDir + "/reqs.txt";
        QStringList clean;
        for (const QString &r : reqs) {
            const QString t = r.trimmed();
            if (!t.isEmpty() && !t.startsWith("rpmlib(") && !t.startsWith("config(")) clean.append(t);
        }
        clean.removeDuplicates();
        if (!clean.isEmpty()) {
            QFile rf(reqPath);
            if (rf.open(QIODevice::WriteOnly | QIODevice::Truncate))
                rf.write((clean.join("\n") + "\n").toUtf8());
        }
        const QString vPath = destDir + "/reqs-verified";
        if (verified) {
            QFile vf(vPath);
            if (vf.open(QIODevice::WriteOnly | QIODevice::Truncate)) vf.write("1\n");
        } else {
            QFile::remove(vPath);
        }
    }

    void recordSharedPkg(const QString &pkg, const QString &ver, const QString &arch) {
        if (!validId(pkg)) return;
        const QString v = ver.isEmpty() ? QStringLiteral("0") : ver;
        const QString a = (arch == "noarch" || arch == "aarch64") ? arch : QStringLiteral("aarch64");
        sharedPkgs.insert(pkg);
        packages[pkg] = pkg + ";" + v + ";" + a + ";installed";
        updateApplicationsTsv(pkg, pkg, v, a, false);
        const QString sharedDir = QDir::homePath() + "/local-apps/_shared-libs";
        QDir().mkpath(sharedDir);
        const QString tsvPath = sharedDir + "/pkgs.tsv";
        QMap<QString, QString> rows;
        QFile rf(tsvPath);
        if (rf.open(QIODevice::ReadOnly)) {
            while (!rf.atEnd()) {
                const QString ln = QString::fromUtf8(rf.readLine()).trimmed();
                const auto cols = ln.split('\t');
                if (cols.size() >= 3 && validId(cols[0])) rows[cols[0]] = ln;
            }
            rf.close();
        }
        rows[pkg] = pkg + "\t" + v + "\t" + a;
        QFile wf(tsvPath);
        if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            for (auto it = rows.cbegin(); it != rows.cend(); ++it)
                wf.write((it.value() + "\n").toUtf8());
        }
    }

    void installSharedDeps(const QStringList &depPlan, const QString &txPath, const QString &mainId,
                           std::function<void(int, QStringList)> onDone) {
        if (depPlan.isEmpty()) { onDone(0, {}); return; }
        const QString sharedRoot = QDir::homePath() + "/local-apps/_shared-libs/root";
        QDir().mkpath(sharedRoot);
        auto idx = std::make_shared<int>(0);
        auto okCount = std::make_shared<int>(0);
        auto failed = std::make_shared<QStringList>();
        auto nextDep = std::make_shared<std::function<void()>>();
        *nextDep = [this, depPlan, txPath, mainId, sharedRoot, idx, okCount, failed, nextDep, onDone]() {
            if (*idx >= depPlan.size()) {
                bindSharedTreeToWork(sharedRoot);
                fprintf(stderr, "SFOS_SHARED_DEPS_INSTALLED=%d failed=%d\n", *okCount, failed->size());
                onDone(*okCount, *failed);
                return;
            }
            const QString pkgName = depPlan[*idx];
            if (!repoByName.contains(pkgName)) {
                failed->append(pkgName);
                (*idx)++;
                (*nextDep)();
                return;
            }
            const auto &dp = repoByName[pkgName];
            if (!txPath.isEmpty() && !mainId.isEmpty()) {
                const quint32 pct = quint32(15 + (55 * (*idx)) / qMax(1, depPlan.size()));
                emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_DOWNLOAD, pct});
            }
            auto fetchOne = [this, dp, sharedRoot, idx, okCount, failed, nextDep]() {
                auto *reply = net.get(makeRequest(dp.baseUrl + dp.href + dp.query, dp.useStoreAuth));
                connect(reply, &QNetworkReply::finished, this, [this, reply, dp, sharedRoot, idx, okCount, failed, nextDep]() {
                    reply->deleteLater();
                    if (reply->error() != QNetworkReply::NoError) {
                        fprintf(stderr, "SFOS_PK_DEP_DL_ERR=%s %s\n", qPrintable(dp.name), qPrintable(reply->errorString()));
                        failed->append(dp.name);
                    } else {
                        const QByteArray body = reply->readAll();
                        QStringList bins, desktops;
                        QString err;
                        if (body.size() >= 112 && body.size() <= 256 * 1024 * 1024
                                && unpackRpmInto(body, sharedRoot, bins, desktops, err)) {
                            recordSharedPkg(dp.name, dp.version, dp.arch);
                            (*okCount)++;
                        } else {
                            fprintf(stderr, "SFOS_PK_DEP_UNPACK_ERR=%s %s\n", qPrintable(dp.name), qPrintable(err));
                            failed->append(dp.name);
                        }
                    }
                    (*idx)++;
                    (*nextDep)();
                });
            };
            if (dp.useStoreAuth) {
                acquireStoreAuth(false, [dp, fetchOne, idx, failed, nextDep](bool ok) {
                    if (!ok) {
                        failed->append(dp.name);
                        (*idx)++;
                        (*nextDep)();
                        return;
                    }
                    fetchOne();
                });
            } else {
                fetchOne();
            }
        };
        (*nextDep)();
    }

    static bool readExactFd(int fd, void *buf, size_t len, qint64 &total) {
        static constexpr qint64 kMaxCpioBytes = 4096LL * 1024 * 1024;
        auto *p = static_cast<char *>(buf);
        size_t got = 0;
        while (got < len) {
            const ssize_t n = ::read(fd, p + got, len - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            got += size_t(n);
            total += n;
            if (total > kMaxCpioBytes) return false;
        }
        return true;
    }

    static bool skipExactFd(int fd, qint64 len, char *scratch, size_t scratchLen, qint64 &total) {
        qint64 rem = len;
        while (rem > 0) {
            const size_t want = size_t(qMin<qint64>(rem, qint64(scratchLen)));
            if (!readExactFd(fd, scratch, want, total)) return false;
            rem -= qint64(want);
        }
        return true;
    }

    static bool extractCpioFd(int fd, const QString &stageRoot, QStringList &bins, QStringList &desktops, QString &err) {
        char hdr[110];
        QByteArray chunk(65536, Qt::Uninitialized);
        qint64 total = 0;
        bool trailer = false;
        while (true) {
            ssize_t first = 0;
            do { first = ::read(fd, hdr, 1); } while (first < 0 && errno == EINTR);
            if (first == 0) break;
            if (first < 0) { err = "CPIO read failed"; return false; }
            total += 1;
            if (!readExactFd(fd, hdr + 1, 109, total)) { err = "Truncated CPIO header"; return false; }
            const QByteArray h(hdr, 110);
            if (!h.startsWith("070701") && !h.startsWith("070702")) {
                err = "Invalid CPIO header";
                return false;
            }
            const quint32 mode = h.mid(14, 8).toUInt(nullptr, 16);
            const qint64 size = qint64(h.mid(54, 8).toULongLong(nullptr, 16));
            const qint64 namesize = qint64(h.mid(94, 8).toULongLong(nullptr, 16));
            if (namesize <= 0 || namesize > 65536 || size < 0) {
                err = "Truncated CPIO name";
                return false;
            }
            QByteArray nameBytes(int(namesize), Qt::Uninitialized);
            if (!readExactFd(fd, nameBytes.data(), size_t(namesize), total)) {
                err = "Truncated CPIO name";
                return false;
            }
            const qint64 namePad = (4 - ((110 + namesize) & 3)) & 3;
            if (namePad > 0 && !skipExactFd(fd, namePad, chunk.data(), size_t(chunk.size()), total)) {
                err = "Truncated CPIO padding";
                return false;
            }
            QString rel = QString::fromUtf8(nameBytes.constData(), int(namesize) - 1);
            const qint64 dataPad = (4 - (size & 3)) & 3;
            if (rel == "TRAILER!!!") {
                if (size + dataPad > 0) skipExactFd(fd, size + dataPad, chunk.data(), size_t(chunk.size()), total);
                trailer = true;
                break;
            }
            while (rel.startsWith("./")) rel = rel.mid(2);
            while (rel.startsWith('/')) rel = rel.mid(1);
            const quint32 kind = mode & 0170000;
            const bool allowed = !rel.isEmpty() && rel != "." && !rel.contains("..") && !rel.contains('\\')
                && (rel.startsWith("usr/bin/") || rel.startsWith("usr/libexec/") || rel.startsWith("usr/lib64/")
                    || rel.startsWith("usr/lib/") || rel.startsWith("usr/share/") || rel.startsWith("etc/")
                    || rel.startsWith("opt/"));
            if (!allowed || kind == 0040000) {
                if (size + dataPad > 0 && !skipExactFd(fd, size + dataPad, chunk.data(), size_t(chunk.size()), total)) {
                    err = "Truncated CPIO data";
                    return false;
                }
                continue;
            }
            const QString dstPath = stageRoot + "/" + rel;
            QDir().mkpath(QFileInfo(dstPath).absolutePath());
            if (kind == 0120000) {
                if (size > 65536) {
                    if (!skipExactFd(fd, size + dataPad, chunk.data(), size_t(chunk.size()), total)) {
                        err = "Truncated CPIO symlink";
                        return false;
                    }
                    continue;
                }
                QByteArray linkBytes(int(size), Qt::Uninitialized);
                if (size > 0 && !readExactFd(fd, linkBytes.data(), size_t(size), total)) {
                    err = "Truncated CPIO symlink";
                    return false;
                }
                if (dataPad > 0 && !skipExactFd(fd, dataPad, chunk.data(), size_t(chunk.size()), total)) {
                    err = "Truncated CPIO padding";
                    return false;
                }
                const QString linkTarget = QString::fromUtf8(linkBytes);
                if (linkTarget.contains('\\')) continue;
                QString target = linkTarget;
                if (target.startsWith('/')) {
                    const QString abs = stageRoot + target;
                    target = QDir(QFileInfo(dstPath).absolutePath()).relativeFilePath(abs);
                }
                QFile::remove(dstPath);
                ::symlink(target.toUtf8().constData(), dstPath.toUtf8().constData());
                continue;
            }
            if (kind != 0100000) {
                if (size + dataPad > 0 && !skipExactFd(fd, size + dataPad, chunk.data(), size_t(chunk.size()), total)) {
                    err = "Truncated CPIO data";
                    return false;
                }
                continue;
            }
            const bool isBin = rel.startsWith("usr/bin/") && rel.indexOf('/', 8) < 0;
            const bool isLibexec = rel.startsWith("usr/libexec/");
            const bool isLib = rel.startsWith("usr/lib64/") || rel.startsWith("usr/lib/");
            bool isElf = false;
            bool skipEntry = false;
            QFile out(dstPath);
            if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                err = "Write failed: " + rel;
                return false;
            }
            qint64 rem = size;
            bool firstChunk = true;
            while (rem > 0) {
                const size_t want = size_t(qMin<qint64>(rem, qint64(chunk.size())));
                if (!readExactFd(fd, chunk.data(), want, total)) { err = "Truncated CPIO read: " + rel; return false; }
                if (firstChunk) {
                    firstChunk = false;
                    const auto *b = reinterpret_cast<const uchar *>(chunk.constData());
                    isElf = size >= 64 && want >= 20 && b[0] == 0x7f && b[1] == 'E'
                            && b[2] == 'L' && b[3] == 'F';
                    if ((isBin || isLibexec || isLib) && isElf) {
                        const int mach = int(b[18]) | (int(b[19]) << 8);
                        if (b[4] != 2 || b[5] != 1 || mach != 183) {
                            if (isBin) {
                                out.close();
                                QFile::remove(dstPath);
                                err = "Non-ARM64 ELF: " + rel;
                                return false;
                            }
                            // Skip auxiliary non-ARM64 ELFs (e.g. 32-bit droid-hybris Android shims in aarch64 RPMs).
                            fprintf(stderr, "SFOS_SKIP_NON_ARM64_ELF=%s\n", qPrintable(rel));
                            out.close();
                            QFile::remove(dstPath);
                            rem -= qint64(want);
                            if (rem + dataPad > 0 && !skipExactFd(fd, rem + dataPad, chunk.data(), size_t(chunk.size()), total)) {
                                err = "Truncated CPIO data";
                                return false;
                            }
                            skipEntry = true;
                            break;
                        }
                    }
                }
                if (out.write(chunk.constData(), qint64(want)) != qint64(want)) {
                    err = "Write failed: " + rel;
                    return false;
                }
                rem -= qint64(want);
            }
            if (skipEntry) continue;
            out.close();
            if (dataPad > 0 && !skipExactFd(fd, dataPad, chunk.data(), size_t(chunk.size()), total)) {
                err = "Truncated CPIO padding";
                return false;
            }
            if (isBin || isLibexec || isLib || (mode & 0111)) ::chmod(dstPath.toUtf8().constData(), 0755);
            if (isBin && isElf) bins.append(rel.mid(8));
            if (rel.startsWith("usr/share/applications/") && rel.endsWith(".desktop") && rel.indexOf('/', 23) < 0)
                desktops.append(rel.mid(23, rel.size() - 23 - 8));
        }
        if (!trailer) { err = "Missing CPIO trailer"; return false; }
        return true;
    }

    static bool readFullFd(int fd, void *buf, size_t len) {
        auto *p = static_cast<char *>(buf);
        size_t got = 0;
        while (got < len) {
            const ssize_t n = ::read(fd, p + got, len - got);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            got += size_t(n);
        }
        return true;
    }

    static bool readRpmHeaderFromFile(const QString &filePath, QString &pkg, QString &ver, QString &arch,
                                      QString *compressorOut = nullptr, qint64 *payloadOffOut = nullptr,
                                      QStringList *reqs = nullptr, QStringList *recommends = nullptr,
                                      QString *reasonOut = nullptr) {
        auto fail = [&](const QString &r) -> bool {
            if (reasonOut) *reasonOut = r;
            fprintf(stderr, "SFOS_PK_HDR_ERR=%s file=%s\n", qPrintable(r), qPrintable(filePath));
            return false;
        };
        const QByteArray pathUtf8 = filePath.toUtf8();
        const int fd = ::open(pathUtf8.constData(), O_RDONLY);
        if (fd < 0) return fail(QString("open-errno=%1").arg(errno));
        struct AutoClose {
            int fd;
            ~AutoClose() { if (fd >= 0) ::close(fd); }
        } closer{fd};
        struct stat st;
        if (::fstat(fd, &st) != 0) return fail(QString("fstat-errno=%1").arg(errno));
        const qint64 fileSize = qint64(st.st_size);
        if (fileSize < 112) return fail(QString("too-small=%1").arg(fileSize));
        QByteArray lead(96, Qt::Uninitialized);
        if (!readFullFd(fd, lead.data(), 96)) return fail("lead-read");
        const quint32 leadMagic = readBe32(lead, 0);
        if (leadMagic != 0xedabeedb)
            return fail(QString("bad-lead=0x%1 size=%2").arg(leadMagic, 8, 16, QChar('0')).arg(fileSize));
        auto readHeader = [&](qint64 start, bool parse, const char *which) -> qint64 {
            if (start < 0 || start + 16 > fileSize || ::lseek(fd, off_t(start), SEEK_SET) < 0) {
                if (reasonOut) *reasonOut = QString("%1-seek=%2").arg(which).arg(start);
                return -1;
            }
            QByteArray intro(16, Qt::Uninitialized);
            if (!readFullFd(fd, intro.data(), 16)) {
                if (reasonOut) *reasonOut = QString("%1-intro-read").arg(which);
                return -1;
            }
            const quint32 magic = readBe32(intro, 0), res = readBe32(intro, 4);
            if (magic != 0x8eade801 || res != 0) {
                if (reasonOut) *reasonOut = QString("%1-magic=0x%2/%3").arg(which).arg(magic, 8, 16, QChar('0')).arg(res);
                return -1;
            }
            const quint32 count = readBe32(intro, 8), size = readBe32(intro, 12);
            const qint64 bodyBytes = qint64(count) * 16 + qint64(size);
            const qint64 end = start + 16 + bodyBytes;
            if (bodyBytes < 0 || bodyBytes > 64LL * 1024 * 1024 || end > fileSize) {
                if (reasonOut) *reasonOut = QString("%1-bounds=cnt:%2,sz:%3,end:%4,fsz:%5").arg(which).arg(count).arg(size).arg(end).arg(fileSize);
                return -1;
            }
            if (parse) {
                QByteArray body(int(bodyBytes), Qt::Uninitialized);
                if (!readFullFd(fd, body.data(), size_t(bodyBytes))) {
                    if (reasonOut) *reasonOut = QString("%1-body-read=%2").arg(which).arg(bodyBytes);
                    return -1;
                }
                const int store = int(count) * 16;
                QString v, r;
                if (compressorOut) *compressorOut = QStringLiteral("gzip");
                for (quint32 i = 0; i < count; ++i) {
                    const int e = int(i) * 16;
                    const quint32 tag = readBe32(body, e), type = readBe32(body, e + 4);
                    const int off = int(readBe32(body, e + 8));
                    const quint32 ecnt = readBe32(body, e + 12);
                    if ((type == 6 || type == 9) && off >= 0 && off < int(size)) {
                        const int s = store + off;
                        const int z = body.indexOf('\0', s);
                        if (z > s) {
                            const QString val = QString::fromUtf8(body.mid(s, z - s));
                            if (tag == 1000) pkg = val;
                            else if (tag == 1001) v = val;
                            else if (tag == 1002) r = val;
                            else if (tag == 1022) arch = val;
                            else if (tag == 1125 && compressorOut) *compressorOut = val;
                        }
                    } else if (((reqs && tag == 1049) || (recommends && tag == 5046)) && type == 8 && off >= 0 && off < int(size)) {
                        QStringList *dstList = (tag == 1049) ? reqs : recommends;
                        int s = store + off;
                        for (quint32 k = 0; k < ecnt && s < body.size(); ++k) {
                            const int z = body.indexOf('\0', s);
                            if (z < 0 || z >= body.size()) break;
                            const QString req = QString::fromUtf8(body.mid(s, z - s));
                            if (!req.isEmpty() && !req.startsWith("rpmlib(")) dstList->append(req);
                            s = z + 1;
                        }
                    }
                }
                if (!v.isEmpty()) ver = r.isEmpty() ? v : (v + "-" + r);
            }
            return end;
        };
        const qint64 sigEnd = readHeader(96, false, "sig");
        if (sigEnd < 0) return fail(reasonOut ? *reasonOut : "sig-fail");
        const qint64 payload = readHeader((sigEnd + 7) & ~qint64(7), true, "main");
        if (payload < 0) return fail(reasonOut ? *reasonOut : "main-fail");
        if (!validId(pkg) || ver.isEmpty())
            return fail(QString("bad-meta=pkg:%1,ver:%2,arch:%3").arg(pkg, ver, arch));
        if (payloadOffOut) *payloadOffOut = payload;
        return true;
    }

    static bool unpackRpmFileInto(const QString &workDir, const QString &rpmPath, const QString &stageRoot,
                                  QStringList &bins, QStringList &desktops, QString &err) {
        QString pkg, ver, arch, compressor;
        qint64 payloadOff = 0;
        if (!readRpmHeaderFromFile(rpmPath, pkg, ver, arch, &compressor, &payloadOff)) {
            err = "Invalid RPM header";
            return false;
        }
        int pipefd[2] = {-1, -1};
        if (::pipe(pipefd) != 0) {
            err = "Failed to create decompression pipe";
            return false;
        }
        const std::string ldPath = (workDir + "/ld-linux-aarch64.so.1").toStdString();
        const std::string rpmdecPath = (workDir + "/rpmdec").toStdString();
        const std::string compStr = compressor.toStdString();
        const std::string rpmStr = rpmPath.toStdString();
        const std::string offStr = QString::number(payloadOff).toStdString();
        char *argv[] = {
            const_cast<char *>(ldPath.c_str()),
            const_cast<char *>("--inhibit-cache"),
            const_cast<char *>(rpmdecPath.c_str()),
            const_cast<char *>(compStr.c_str()),
            const_cast<char *>(rpmStr.c_str()),
            const_cast<char *>(offStr.c_str()),
            nullptr
        };
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addclose(&fa, pipefd[0]);
        posix_spawn_file_actions_adddup2(&fa, pipefd[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&fa, pipefd[1]);
        pid_t pid = -1;
        const int rc = ::posix_spawn(&pid, ldPath.c_str(), &fa, nullptr, argv, environ);
        posix_spawn_file_actions_destroy(&fa);
        ::close(pipefd[1]);
        if (rc != 0 || pid <= 0) {
            ::close(pipefd[0]);
            err = "Failed to spawn rpmdec (" + compressor + ")";
            return false;
        }
        const bool extracted = extractCpioFd(pipefd[0], stageRoot, bins, desktops, err);
        if (extracted) {
            char drain[4096];
            while (true) {
                const ssize_t n = ::read(pipefd[0], drain, sizeof(drain));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
            }
        }
        ::close(pipefd[0]);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (!extracted) return false;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            err = "Failed to decompress RPM (" + compressor + ")";
            return false;
        }
        return true;
    }

    bool unpackRpmInto(const QByteArray &rpm, const QString &stageRoot, QStringList &bins, QStringList &desktops, QString &err) {
        if (rpm.size() < 112 || readBe32(rpm, 0) != 0xedabeedb) { err = "Invalid RPM lead"; return false; }
        auto hdrEnd = [&](int start, QString *comp) -> int {
            if (start < 0 || start + 16 > rpm.size() || readBe32(rpm, start) != 0x8eade801 || readBe32(rpm, start + 4) != 0)
                return -1;
            const quint32 count = readBe32(rpm, start + 8), size = readBe32(rpm, start + 12);
            const qint64 store = qint64(start) + 16 + qint64(count) * 16;
            const qint64 end = store + size;
            if (end > rpm.size()) return -1;
            if (comp) {
                for (quint32 i = 0; i < count; ++i) {
                    const int e = start + 16 + int(i) * 16;
                    if (readBe32(rpm, e) == 1125 && readBe32(rpm, e + 4) == 6) {
                        const int off = int(readBe32(rpm, e + 8));
                        if (off >= 0 && off < int(size)) {
                            const int s = int(store) + off;
                            int z = rpm.indexOf('\0', s);
                            if (z > s) *comp = QString::fromLatin1(rpm.mid(s, z - s));
                        }
                    }
                }
            }
            return int(end);
        };
        const int sigEnd = hdrEnd(96, nullptr);
        if (sigEnd < 0) { err = "Bad RPM signature header"; return false; }
        QString compressor = "gzip";
        const int payload = hdrEnd((sigEnd + 7) & ~7, &compressor);
        if (payload < 0) { err = "Bad RPM main header"; return false; }
        static quint64 cpioSeq = 0;
        const QString cpioPath = cacheDir() + "/cpio-" + QString::number(quint64(QDateTime::currentMSecsSinceEpoch()))
                               + "-" + QString::number(++cpioSeq) + ".cpio";
        struct AutoRemove {
            QString p;
            ~AutoRemove() { if (!p.isEmpty()) QFile::remove(p); }
        } cleanup{cpioPath};
        if (!decompressToFile(compressor, rpm.constData() + payload, rpm.size() - payload, cpioPath)) {
            err = "Failed to decompress RPM (" + compressor + ")";
            return false;
        }
        const int fd = ::open(cpioPath.toUtf8().constData(), O_RDONLY);
        if (fd < 0) { err = "Cannot open decompressed CPIO"; return false; }
        const bool ok = extractCpioFd(fd, stageRoot, bins, desktops, err);
        ::close(fd);
        return ok;
    }

    static QMap<QString, QString> parseDesktop(const QString &path) {
        QMap<QString, QString> props;
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return props;
        bool inEntry = false;
        while (!f.atEnd()) {
            const QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (line.isEmpty() || line.startsWith('#')) continue;
            if (line.startsWith('[')) { inEntry = (line == "[Desktop Entry]"); continue; }
            if (!inEntry) continue;
            const int eq = line.indexOf('=');
            if (eq > 0) {
                const QString k = line.left(eq).trimmed();
                if (!props.contains(k)) props[k] = line.mid(eq + 1).trimmed();
            }
        }
        return props;
    }

    static void updateApplicationsTsv(const QString &appId, const QString &pkgName,
                                      const QString &ver, const QString &arch, bool removeOnly) {
        const QString path = "usr/share/sailfish-native/applications.tsv";
        QStringList lines;
        QFile rf(path);
        if (rf.open(QIODevice::ReadOnly)) {
            while (!rf.atEnd()) {
                const QString line = QString::fromLatin1(rf.readLine()).trimmed();
                if (line.isEmpty()) continue;
                const auto cols = line.split('\t');
                if (cols.size() >= 2 && (cols[0] == appId || (!pkgName.isEmpty() && cols[1] == pkgName)))
                    continue;
                lines.append(line);
            }
            rf.close();
        }
        if (!removeOnly)
            lines.append(appId + "\t" + pkgName + "\t" + ver + "\t" + arch);
        const QString tmpPath = path + ".tmp";
        QFile wf(tmpPath);
        if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            wf.write((lines.join("\n") + "\n").toLatin1());
            wf.flush();
            wf.close();
            ::rename(tmpPath.toUtf8().constData(), path.toUtf8().constData());
        }
    }

    static bool readRpmHeaderTags(const QByteArray &rpm, QString &pkg, QString &ver, QString &arch,
                                  QStringList *reqs = nullptr, QStringList *recommends = nullptr) {
        if (rpm.size() < 112 || readBe32(rpm, 0) != 0xedabeedb) return false;
        auto hdrEnd = [&](int start, bool parse) -> int {
            if (start < 0 || start + 16 > rpm.size() || readBe32(rpm, start) != 0x8eade801 || readBe32(rpm, start + 4) != 0)
                return -1;
            const quint32 count = readBe32(rpm, start + 8), size = readBe32(rpm, start + 12);
            const qint64 store = qint64(start) + 16 + qint64(count) * 16;
            const qint64 end = store + size;
            if (end > rpm.size()) return -1;
            if (parse) {
                QString v, r;
                for (quint32 i = 0; i < count; ++i) {
                    const int e = start + 16 + int(i) * 16;
                    const quint32 tag = readBe32(rpm, e), type = readBe32(rpm, e + 4);
                    const int off = int(readBe32(rpm, e + 8));
                    const quint32 ecnt = readBe32(rpm, e + 12);
                    if ((type == 6 || type == 9) && off >= 0 && off < int(size)) {
                        const int s = int(store) + off;
                        const int z = rpm.indexOf('\0', s);
                        if (z > s) {
                            const QString val = QString::fromUtf8(rpm.mid(s, z - s));
                            if (tag == 1000) pkg = val;
                            else if (tag == 1001) v = val;
                            else if (tag == 1002) r = val;
                            else if (tag == 1022) arch = val;
                        }
                    } else if (((reqs && tag == 1049) || (recommends && tag == 5046)) && type == 8 && off >= 0 && off < int(size)) {
                        QStringList *dstList = (tag == 1049) ? reqs : recommends;
                        int s = int(store) + off;
                        for (quint32 k = 0; k < ecnt && s < int(end); ++k) {
                            const int z = rpm.indexOf('\0', s);
                            if (z < 0 || z >= int(end)) break;
                            const QString req = QString::fromUtf8(rpm.mid(s, z - s));
                            if (!req.isEmpty() && !req.startsWith("rpmlib(")) dstList->append(req);
                            s = z + 1;
                        }
                    }
                }
                if (!v.isEmpty()) ver = r.isEmpty() ? v : (v + "-" + r);
            }
            return int(end);
        };
        const int sigEnd = hdrEnd(96, false);
        return sigEnd >= 0 && hdrEnd((sigEnd + 7) & ~7, true) >= 0 && validId(pkg) && !ver.isEmpty();
    }

    void emitPercentage(const QString &path, quint32 pct) {
        QVariantMap changed;
        changed.insert("Percentage", pct);
        auto sig = QDBusMessage::createSignal(path, "org.freedesktop.DBus.Properties", "PropertiesChanged");
        sig << transaction << changed << QStringList{};
        busConn.send(sig);
    }

    bool commitStagedInstall(const QString &txPath, const QString &storeDir, const QString &stage,
                             const QString &mainPkg, const QString &ver, const QString &arch,
                             const QString &summary, const QString &mainId,
                             const QStringList &bins, const QStringList &desktops,
                             const QStringList &reqs = {}, bool reqsVerified = true) {
        const QString stageRoot = stage + "/root";
        QString err;
        if (desktops.isEmpty()) {
            // Library or resource-only RPM: install shared libs / QML modules / usr/share / opt files directly.
            const QString dest = storeDir + "/" + mainPkg;
            QDir(dest).removeRecursively();
            if (!QDir().rename(stage, dest)) {
                QDir(stage).removeRecursively();
                failTx(txPath, PK_ERR_INTERNAL, "Failed to commit library package");
                return false;
            }
            bindSharedTreeToWork(dest + "/root");
            QFile lm(dest + "/libmeta.tsv");
            if (lm.open(QIODevice::WriteOnly | QIODevice::Truncate))
                lm.write((mainPkg + "\t" + ver + "\t" + arch + "\n").toUtf8());
            saveAppReqsFile(dest, reqs, reqsVerified);
            packages[mainPkg] = mainPkg + ";" + ver + ";" + arch + ";installed";
            pkgToApp[mainPkg] = mainPkg;
            updateApplicationsTsv(mainPkg, mainPkg, ver, arch, false);
            emitPercentage(txPath, 100);
            emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_INSTALL, quint32(100)});
            emitSignal(txPath, "Package", {PK_INFO_INSTALLED, packages[mainPkg], summary});
            finishTx(txPath, PK_EXIT_SUCCESS);
            fprintf(stderr, "SFOS_PK_INSTALLED_LIB=%s\n", qPrintable(mainPkg));
            return true;
        }
        QString appId = desktops.contains(mainPkg) ? mainPkg : desktops.first();
        const auto props = parseDesktop(stageRoot + "/usr/share/applications/" + appId + ".desktop");
        const QString execLine = props.value("Exec");
        QString displayName = props.value("Name", appId);
        displayName.replace('\t', ' ');
        QString iconName = props.value("Icon", appId);
        iconName.replace('\t', ' ');
        QString mode, execTarget;
        for (const QString &tok : execLine.split(QRegularExpression("\\s+"), QString::SkipEmptyParts)) {
            if (tok.startsWith('-') || tok.startsWith('%')) continue;
            const QString base = tok.contains('/') ? tok.mid(tok.lastIndexOf('/') + 1) : tok;
            if (bins.contains(base)) { mode = "elf"; execTarget = "usr/bin/" + base; break; }
        }
        if (mode.isEmpty() && bins.contains(appId)) { mode = "elf"; execTarget = "usr/bin/" + appId; }
        if (mode.isEmpty() && bins.contains(mainPkg)) { mode = "elf"; execTarget = "usr/bin/" + mainPkg; }
        if (mode.isEmpty() && bins.size() == 1) { mode = "elf"; execTarget = "usr/bin/" + bins.first(); }
        if (mode.isEmpty()) {
            const QStringList roots = (mainPkg == appId) ? QStringList{appId} : QStringList{appId, mainPkg};
            for (const QString &baseId : roots) {
                const QString qml1 = "usr/share/" + baseId + "/qml/" + baseId + ".qml";
                const QString qml2 = "usr/share/" + baseId + "/qml/main.qml";
                if (QFileInfo(stageRoot + "/" + qml1).isFile()) { mode = "qml"; execTarget = qml1; break; }
                if (QFileInfo(stageRoot + "/" + qml2).isFile()) { mode = "qml"; execTarget = qml2; break; }
                const QString qmlDir = stageRoot + "/usr/share/" + baseId + "/qml";
                const auto qmls = QDir(qmlDir).entryList({"*.qml"}, QDir::Files);
                if (!qmls.isEmpty()) { mode = "qml"; execTarget = "usr/share/" + baseId + "/qml/" + qmls.first(); break; }
            }
        }
        if (mode.isEmpty()) {
            for (const QString &tok : execLine.split(QRegularExpression("\\s+"), QString::SkipEmptyParts)) {
                if (tok.startsWith('-') || tok.startsWith('%')) continue;
                const QString base = tok.contains('/') ? tok.mid(tok.lastIndexOf('/') + 1) : tok;
                if (QFileInfo(stageRoot + "/usr/bin/" + base).isFile()) { mode = "elf"; execTarget = "usr/bin/" + base; break; }
            }
        }
        if (mode.isEmpty()) {
            QDir(stage).removeRecursively();
            failTx(txPath, PK_ERR_INTERNAL, "No runnable ARM64 ELF or QML entry in RPM");
            return false;
        }
        QFile meta(stage + "/meta.tsv");
        const QByteArray metaLine = (appId + "\t" + mainPkg + "\t" + ver + "\t" + arch + "\t"
                                     + mode + "\t" + execTarget + "\t" + displayName + "\t" + iconName + "\n").toUtf8();
        if (!meta.open(QIODevice::WriteOnly | QIODevice::Truncate) || meta.write(metaLine) != metaLine.size()) {
            QDir(stage).removeRecursively();
            failTx(txPath, PK_ERR_INTERNAL, "Failed to write metadata");
            return false;
        }
        meta.close();
        const QString dest = storeDir + "/" + appId;
        QDir(dest).removeRecursively();
        if (!QDir().rename(stage, dest)) {
            QDir(stage).removeRecursively();
            failTx(txPath, PK_ERR_INTERNAL, "Failed to commit app directory");
            return false;
        }
        saveAppReqsFile(dest, reqs, reqsVerified);
        if (!hotBindInstalledApp(appId, mainPkg, ver, arch, mode, execTarget, iconName, dest + "/root", err)) {
            failTx(txPath, PK_ERR_INTERNAL, err);
            return false;
        }
        emitPercentage(txPath, 100);
        emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_INSTALL, quint32(100)});
        emitSignal(txPath, "Package", {PK_INFO_INSTALLED, packages[mainPkg], summary});
        finishTx(txPath, PK_EXIT_SUCCESS);
        return true;
    }

    bool installRpmBuffers(const QString &txPath, const QString &mainPkg, const QString &ver, const QString &arch,
                           const QString &summary, const QString &mainId, const QList<QByteArray> &rpms,
                           const QStringList &reqs = {}, bool reqsVerified = true) {
        const QString storeDir = QDir::homePath() + "/local-apps";
        const QString stage = storeDir + "/.stage-pk-" + QString::number(quint64(QDateTime::currentMSecsSinceEpoch()));
        const QString stageRoot = stage + "/root";
        QDir().mkpath(stageRoot);
        QStringList bins, desktops;
        QString err;
        for (const auto &rpm : rpms) {
            if (!unpackRpmInto(rpm, stageRoot, bins, desktops, err)) {
                QDir(stage).removeRecursively();
                failTx(txPath, PK_ERR_INTERNAL, err);
                return false;
            }
        }
        return commitStagedInstall(txPath, storeDir, stage, mainPkg, ver, arch, summary, mainId, bins, desktops, reqs, reqsVerified);
    }

    void installRpmFilesAsync(const QString &txPath, const QString &mainPkg, const QString &ver, const QString &arch,
                              const QString &summary, const QString &mainId, const QStringList &filePaths,
                              const QStringList &reqs = {}, bool reqsVerified = true) {
        const QString storeDir = QDir::homePath() + "/local-apps";
        const QString stage = storeDir + "/.stage-pk-" + QString::number(quint64(QDateTime::currentMSecsSinceEpoch()));
        const QString stageRoot = stage + "/root";
        const QString workDir = QDir::currentPath();
        QDir().mkpath(stageRoot);
        struct ExtractState {
            std::atomic<bool> done{false};
            bool ok = false;
            QString err;
            QStringList bins;
            QStringList desktops;
        };
        auto st = std::make_shared<ExtractState>();
        std::thread([workDir, filePaths, stageRoot, st]() {
            bool allOk = true;
            for (const QString &fp : filePaths) {
                if (!unpackRpmFileInto(workDir, fp, stageRoot, st->bins, st->desktops, st->err)) {
                    allOk = false;
                    break;
                }
            }
            st->ok = allOk;
            st->done.store(true, std::memory_order_release);
        }).detach();
        auto *poll = new QTimer(this);
        poll->setInterval(50);
        connect(poll, &QTimer::timeout, this,
                [this, poll, st, txPath, storeDir, stage, mainPkg, ver, arch, summary, mainId, reqs, reqsVerified]() {
            if (!st->done.load(std::memory_order_acquire)) return;
            poll->stop();
            poll->deleteLater();
            if (!st->ok) {
                QDir(stage).removeRecursively();
                failTx(txPath, PK_ERR_INTERNAL, st->err);
                return;
            }
            commitStagedInstall(txPath, storeDir, stage, mainPkg, ver, arch, summary, mainId,
                                st->bins, st->desktops, reqs, reqsVerified);
        });
        poll->start();
    }

    static QString relocateQmlText(const QString &work, const QString &dst, const QString &qmlBase, const QString &qml) {
        static const QRegularExpression localImport("(?m)^(\\s*import\\s+)\"([^\"]+)\"");
        static const QRegularExpression pragmaRe("(?m)^\\s*pragma\\s+[^\\r\\n]+\\r?\\n?");
        QString out;
        int last = 0;
        auto mi = localImport.globalMatch(qml);
        while (mi.hasNext()) {
            const auto m = mi.next();
            out += qml.mid(last, m.capturedStart() - last);
            const QString rawImp = m.captured(2);
            if (rawImp.startsWith("file:///usr/") || rawImp.startsWith("file:///etc/")) {
                const QString absPath = QDir::cleanPath(work + rawImp.mid(7));
                out += m.captured(1) + "\"" + QUrl::fromLocalFile(absPath).toEncoded() + "\"";
            } else if (rawImp.startsWith("file:/usr/") || rawImp.startsWith("file:/etc/")) {
                const QString absPath = QDir::cleanPath(work + rawImp.mid(5));
                out += m.captured(1) + "\"" + QUrl::fromLocalFile(absPath).toEncoded() + "\"";
            } else if (rawImp.startsWith("/usr/") || rawImp.startsWith("/etc/")) {
                const QString absPath = QDir::cleanPath(work + rawImp);
                out += m.captured(1) + "\"" + QUrl::fromLocalFile(absPath).toEncoded() + "\"";
            } else if (rawImp.contains("://") || rawImp.startsWith("file:") || rawImp.startsWith("qrc:") || rawImp.startsWith('/')) {
                out += m.captured(0);
            } else {
                const QString target = QDir::cleanPath(QFileInfo(dst).absolutePath() + "/" + rawImp);
                if (target.startsWith(qmlBase))
                    out += m.captured(1) + "\"" + QUrl::fromLocalFile(target).toEncoded() + "\"";
                else
                    out += m.captured(0);
            }
            last = m.capturedEnd();
        }
        out += qml.mid(last);
        const QString header = "import \"" + QUrl::fromLocalFile(QFileInfo(dst).absolutePath()).toEncoded() + "\"\n";
        int insertPos = 0;
        auto pi = pragmaRe.globalMatch(out);
        while (pi.hasNext()) insertPos = pi.next().capturedEnd();
        return insertPos > 0 ? (out.left(insertPos) + header + out.mid(insertPos)) : (header + out);
    }

    static void ensureRealDir(const QString &root, const QString &dir) {
        const QString normRoot = QDir::cleanPath(root);
        const QString normDir = QDir::cleanPath(dir);
        if (!normDir.startsWith(normRoot + "/")) {
            QDir().mkpath(normDir);
            return;
        }
        QString cur = normRoot;
        const QStringList parts = normDir.mid(normRoot.size() + 1).split('/', QString::SkipEmptyParts);
        for (const QString &part : parts) {
            cur += "/" + part;
            struct stat st{};
            if (::lstat(cur.toUtf8().constData(), &st) == 0) {
                if (S_ISLNK(st.st_mode)) {
                    const QString target = QFileInfo(cur).canonicalFilePath();
                    ::unlink(cur.toUtf8().constData());
                    QDir().mkdir(cur);
                    if (!target.isEmpty() && QFileInfo(target).isDir()) {
                        for (const auto &child : QDir(target).entryInfoList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot)) {
                            const QString dst = cur + "/" + child.fileName();
                            if (::lstat(dst.toUtf8().constData(), &st) != 0)
                                ::symlink(child.absoluteFilePath().toUtf8().constData(), dst.toUtf8().constData());
                        }
                    }
                }
            } else {
                QDir().mkdir(cur);
            }
        }
    }

    static void syncMaliitHandlerLinks(const QString &work) {
        const QString jollaDir = work + "/usr/share/maliit/plugins/com/jolla";
        const QString layoutsDir = jollaDir + "/layouts";
        const QString handlersDir = jollaDir + "/handlers";
        if (!QDir(layoutsDir).exists()) return;
        for (const auto &fi : QDir(layoutsDir).entryInfoList({"*.conf"}, QDir::Files | QDir::Readable)) {
            QFile f(fi.absoluteFilePath());
            if (!f.open(QIODevice::ReadOnly)) continue;
            while (!f.atEnd()) {
                const QString line = QString::fromUtf8(f.readLine()).trimmed();
                if (!line.startsWith("handler=")) continue;
                const QString h = line.mid(8).trimmed();
                if (h.isEmpty() || h.contains('/') || h.contains("..")) continue;
                const QString hDst = handlersDir + "/" + h;
                struct stat st{};
                if (::lstat(hDst.toUtf8().constData(), &st) == 0) continue;
                if (QFileInfo::exists(jollaDir + "/" + h)) {
                    ensureRealDir(work, handlersDir);
                    const QByteArray relTarget = ("../" + h).toUtf8();
                    ::symlink(relTarget.constData(), hDst.toUtf8().constData());
                }
            }
        }
    }

    bool hotBindInstalledApp(const QString &appId, const QString &pkgName, const QString &ver, const QString &arch,
                             const QString &mode, const QString &execTarget, const QString &iconName,
                             const QString &appRoot, QString &err) {
        const QString work = QDir::currentPath();
        bool touchedKeyboard = false;
        // 1. Bind usr/share/ (relocating relative & file:///usr/ QML imports inside usr/share/<appId>/).
        const QString srcShare = appRoot + "/usr/share";
        if (QDir(srcShare).exists()) {
            const QString qmlAppRoot = work + "/usr/share/" + appId;
            QDirIterator it(srcShare, QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                const QString src = it.next();
                const QString rel = QDir(appRoot).relativeFilePath(src);
                if (rel.startsWith("usr/share/maliit/")) touchedKeyboard = true;
                const QString dst = work + "/" + rel;
                ensureRealDir(work, QFileInfo(dst).absolutePath());
                const QString qmlBase = rel.endsWith(".qml")
                    ? (rel.startsWith("usr/share/" + appId + "/") ? qmlAppRoot
                       : rel.startsWith("usr/share/maliit/plugins/") ? (work + "/usr/share/maliit/plugins")
                       : rel.startsWith("usr/share/jolla-settings/") ? (work + "/usr/share/jolla-settings")
                       : rel.startsWith("usr/share/nemo-transferengine/") ? (work + "/usr/share/nemo-transferengine")
                       : QString())
                    : QString();
                if (QFileInfo(src).isSymLink()) {
                    char targetBuf[4096];
                    const ssize_t targetLen = ::readlink(src.toUtf8().constData(), targetBuf, sizeof(targetBuf) - 1);
                    if (targetLen > 0) {
                        targetBuf[targetLen] = '\0';
                        QFile::remove(dst);
                        ::symlink(targetBuf, dst.toUtf8().constData());
                        continue;
                    }
                }
                if (!qmlBase.isEmpty()) {
                    QFile f(src);
                    if (!f.open(QIODevice::ReadOnly)) continue;
                    const QString finalQml = relocateQmlText(work, dst, qmlBase, QString::fromUtf8(f.readAll()));
                    QFile::remove(dst);
                    QFile wf(dst);
                    if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) wf.write(finalQml.toUtf8());
                } else if (rel == "usr/share/applications/" + appId + ".desktop") {
                    QFile::remove(dst);
                    QFile::copy(src, dst);
                } else if (rel.startsWith("usr/share/applications/") && rel.endsWith(".desktop")) {
                    continue;
                } else {
                    const QFileInfo dstInfo(dst);
                    if (dstInfo.exists() && !(dstInfo.isSymLink() && dstInfo.symLinkTarget().contains("/local-apps/")))
                        continue;
                    QFile::remove(dst);
                    ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
                    // Harbour convention: expose private shared libs under usr/share/<app>/lib/*.so* in local-libs/<appId>.
                    if (rel.contains("/lib/") && QFileInfo(src).fileName().contains(".so")) {
                        const QString fn = QFileInfo(src).fileName();
                        const QString appLibDir = work + "/local-libs/" + appId;
                        QDir().mkpath(appLibDir);
                        if (!QFileInfo(src).isSymLink()) ::chmod(src.toUtf8().constData(), 0755);
                        const QString libDst = appLibDir + "/" + fn;
                        QFile::remove(libDst);
                        ::symlink(src.toUtf8().constData(), libDst.toUtf8().constData());
                        if (!QFileInfo::exists(work + "/" + fn)) {
                            QFile::remove(work + "/" + fn);
                            ::symlink(src.toUtf8().constData(), (work + "/" + fn).toUtf8().constData());
                        }
                    }
                }
            }
        }
        // 2. Bind shared libraries into local-libs/<appId> and Qt5 QML/plugins into work/usr/lib64/qt5/.
        for (const QString &libName : {"usr/lib64", "usr/lib"}) {
            const QString srcLib = appRoot + "/" + libName;
            if (!QDir(srcLib).exists()) continue;
            const QString dstLib = work + "/local-libs/" + appId;
            QDir().mkpath(dstLib);
            for (const auto &fi : QDir(srcLib).entryInfoList(QDir::Files | QDir::System | QDir::NoDotAndDotDot)) {
                const QString dst = dstLib + "/" + fi.fileName();
                QFile::remove(dst);
                ::symlink(fi.absoluteFilePath().toUtf8().constData(), dst.toUtf8().constData());
                if (fi.fileName().contains(".so") && !QFileInfo::exists(work + "/" + fi.fileName())) {
                    QFile::remove(work + "/" + fi.fileName());
                    ::symlink(fi.absoluteFilePath().toUtf8().constData(), (work + "/" + fi.fileName()).toUtf8().constData());
                }
            }
            for (const auto &subInfo : QDir(srcLib).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                const QString dn = subInfo.fileName();
                if (dn == ".build-id" || dn == "pkgconfig" || dn == "cmake") continue;
                const bool privateLibDir = !(dn == "qt5" || dn == "gstreamer-1.0" || dn == "maliit"
                        || dn == "python3.11" || dn == "gio" || dn == "gdk-pixbuf-2.0"
                        || dn == "girepository-1.0" || dn == "mozembedlite" || dn == "systemd"
                        || dn.startsWith("xulrunner"));
                QDirIterator it(subInfo.absoluteFilePath(), QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
                while (it.hasNext()) {
                    const QString src = it.next();
                    const QString rel = QDir(srcLib).relativeFilePath(src);
                    const QString dst = work + "/usr/lib64/" + rel;
                    const QFileInfo dstInfo(dst);
                    if (!dstInfo.exists() || (dstInfo.isSymLink() && dstInfo.symLinkTarget().contains("/local-apps/"))) {
                        QDir().mkpath(QFileInfo(dst).absolutePath());
                        QFile::remove(dst);
                        ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
                    }
                    if (privateLibDir) {
                        const QString fn = QFileInfo(src).fileName();
                        if (fn.contains(".so")) {
                            const QString appLibDst = dstLib + "/" + fn;
                            QFile::remove(appLibDst);
                            ::symlink(src.toUtf8().constData(), appLibDst.toUtf8().constData());
                            if (!QFileInfo::exists(work + "/" + fn)) {
                                QFile::remove(work + "/" + fn);
                                ::symlink(src.toUtf8().constData(), (work + "/" + fn).toUtf8().constData());
                            }
                        }
                    }
                }
            }
        }
        // 2b. Bind bundled helper executables under usr/libexec/ (e.g. musicfox-daemon) and ensure +x.
        const QString srcLibexec = appRoot + "/usr/libexec";
        if (QDir(srcLibexec).exists()) {
            QDirIterator it(srcLibexec, QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                const QString src = it.next();
                const QString rel = QDir(appRoot).relativeFilePath(src);
                const QString dst = work + "/" + rel;
                QDir().mkpath(QFileInfo(dst).absolutePath());
                QFile::remove(dst);
                if (!QFileInfo(src).isSymLink()) ::chmod(src.toUtf8().constData(), 0755);
                ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
            }
        }
        const QString srcOpt = appRoot + "/opt";
        if (QDir(srcOpt).exists()) {
            QDir().mkpath(work + "/opt");
            linkOptTree(srcOpt, work + "/opt");
        }
        // 3. Bind icon into Silica theme directory.
        const QString iconBase = iconName.isEmpty() ? appId : iconName;
        for (const QString &sz : {"172x172", "256x256", "128x128", "108x108", "86x86"}) {
            for (const QString &ext : {".png", ".svg"}) {
                const QString cand = work + "/usr/share/icons/hicolor/" + sz + "/apps/" + iconBase + ext;
                if (QFileInfo::exists(cand)) {
                    const QString themeIcon = work + "/usr/share/themes/sailfish-default/silica/z2.0/icons/" + iconBase + ext;
                    QDir().mkpath(QFileInfo(themeIcon).absolutePath());
                    QFile::remove(themeIcon);
                    ::symlink(cand.toUtf8().constData(), themeIcon.toUtf8().constData());
                    goto iconDone;
                }
            }
        }
        iconDone:
        // 4. Bind executable symlink and register hot local app in supervisor.
        const QString exeTarget = mode == "elf" ? (appRoot + "/" + execTarget) : (work + "/quick");
        const QString binLink = work + "/" + appId;
        QFile::remove(binLink);
        if (::symlink(exeTarget.toUtf8().constData(), binLink.toUtf8().constData()) != 0) {
            err = "Failed to link executable";
            return false;
        }
        if (!registerHotLocalApp(appId, mode, execTarget)) {
            err = "Failed to register desktop entry";
            return false;
        }
        packages[pkgName] = pkgName + ";" + ver + ";" + arch + ";installed";
        pkgToApp[pkgName] = appId;
        installedFiles[pkgName] = QStringList{"/usr/share/applications/" + appId + ".desktop"};
        updateApplicationsTsv(appId, pkgName, ver, arch, false);
        SessionBus::syncInstalledDbusServices(true);
        if (touchedKeyboard) {
            syncMaliitHandlerLinks(work);
            restartMaliitKeyboard();
        }
        fprintf(stderr, "SFOS_PK_INSTALLED=%s app=%s mode=%s\n", qPrintable(pkgName), qPrintable(appId), qPrintable(mode));
        return true;
    }

    void runInstallPlan(const QString &txPath, const QString &mainPkg, const QStringList &plan) {
        const auto mp = repoByName[mainPkg];
        const QString mainId = mp.name + ";" + mp.version + ";" + mp.arch + ";" + mp.repo;
        QStringList depPlan;
        for (const QString &p : plan) {
            if (p != mainPkg) depPlan.append(p);
        }
        auto downloadMain = [this, txPath, mainPkg, mp, mainId](int, const QStringList &failedDeps) {
            emitPercentage(txPath, 75);
            emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_DOWNLOAD, quint32(75)});
            auto fetchMain = [this, txPath, mainPkg, mp, mainId, failedDeps]() {
                auto *reply = net.get(makeRequest(mp.baseUrl + mp.href + mp.query, mp.useStoreAuth));
                connect(reply, &QNetworkReply::finished, this, [this, reply, txPath, mainPkg, mp, mainId, failedDeps]() {
                    reply->deleteLater();
                    if (reply->error() != QNetworkReply::NoError) {
                        failTx(txPath, PK_ERR_NO_NETWORK, reply->errorString());
                        return;
                    }
                    const QByteArray body = reply->readAll();
                    if (body.size() < 112 || body.size() > 256 * 1024 * 1024) {
                        failTx(txPath, PK_ERR_INTERNAL, "RPM download invalid or too large");
                        return;
                    }
                    emitPercentage(txPath, 90);
                    emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_INSTALL, quint32(90)});
                    QStringList rpmReqs = mp.requiresList + mp.recommendsList;
                    QString p, v, a;
                    readRpmHeaderTags(body, p, v, a, &rpmReqs, &rpmReqs);
                    rpmReqs.removeDuplicates();
                    installRpmBuffers(txPath, mainPkg, mp.version, mp.arch, mp.summary, mainId,
                                      {body}, rpmReqs, failedDeps.isEmpty());
                });
            };
            if (mp.useStoreAuth) {
                acquireStoreAuth(false, [this, txPath, fetchMain](bool ok) {
                    if (!ok) { failTx(txPath, PK_ERR_NO_NETWORK, "Store credentials unavailable"); return; }
                    fetchMain();
                });
            } else {
                fetchMain();
            }
        };
        if (depPlan.isEmpty()) downloadMain(0, {});
        else installSharedDeps(depPlan, txPath, mainId, downloadMain);
    }

public:
    explicit InstalledApps(QObject *parent) : QDBusVirtualObject(parent) {}

    static void linkOptTree(const QString &srcDir, const QString &dstDir) {
        QDir().mkpath(dstDir);
        for (const auto &fi : QDir(srcDir).entryInfoList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot)) {
            const QString src = fi.absoluteFilePath();
            const QString dst = dstDir + "/" + fi.fileName();
            struct stat st;
            if (::lstat(dst.toUtf8().constData(), &st) != 0) {
                ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
                continue;
            }
            if (fi.isDir() && !fi.isSymLink()) {
                if (S_ISLNK(st.st_mode)) {
                    const QString prev = QFileInfo(dst).symLinkTarget();
                    if (prev == src) continue;
                    if (QFileInfo(prev).isDir()) {
                        ::unlink(dst.toUtf8().constData());
                        QDir().mkpath(dst);
                        for (const auto &pfi : QDir(prev).entryInfoList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot)) {
                            const QString pdst = dst + "/" + pfi.fileName();
                            ::symlink(pfi.absoluteFilePath().toUtf8().constData(), pdst.toUtf8().constData());
                        }
                        linkOptTree(src, dst);
                    }
                } else if (S_ISDIR(st.st_mode)) {
                    linkOptTree(src, dst);
                }
            }
        }
    }

    void bindSharedTreeToWork(const QString &sharedRoot) {
        const QString work = QDir::currentPath();
        for (const QString &libName : {"usr/lib64", "usr/lib"}) {
            const QString srcLib = sharedRoot + "/" + libName;
            if (!QDir(srcLib).exists()) continue;
            for (const auto &fi : QDir(srcLib).entryInfoList(QDir::Files | QDir::System | QDir::NoDotAndDotDot)) {
                const QString dst = work + "/" + fi.fileName();
                if (QFileInfo::exists(dst)) continue;
                QFile::remove(dst);
                ::symlink(fi.absoluteFilePath().toUtf8().constData(), dst.toUtf8().constData());
            }
            for (const auto &subInfo : QDir(srcLib).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
                const QString dn = subInfo.fileName();
                if (dn == ".build-id" || dn == "pkgconfig" || dn == "cmake") continue;
                const bool privateLibDir = !(dn == "qt5" || dn == "gstreamer-1.0" || dn == "maliit"
                        || dn == "python3.11" || dn == "gio" || dn == "gdk-pixbuf-2.0"
                        || dn == "girepository-1.0" || dn == "mozembedlite" || dn == "systemd"
                        || dn.startsWith("xulrunner"));
                QDirIterator it(subInfo.absoluteFilePath(), QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
                while (it.hasNext()) {
                    const QString src = it.next();
                    const QString rel = QDir(srcLib).relativeFilePath(src);
                    const QString dst = work + "/usr/lib64/" + rel;
                    const QFileInfo dstInfo(dst);
                    if (!dstInfo.exists() || (dstInfo.isSymLink() && dstInfo.symLinkTarget().contains("/local-apps/"))) {
                        QDir().mkpath(QFileInfo(dst).absolutePath());
                        QFile::remove(dst);
                        ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
                    }
                    if (privateLibDir) {
                        const QString fn = QFileInfo(src).fileName();
                        if (fn.contains(".so") && !QFileInfo::exists(work + "/" + fn)) {
                            QFile::remove(work + "/" + fn);
                            ::symlink(src.toUtf8().constData(), (work + "/" + fn).toUtf8().constData());
                        }
                    }
                }
            }
        }
        const QString srcBin = sharedRoot + "/usr/bin";
        if (QDir(srcBin).exists()) {
            QDir().mkpath(work + "/bin");
            for (const auto &fi : QDir(srcBin).entryInfoList(QDir::Files | QDir::System | QDir::NoDotAndDotDot)) {
                const QString src = fi.absoluteFilePath();
                const QString dst = work + "/bin/" + fi.fileName();
                if (!fi.isSymLink()) ::chmod(src.toUtf8().constData(), 0755);
                if (QFileInfo::exists(dst)) continue;
                QFile::remove(dst);
                ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
            }
        }
        const QString srcLibexec = sharedRoot + "/usr/libexec";
        if (QDir(srcLibexec).exists()) {
            QDirIterator it(srcLibexec, QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                const QString src = it.next();
                const QString rel = QDir(sharedRoot).relativeFilePath(src);
                const QString dst = work + "/" + rel;
                if (QFileInfo::exists(dst)) continue;
                QDir().mkpath(QFileInfo(dst).absolutePath());
                if (!QFileInfo(src).isSymLink()) ::chmod(src.toUtf8().constData(), 0755);
                QFile::remove(dst);
                ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
            }
        }
        const QString srcEtc = sharedRoot + "/etc";
        if (QDir(srcEtc).exists()) {
            QDirIterator it(srcEtc, QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                const QString src = it.next();
                const QString rel = QDir(sharedRoot).relativeFilePath(src);
                const QString dst = work + "/" + rel;
                if (QFileInfo::exists(dst)) continue;
                QDir().mkpath(QFileInfo(dst).absolutePath());
                QFile::remove(dst);
                ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
            }
        }
        bool touchedKeyboard = false;
        const QString srcShare = sharedRoot + "/usr/share";
        if (QDir(srcShare).exists()) {
            QDirIterator it(srcShare, QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                const QString src = it.next();
                const QString rel = QDir(sharedRoot).relativeFilePath(src);
                if (rel.startsWith("usr/share/applications/") && rel.endsWith(".desktop")) continue;
                if (rel.startsWith("usr/share/maliit/")) touchedKeyboard = true;
                const QString dst = work + "/" + rel;
                const QString qmlBase = rel.endsWith(".qml")
                    ? (rel.startsWith("usr/share/maliit/plugins/") ? (work + "/usr/share/maliit/plugins")
                       : rel.startsWith("usr/share/jolla-settings/") ? (work + "/usr/share/jolla-settings")
                       : rel.startsWith("usr/share/nemo-transferengine/") ? (work + "/usr/share/nemo-transferengine")
                       : QString())
                    : QString();
                if (QFileInfo(src).isSymLink()) {
                    char targetBuf[4096];
                    const ssize_t targetLen = ::readlink(src.toUtf8().constData(), targetBuf, sizeof(targetBuf) - 1);
                    if (targetLen > 0) {
                        targetBuf[targetLen] = '\0';
                        QDir().mkpath(QFileInfo(dst).absolutePath());
                        QFile::remove(dst);
                        ::symlink(targetBuf, dst.toUtf8().constData());
                        continue;
                    }
                }
                if (!qmlBase.isEmpty()) {
                    ensureRealDir(work, QFileInfo(dst).absolutePath());
                    QFile f(src);
                    if (!f.open(QIODevice::ReadOnly)) continue;
                    const QString finalQml = relocateQmlText(work, dst, qmlBase, QString::fromUtf8(f.readAll()));
                    QFile::remove(dst);
                    QFile wf(dst);
                    if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) wf.write(finalQml.toUtf8());
                } else {
                    if (QFileInfo::exists(dst)) continue;
                    ensureRealDir(work, QFileInfo(dst).absolutePath());
                    QFile::remove(dst);
                    ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
                }
            }
        }
        const QString srcOpt = sharedRoot + "/opt";
        if (QDir(srcOpt).exists()) {
            QDir().mkpath(work + "/opt");
            linkOptTree(srcOpt, work + "/opt");
        }
        SessionBus::syncInstalledDbusServices(true);
        if (touchedKeyboard) {
            syncMaliitHandlerLinks(work);
            restartMaliitKeyboard();
        }
    }

    void repairMissingLibs(const QString &appBinary, const QStringList &missingSonames, std::function<void()> onDone) {
        auto run = [this, appBinary, missingSonames, onDone](bool ok, const QString &) {
            if (!ok) { onDone(); return; }
            const QString appDir = QDir::homePath() + "/local-apps/" + appBinary;
            const QString sharedRoot = QDir::homePath() + "/local-apps/_shared-libs/root";
            QStringList plan;
            QSet<QString> seen;
            if (!appBinary.isEmpty()) seen.insert(appBinary);
            QStringList queue;
            // 1. Force-resolve every missing ELF soname even if previously recorded in sharedPkgs.
            for (const QString &so : missingSonames) {
                const QString target = resolveProvide(so);
                if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target)) {
                    seen.insert(target);
                    queue.append(target);
                }
            }
            // 2. Pull saved RPM Requires (e.g. Android-installed local RPMs, including QML/plugin deps).
            if (!appBinary.isEmpty()) {
                QFile rf(appDir + "/reqs.txt");
                if (rf.open(QIODevice::ReadOnly)) {
                    while (!rf.atEnd()) {
                        const QString req = QString::fromUtf8(rf.readLine()).trimmed();
                        if (shouldSkipReq(req)) continue;
                        const QString target = resolveProvide(req);
                        if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target)
                                && !packages.contains(target) && !sharedPkgs.contains(target)) {
                            seen.insert(target);
                            queue.append(target);
                        }
                    }
                }
            }
            // 3. Also pull non-ELF runtime plugins / QML modules / recommends / translations declared in repo metadata.
            if (!appBinary.isEmpty() && repoByName.contains(appBinary)) {
                const auto &appPkg = repoByName[appBinary];
                QSet<QString> sat = installedProvidesSet();
                auto markSat = [&](const QString &pn) {
                    sat.insert(pn);
                    if (repoByName.contains(pn)) for (const QString &pr : repoByName[pn].providesList) sat.insert(pr);
                };
                for (const QString &q : queue) markSat(q);
                for (const QString &rec : appPkg.recommendsList) {
                    if (shouldSkipReq(rec) || sat.contains(rec)) continue;
                    const QString target = resolveProvide(rec);
                    if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target)
                            && !packages.contains(target) && !sharedPkgs.contains(target)) {
                        seen.insert(target);
                        markSat(target);
                        queue.append(target);
                    }
                }
                for (const QString &req : appPkg.requiresList) {
                    if (shouldSkipReq(req) || sat.contains(req)) continue;
                    const QString target = resolveProvide(req);
                    if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target)
                            && !packages.contains(target) && !sharedPkgs.contains(target)) {
                        seen.insert(target);
                        markSat(target);
                        queue.append(target);
                    }
                }
                for (const QString &suffix : {"-all-translations-pack", "-l10n-all-translations"}) {
                    const QString trPkg = appBinary + suffix;
                    if (repoByName.contains(trPkg) && !seen.contains(trPkg) && !bundledPkgs.contains(trPkg)
                            && !packages.contains(trPkg) && !sharedPkgs.contains(trPkg)) {
                        seen.insert(trPkg);
                        markSat(trPkg);
                        queue.append(trPkg);
                    }
                }
            }
            QSet<QString> satAll = installedProvidesSet();
            auto markSatAll = [&](const QString &pn) {
                satAll.insert(pn);
                if (repoByName.contains(pn)) for (const QString &pr : repoByName[pn].providesList) satAll.insert(pr);
            };
            for (const QString &q : queue) markSatAll(q);
            while (!queue.isEmpty() && plan.size() < 64) {
                const QString pkg = queue.takeFirst();
                if (!repoByName.contains(pkg)) continue;
                plan.append(pkg);
                markSatAll(pkg);
                for (const QString &rec : repoByName[pkg].recommendsList) {
                    if (shouldSkipReq(rec) || satAll.contains(rec)) continue;
                    const QString t = resolveProvide(rec);
                    if (!t.isEmpty() && !seen.contains(t) && !bundledPkgs.contains(t)
                            && !packages.contains(t) && !sharedPkgs.contains(t)) {
                        seen.insert(t);
                        markSatAll(t);
                        queue.append(t);
                    }
                }
                for (const QString &req : repoByName[pkg].requiresList) {
                    if (shouldSkipReq(req) || satAll.contains(req)) continue;
                    const QString t = resolveProvide(req);
                    if (!t.isEmpty() && !seen.contains(t) && !bundledPkgs.contains(t)
                            && !packages.contains(t) && !sharedPkgs.contains(t)) {
                        seen.insert(t);
                        markSatAll(t);
                        queue.append(t);
                    }
                }
            }
            auto markVerified = [appBinary, appDir](bool okAll) {
                if (!appBinary.isEmpty() && QDir(appDir).exists() && okAll) {
                    QFile vf(appDir + "/reqs-verified");
                    if (vf.open(QIODevice::WriteOnly | QIODevice::Truncate)) vf.write("1\n");
                }
            };
            if (plan.isEmpty()) {
                bindSharedTreeToWork(sharedRoot);
                markVerified(true);
                onDone();
                return;
            }
            fprintf(stderr, "SFOS_AUTO_LIBS_PLAN=%s\n", qPrintable(plan.join(",")));
            installSharedDeps(plan, QString(), QString(), [markVerified, onDone](int count, const QStringList &failed) {
                markVerified(failed.isEmpty());
                fprintf(stderr, "SFOS_AUTO_LIBS=ready count=%d failed=%d\n", count, failed.size());
                onDone();
            });
        };
        ensureReposLoaded(false, false, run);
    }

    bool start(QDBusConnection bus) {
        busConn = bus;
        QFile file("usr/share/sailfish-native/applications.tsv");
        if (!file.open(QIODevice::ReadOnly) || file.size() > 65536) {
            fprintf(stderr, "SFOS_REGISTRY_ERR=open applications.tsv failed\n");
            return false;
        }
        // Pre-load shared dependency packages installed in _shared-libs so Resolve / shouldSkipReq see them.
        {
            const QString sharedDir = QDir::homePath() + "/local-apps/_shared-libs";
            QFile tf(sharedDir + "/pkgs.tsv");
            if (tf.open(QIODevice::ReadOnly)) {
                while (!tf.atEnd()) {
                    const auto cols = QString::fromUtf8(tf.readLine()).trimmed().split('\t');
                    if (cols.size() >= 3 && validId(cols[0])) {
                        sharedPkgs.insert(cols[0]);
                        if (!packages.contains(cols[0]))
                            packages[cols[0]] = cols[0] + ";" + cols[1] + ";" + cols[2] + ";installed";
                    }
                }
            }
            QFile legacy(sharedDir + "/pkgs.txt");
            if (legacy.open(QIODevice::ReadOnly)) {
                while (!legacy.atEnd()) {
                    const QString p = QString::fromUtf8(legacy.readLine()).trimmed();
                    if (validId(p)) {
                        sharedPkgs.insert(p);
                        if (!packages.contains(p)) packages[p] = p + ";0;aarch64;installed";
                    }
                }
            }
        }
        const QRegularExpression row("\\A([A-Za-z0-9_+.-]+)\\t([A-Za-z0-9_+.-]+)\\t([A-Za-z0-9_+.:~^-]+)\\t(aarch64|noarch)\\r?\\n?\\z");
        int desktopApps = 0;
        while (!file.atEnd()) {
            const QString line = QString::fromLatin1(file.readLine());
            if (line.trimmed().isEmpty()) continue;
            const auto match = row.match(line);
            const auto app = match.captured(1);
            const auto pkg = match.captured(2);
            if (!match.hasMatch() || app.startsWith('.')) {
                fprintf(stderr, "SFOS_REGISTRY_SKIP=line:%s\n", qPrintable(line.trimmed()));
                continue;
            }
            const bool isDesktop = QFileInfo(app).isFile()
                    && QFileInfo("usr/share/applications/" + app + ".desktop").isFile();
            const bool isLibPkg = !isDesktop
                    && (sharedPkgs.contains(pkg)
                        || QFileInfo(QDir::homePath() + "/local-apps/" + pkg + "/libmeta.tsv").isFile());
            if (!isDesktop && !isLibPkg) {
                fprintf(stderr, "SFOS_REGISTRY_SKIP=line:%s bin:%d desktop:%d\n",
                        qPrintable(line.trimmed()), int(QFileInfo(app).isFile()),
                        int(QFileInfo("usr/share/applications/" + app + ".desktop").isFile()));
                continue;
            }
            if (packages.contains(pkg) && !isDesktop) continue;
            packages[pkg] = pkg + ";" + match.captured(3) + ";" + match.captured(4) + ";installed";
            if (!sharedPkgs.contains(pkg) || isDesktop) pkgToApp[pkg] = app;
            if (isDesktop) {
                ++desktopApps;
                installedFiles[pkg] = QStringList{"/usr/share/applications/" + app + ".desktop"};
                if (!QFileInfo(QDir::homePath() + "/local-apps/" + app + "/meta.tsv").isFile())
                    bundledPkgs.insert(pkg);
            }
        }
        const auto entries = QDir("usr/share/applications").entryList({"*.desktop"}, QDir::Files);
        fprintf(stderr, "SFOS_REGISTRY_LOAD=pkgs:%d shared:%d desktopApps:%d desktops:%d\n",
                packages.size(), sharedPkgs.size(), desktopApps, entries.size());
        auto *ssu = new SsuRepoManager(this);
        ssu->onReposChanged = [this]() { customReposLoaded.clear(); };
        if (!ssu->start(bus)) fprintf(stderr, "SFOS_SSU_DBUS=unavailable\n");
        setMissingLibRepairHandler([this](const QString &app, const QStringList &missing, std::function<void()> done) {
            repairMissingLibs(app, missing, std::move(done));
        });
        return !packages.isEmpty() && entries.size() >= desktopApps
            && bus.registerVirtualObject(root, this, QDBusConnection::SubPath) && bus.registerService(service);
    }

    QString introspect(const QString &) const override { return {}; }

    bool handleMessage(const QDBusMessage &msg, const QDBusConnection &bus) override {
        const auto path = msg.path();
        const bool manager = path == root;
        if (!manager && (!owners.contains(path) || owners.value(path) != msg.service())) return false;
        if (msg.interface() == "org.freedesktop.DBus.Properties" && msg.member() == "Get" && msg.signature() == "ss") {
            const QString prop = msg.arguments().at(1).toString();
            QVariant val = (prop == "BackendName") ? QVariant(QStringLiteral("sailfish-native"))
                         : (prop == "AllowCancel") ? QVariant(false)
                         : (prop == "Percentage") ? QVariant(quint32(101))
                         : QVariant(quint32(0));
            return bus.send(msg.createReply(QVariant::fromValue(QDBusVariant(val))));
        }
        if (msg.interface() == "org.freedesktop.DBus.Properties" && msg.member() == "GetAll" && msg.signature() == "s"
                && msg.arguments().first().toString() == (manager ? service : transaction)) {
            QVariantMap properties;
            if (manager) properties.insert("BackendName", "sailfish-native");
            else properties.insert("AllowCancel", false);
            return bus.send(msg.createReply(QVariant::fromValue(properties)));
        }
        if (manager && msg.interface() == service && msg.member() == "CreateTransaction" && msg.arguments().isEmpty()) {
            if (owners.size() >= 32) return bus.send(msg.createErrorReply(QDBusError::LimitsExceeded, "Too many queries"));
            const auto id = root + "/transactions/" + QString::number(++next);
            owners[id] = msg.service();
            QTimer::singleShot(180000, this, [this, id] { owners.remove(id); });
            return bus.send(msg.createReply(QVariant::fromValue(QDBusObjectPath(id))));
        }
        if (!manager && msg.interface() == transaction) {
            const auto member = msg.member();
            if (member == "SetHints" && msg.signature() == "as") return bus.send(msg.createReply());
            if (member == "Cancel" && msg.arguments().isEmpty()) {
                bus.send(msg.createReply());
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if (member == "GetPackages" && msg.signature() == "t") {
                if (!bus.send(msg.createReply())) return false;
                for (auto it = packages.cbegin(); it != packages.cend(); ++it)
                    emitSignal(path, "Package", {PK_INFO_INSTALLED, it.value(), it.key()});
                finishTx(path, PK_EXIT_SUCCESS);
                fprintf(stderr, "SFOS_INSTALLED_APPS=%d\n", packages.size());
                return true;
            }
            if (member == "GetRepoList" && msg.signature() == "t") {
                if (!bus.send(msg.createReply())) return false;
                emitSignal(path, "RepoDetail", {QStringLiteral("apps"), QStringLiteral("Jolla Apps 5.2.0.22"), true});
                emitSignal(path, "RepoDetail", {QStringLiteral("store"), QStringLiteral("Jolla Store Harbour"), true});
                emitSignal(path, "RepoDetail", {QStringLiteral("jolla"), QStringLiteral("Sailfish OS 5.2.0.22"), true});
                const auto customs = listCustomRepos();
                for (auto it = customs.cbegin(); it != customs.cend(); ++it)
                    emitSignal(path, "RepoDetail", {it.key(), it.value(), true});
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if (member == "RepoEnable" && msg.signature() == "sb") {
                if (!bus.send(msg.createReply())) return false;
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if (member == "RepoSetData" && msg.signature() == "sss") {
                const QString repoId = msg.arguments().at(0).toString().trimmed();
                const QString param = msg.arguments().at(1).toString().trimmed();
                if (!bus.send(msg.createReply())) return false;
                if (param == "remove" && validId(repoId)) {
                    QFile::remove("etc/zypp/repos.d/" + repoId + ".repo");
                    customReposLoaded.remove(repoId);
                    QFile::remove(cacheDir() + "/" + repoId + "-index-v2.tsv");
                }
                fprintf(stderr, "SFOS_PK_REPO_DATA=%s param=%s\n", qPrintable(repoId), qPrintable(param));
                if (param == "refresh-now") {
                    if (repoId == "store") {
                        storeLoaded = false;
                        QFile::remove(cacheDir() + "/store-index-v2.tsv");
                        fetchRepo("store", storeBase, storeQuery, true, true, [this, path](bool, const QString &) {
                            finishTx(path, PK_EXIT_SUCCESS);
                        });
                        return true;
                    }
                    const auto customs = listCustomRepos();
                    if (customs.contains(repoId)) {
                        customReposLoaded.remove(repoId);
                        QFile::remove(cacheDir() + "/" + repoId + "-index-v2.tsv");
                        fetchRepo(repoId, customs.value(repoId), QString(), false, true, [this, path](bool, const QString &) {
                            finishTx(path, PK_EXIT_SUCCESS);
                        });
                        return true;
                    }
                }
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if (member == "InstallFiles" && msg.signature() == "tas") {
                const QStringList rawPaths = msg.arguments().at(1).toStringList();
                if (!bus.send(msg.createReply())) return false;
                if (rawPaths.isEmpty()) { failTx(path, PK_ERR_INTERNAL, "Empty RPM file list"); return true; }
                const QString workDir = QDir::currentPath();
                const QString homeDir = QDir::homePath();
                QStringList filePaths;
                filePaths.reserve(rawPaths.size());
                for (QString fp : rawPaths) {
                    if (fp.startsWith("/home/defaultuser/")) fp = homeDir + fp.mid(17);
                    else if (fp.startsWith("/home/nemo/")) fp = homeDir + fp.mid(10);
                    else if ((fp.startsWith("/tmp/") || fp.startsWith("/var/")) && !QFileInfo::exists(fp))
                        fp = workDir + fp;
                    filePaths.append(fp);
                }
                QTimer::singleShot(0, this, [this, path, filePaths]() {
                    QString mainPkg, ver, arch;
                    QStringList reqs, recs;
                    QSet<QString> localPkgNames;
                    qint64 totalBytes = 0;
                    static constexpr qint64 kMaxTotalRpmBytes = 2048LL * 1024 * 1024;
                    for (const QString &fp : filePaths) {
                        const QFileInfo fi(fp);
                        if (!fi.isFile()) {
                            failTx(path, PK_ERR_INTERNAL, "Cannot open RPM file: " + fp);
                            return;
                        }
                        totalBytes += fi.size();
                        if (fi.size() < 112 || totalBytes > kMaxTotalRpmBytes) {
                            failTx(path, PK_ERR_INTERNAL, "RPM file invalid or too large: " + fp);
                            return;
                        }
                        QString p, v, a, hdrReason;
                        if (!readRpmHeaderFromFile(fp, p, v, a, nullptr, nullptr, &reqs, &recs, &hdrReason)) {
                            failTx(path, PK_ERR_INTERNAL, "Invalid RPM header (" + hdrReason + "): " + fp);
                            return;
                        }
                        if (mainPkg.isEmpty()) { mainPkg = p; ver = v; arch = a; }
                        localPkgNames.insert(p);
                    }
                    if (arch != "aarch64" && arch != "noarch") {
                        failTx(path, PK_ERR_INTERNAL, "Unsupported RPM architecture: " + arch);
                        return;
                    }
                    reqs.removeDuplicates();
                    recs.removeDuplicates();
                    QStringList missingReqs, missingRecs;
                    for (const QString &req : reqs)
                        if (!shouldSkipReq(req)) missingReqs.append(req);
                    for (const QString &rec : recs)
                        if (!shouldSkipReq(rec)) missingRecs.append(rec);
                    QStringList allSavedReqs = reqs + recs;
                    allSavedReqs.removeDuplicates();
                    fprintf(stderr, "SFOS_PK_INSTALL_FILES=%s ver=%s arch=%s count=%d bytes=%lld missingReqs=%d missingRecs=%d\n",
                            qPrintable(mainPkg), qPrintable(ver), qPrintable(arch), filePaths.size(),
                            (long long)totalBytes, missingReqs.size(), missingRecs.size());
                    const QString mainId = mainPkg + ";" + ver + ";" + arch + ";local";
                    emitPercentage(path, 20);
                    emitSignal(path, "ItemProgress", {mainId, PK_STATUS_INSTALL, quint32(20)});
                    if (missingReqs.isEmpty() && missingRecs.isEmpty()) {
                        installRpmFilesAsync(path, mainPkg, ver, arch, mainPkg, mainId, filePaths, allSavedReqs, true);
                        return;
                    }
                    auto runWithRepos = [this, path, mainPkg, ver, arch, mainId, filePaths, allSavedReqs, missingReqs, missingRecs, localPkgNames]() {
                        QStringList unresolved;
                        const QStringList depPlan = resolveDepsFromReqs(missingReqs, localPkgNames, &unresolved, missingRecs);
                        if (!unresolved.isEmpty()) {
                            fprintf(stderr, "SFOS_PK_UNRESOLVED_REQ=%s reqs=%s\n",
                                    qPrintable(mainPkg), qPrintable(unresolved.join(",")));
                        }
                        if (depPlan.isEmpty()) {
                            installRpmFilesAsync(path, mainPkg, ver, arch, mainPkg, mainId, filePaths, allSavedReqs, unresolved.isEmpty());
                            return;
                        }
                        fprintf(stderr, "SFOS_PK_LOCAL_DEPS=%s deps=%s\n", qPrintable(mainPkg), qPrintable(depPlan.join(",")));
                        installSharedDeps(depPlan, path, mainId,
                                          [this, path, mainPkg, ver, arch, mainId, filePaths, allSavedReqs](int, const QStringList &failedDeps) {
                            emitPercentage(path, 85);
                            emitSignal(path, "ItemProgress", {mainId, PK_STATUS_INSTALL, quint32(85)});
                            installRpmFilesAsync(path, mainPkg, ver, arch, mainPkg, mainId, filePaths, allSavedReqs, failedDeps.isEmpty());
                        });
                    };
                    ensureReposLoaded(false, false, [this, missingReqs, missingRecs, localPkgNames, runWithRepos](bool, const QString &) {
                        // If any Require is still unresolved and Store repo isn't loaded yet, check Store too.
                        QStringList unresolved;
                        resolveDepsFromReqs(missingReqs, localPkgNames, &unresolved, missingRecs);
                        if (!unresolved.isEmpty() && !storeLoaded) {
                            fetchRepo("store", storeBase, storeQuery, true, false, [runWithRepos](bool, const QString &) {
                                runWithRepos();
                            });
                        } else {
                            runWithRepos();
                        }
                    });
                });
                return true;
            }
            if (member == "RefreshCache" && msg.signature() == "b") {
                const bool force = msg.arguments().first().toBool();
                if (!bus.send(msg.createReply())) return false;
                ensureReposLoaded(true, force, [this, path](bool ok, const QString &err) {
                    if (!ok) failTx(path, PK_ERR_NO_NETWORK, err);
                    else finishTx(path, PK_EXIT_SUCCESS);
                });
                return true;
            }
            if (member == "Resolve" && msg.signature() == "tas") {
                const quint64 filter = msg.arguments().at(0).toULongLong();
                const QStringList names = msg.arguments().at(1).toStringList();
                if (!bus.send(msg.createReply())) return false;
                const bool onlyInstalled = (filter & (1ULL << 2)) != 0;
                const bool onlyNotInstalled = (filter & (1ULL << 3)) != 0;
                auto emitResolved = [this, path, names, onlyInstalled, onlyNotInstalled]() {
                    for (const auto &n : names) {
                        if (packages.contains(n)) {
                            if (!onlyNotInstalled)
                                emitSignal(path, "Package", {PK_INFO_INSTALLED, packages[n], n});
                        } else if (!onlyInstalled && repoByName.contains(n)) {
                            const auto &p = repoByName[n];
                            emitSignal(path, "Package", {PK_INFO_AVAILABLE, p.name + ";" + p.version + ";" + p.arch + ";" + p.repo, p.summary});
                        }
                    }
                    finishTx(path, PK_EXIT_SUCCESS);
                };
                if (onlyInstalled) {
                    emitResolved();
                } else {
                    ensureReposLoaded(false, false, [this, path, names, emitResolved](bool ok, const QString &err) {
                        if (!ok) { failTx(path, PK_ERR_NO_NETWORK, err); return; }
                        bool missing = false;
                        for (const auto &n : names)
                            if (!packages.contains(n) && !repoByName.contains(n)) { missing = true; break; }
                        if (missing && !storeLoaded) {
                            fetchRepo("store", storeBase, storeQuery, true, false, [emitResolved](bool, const QString &) {
                                emitResolved();
                            });
                        } else {
                            emitResolved();
                        }
                    });
                }
                return true;
            }
            if ((member == "InstallPackages" || member == "UpdatePackages") && msg.signature() == "tas") {
                const QStringList pkgIds = msg.arguments().at(1).toStringList();
                if (!bus.send(msg.createReply())) return false;
                if (pkgIds.isEmpty()) { failTx(path, PK_ERR_PKG_NOT_FOUND, "Empty package list"); return true; }
                const QString mainPkg = pkgIds.first().section(';', 0, 0);
                QStringList extraPkgs;
                for (int i = 1; i < pkgIds.size(); ++i) {
                    const QString ep = pkgIds[i].section(';', 0, 0);
                    if (!ep.isEmpty()) extraPkgs.append(ep);
                }
                // Always load apps + jolla + all custom repos (+ store if needed) so transitive Requires & Recommends never miss.
                ensureReposLoaded(false, false, [this, path, mainPkg, extraPkgs](bool ok, const QString &err) {
                    if (!ok) { failTx(path, PK_ERR_NO_NETWORK, err); return; }
                    auto startPlan = [this, path, mainPkg, extraPkgs](bool, const QString &) {
                        if (!repoByName.contains(mainPkg)) {
                            failTx(path, PK_ERR_PKG_NOT_FOUND, "Package not found in Sailfish 5.2.0.22 / Harbour / custom repos: " + mainPkg);
                            return;
                        }
                        const QStringList plan = resolveDepPlan(mainPkg, extraPkgs);
                        fprintf(stderr, "SFOS_PK_PLAN=%s deps=%s\n", qPrintable(mainPkg), qPrintable(plan.join(",")));
                        runInstallPlan(path, mainPkg, plan);
                    };
                    if (!repoByName.contains(mainPkg) && !storeLoaded)
                        fetchRepo("store", storeBase, storeQuery, true, false, startPlan);
                    else startPlan(true, {});
                });
                return true;
            }
            if (member == "RemovePackages" && msg.signature() == "tasbb") {
                const QStringList pkgIds = msg.arguments().at(1).toStringList();
                if (!bus.send(msg.createReply())) return false;
                for (const auto &id : pkgIds) {
                    const QString pkg = id.section(';', 0, 0);
                    if (bundledPkgs.contains(pkg) || !pkgToApp.contains(pkg)) {
                        failTx(path, PK_ERR_INTERNAL, "Cannot remove bundled system package: " + pkg);
                        return true;
                    }
                    const QString appId = pkgToApp.take(pkg);
                    packages.remove(pkg);
                    installedFiles.remove(pkg);
                    unregisterHotLocalApp(appId);
                    updateApplicationsTsv(appId, pkg, {}, {}, true);
                    const QString appRoot = QDir::homePath() + "/local-apps/" + appId + "/root";
                    const bool hadKeyboard = QDir(appRoot + "/usr/share/maliit").exists();
                    if (hadKeyboard) {
                        const QString work = QDir::currentPath();
                        QDirIterator it(appRoot + "/usr/share/maliit", QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
                        while (it.hasNext()) {
                            const QString rel = QDir(appRoot).relativeFilePath(it.next());
                            QFile::remove(work + "/" + rel);
                        }
                    }
                    QFile::remove("usr/share/applications/" + appId + ".desktop");
                    QFile::remove(appId);
                    QDir(QDir::homePath() + "/local-apps/" + appId).removeRecursively();
                    if (hadKeyboard) restartMaliitKeyboard();
                    fprintf(stderr, "SFOS_PK_REMOVED=%s app=%s\n", qPrintable(pkg), qPrintable(appId));
                }
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if (member == "GetFiles" && msg.signature() == "as") {
                const QStringList pkgIds = msg.arguments().first().toStringList();
                if (!bus.send(msg.createReply())) return false;
                for (const auto &id : pkgIds) {
                    const QString pkg = id.section(';', 0, 0);
                    emitSignal(path, "Files", {id, installedFiles.value(pkg)});
                }
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if ((member == "SearchNames" || member == "SearchDetails") && msg.signature() == "tas") {
                const quint64 filter = msg.arguments().at(0).toULongLong();
                const QStringList terms = msg.arguments().at(1).toStringList();
                if (!bus.send(msg.createReply())) return false;
                const bool onlyInstalled = (filter & (1ULL << 2)) != 0;
                const bool onlyNotInstalled = (filter & (1ULL << 3)) != 0;
                const bool matchDetails = (member == "SearchDetails");
                auto emitMatches = [this, path, terms, onlyInstalled, onlyNotInstalled, matchDetails]() {
                    auto matches = [&](const QString &name, const QString &summary) {
                        if (terms.isEmpty()) return true;
                        for (const auto &t : terms) {
                            if (t.isEmpty()) continue;
                            if (!name.contains(t, Qt::CaseInsensitive)
                                    && !(matchDetails && summary.contains(t, Qt::CaseInsensitive)))
                                return false;
                        }
                        return true;
                    };
                    QSet<QString> emitted;
                    if (!onlyNotInstalled) {
                        for (auto it = packages.cbegin(); it != packages.cend(); ++it) {
                            const QString summary = repoByName.contains(it.key()) ? repoByName[it.key()].summary : it.key();
                            if (matches(it.key(), summary)) {
                                emitSignal(path, "Package", {PK_INFO_INSTALLED, it.value(), summary});
                                emitted.insert(it.key());
                            }
                        }
                    }
                    if (!onlyInstalled) {
                        for (auto it = repoByName.cbegin(); it != repoByName.cend(); ++it) {
                            if (emitted.contains(it.key())) continue;
                            const auto &p = it.value();
                            if (matches(p.name, p.summary))
                                emitSignal(path, "Package", {PK_INFO_AVAILABLE, p.name + ";" + p.version + ";" + p.arch + ";" + p.repo, p.summary});
                        }
                    }
                    finishTx(path, PK_EXIT_SUCCESS);
                };
                if (onlyInstalled) {
                    emitMatches();
                } else {
                    ensureReposLoaded(false, false, [emitMatches](bool, const QString &) { emitMatches(); });
                }
                return true;
            }
            if (member == "GetDetails" && msg.signature() == "as") {
                const QStringList pkgIds = msg.arguments().first().toStringList();
                if (!bus.send(msg.createReply())) return false;
                for (const auto &id : pkgIds) {
                    const QString pkg = id.section(';', 0, 0);
                    QVariantMap details;
                    details.insert("package-id", id);
                    if (repoByName.contains(pkg)) {
                        const auto &p = repoByName[pkg];
                        details.insert("summary", p.summary);
                        details.insert("description", p.summary);
                        details.insert("url", p.baseUrl);
                    } else {
                        details.insert("summary", pkg);
                        details.insert("description", "Installed Sailfish OS package");
                    }
                    emitSignal(path, "Details", {details});
                }
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
        }
        return bus.send(msg.createErrorReply(QDBusError::NotSupported, "Unsupported PackageKit operation: " + msg.member()));
    }
};
