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
#include <cstdio>
#include <functional>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

// PackageKit D-Bus backend: serves installed apps and downloads/installs Sailfish 5.2.0.22 packages on demand.
class InstalledApps final : public QDBusVirtualObject {
    const QString service = "org.freedesktop.PackageKit", transaction = service + ".Transaction";
    const QString root = "/org/freedesktop/PackageKit";
    const QString appsBase = "https://releases.jolla.com/jolla-apps/5.2.0.22/aarch64/";
    const QString jollaBase = "https://releases.jolla.com/releases/5.2.0.22/jolla/aarch64/";
    const QString storeBase = "https://store-repository.jolla.com/vince/aarch64/";
    const QString storeQuery = "?version=5.2.0.22";

    struct RepoPkg {
        QString name, version, arch, repo, baseUrl, query, href, summary;
        QStringList requiresList, providesList;
        bool useStoreAuth = false;
    };

    QMap<QString, QString> packages, pkgToApp, owners;
    QMap<QString, QStringList> installedFiles;
    QMap<QString, RepoPkg> repoByName;
    QMap<QString, QString> provideToPkg;
    QSet<QString> bundledPkgs;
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

    QByteArray decompress(const QString &compressor, const QByteArray &data) const {
        if (compressor == "gzip" && (data.startsWith("<?xml") || data.startsWith("<metadata")))
            return data;
        const auto dir = QDir::current();
        const QString base = cacheDir() + "/dec-" + QString::number(quint64(QDateTime::currentMSecsSinceEpoch()));
        const QString inPath = base + ".in", outPath = base + ".out";
        QFile inFile(inPath);
        if (!inFile.open(QIODevice::WriteOnly | QIODevice::Truncate) || inFile.write(data) != data.size()) {
            QFile::remove(inPath);
            return {};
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
                     && (p.state() == QProcess::NotRunning || p.waitForFinished(60000))
                     && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
        QByteArray out;
        if (ok) {
            QFile outFile(outPath);
            if (outFile.open(QIODevice::ReadOnly)) out = outFile.readAll();
        } else {
            fprintf(stderr, "SFOS_PK_DEC_ERR=comp=%s in=%d exit=%d\n", qPrintable(compressor), data.size(), p.exitCode());
        }
        QFile::remove(inPath);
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

    void indexPkg(const RepoPkg &pkg) {
        // Prefer apps/store repos over jolla base repo, and aarch64 over noarch.
        if (repoByName.contains(pkg.name)) {
            const auto &cur = repoByName[pkg.name];
            if ((cur.repo == "apps" || cur.repo == "store") && pkg.repo == "jolla") return;
            if (cur.arch == "aarch64" && pkg.arch != "aarch64" && cur.repo == pkg.repo) return;
        }
        repoByName[pkg.name] = pkg;
        for (const auto &prov : pkg.providesList) {
            if (!provideToPkg.contains(prov) || pkg.repo == "apps" || pkg.repo == "store")
                provideToPkg[prov] = pkg.name;
        }
    }

    bool loadIndexCache(const QString &repoId, const QString &baseUrl, const QString &query, bool useAuth, bool force) {
        if (force) return false;
        const QString path = cacheDir() + "/" + repoId + "-index.tsv";
        QFileInfo fi(path);
        const qint64 maxAge = (repoId == "store") ? 3600 : 86400;
        if (!fi.isFile() || fi.size() == 0 || fi.lastModified().secsTo(QDateTime::currentDateTime()) > maxAge)
            return false;
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return false;
        int count = 0;
        while (!f.atEnd()) {
            const auto cols = QString::fromUtf8(f.readLine()).trimmed().split('\t');
            if (cols.size() < 7) continue;
            RepoPkg p;
            p.name = cols[0]; p.version = cols[1]; p.arch = cols[2]; p.repo = repoId;
            p.baseUrl = baseUrl; p.query = query; p.href = cols[3]; p.summary = cols[4];
            p.useStoreAuth = useAuth;
            if (!cols[5].isEmpty()) p.requiresList = cols[5].split(',');
            if (!cols[6].isEmpty()) p.providesList = cols[6].split(',');
            indexPkg(p);
            ++count;
        }
        if (count > 0) {
            if (repoId == "apps") appsLoaded = true;
            else if (repoId == "store") storeLoaded = true;
            else jollaLoaded = true;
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
            bool inReq = false, inProv = false;
            while (!xr.atEnd()) {
                const auto tok = xr.readNext();
                if (tok == QXmlStreamReader::EndElement && xr.name() == "package") break;
                if (tok == QXmlStreamReader::EndElement) {
                    if (xr.name() == "requires") inReq = false;
                    else if (xr.name() == "provides") inProv = false;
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
                else if (tag == "entry" && (inReq || inProv)) {
                    const QString ename = xr.attributes().value("name").toString();
                    if (!ename.isEmpty() && !ename.contains('\t') && !ename.contains(',')) {
                        if (inReq && !ename.startsWith("rpmlib(")) p.requiresList.append(ename);
                        if (inProv) p.providesList.append(ename);
                    }
                }
            }
            if ((p.arch == "aarch64" || p.arch == "noarch") && validId(p.name) && !p.href.isEmpty()) {
                p.requiresList.removeDuplicates();
                p.providesList.removeDuplicates();
                indexPkg(p);
                cacheOut += (p.name + "\t" + p.version + "\t" + p.arch + "\t" + p.href + "\t" + p.summary + "\t"
                             + p.requiresList.join(',') + "\t" + p.providesList.join(',') + "\n").toUtf8();
                ++count;
            }
        }
        QFile out(cacheDir() + "/" + repoId + "-index.tsv");
        if (out.open(QIODevice::WriteOnly | QIODevice::Truncate)) out.write(cacheOut);
        if (repoId == "apps") appsLoaded = true;
        else if (repoId == "store") storeLoaded = true;
        else jollaLoaded = true;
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

    bool shouldSkipReq(const QString &req) const {
        if (req.isEmpty() || req.startsWith('/') || req.startsWith("rpmlib(") || req.startsWith("config(")) return true;
        if (packages.contains(req)) return true;
        // Core runtime libs & host-bridged packages already satisfied in work directory.
        static const QStringList prefixes = {
            "libc.so", "libm.so", "libdl.so", "libpthread.so", "librt.so", "libstdc++", "libgcc_s", "ld-linux",
            "libGLESv2", "libEGL", "libwayland", "libQt5Core", "libQt5Gui", "libQt5Qml", "libQt5Quick",
            "libQt5Network", "libQt5DBus", "libQt5Sql", "libQt5Xml", "libQt5Concurrent", "libQt5Multimedia",
            "libz.so", "libglib-2.0", "libgobject-2.0", "libgio-2.0", "libsqlite3", "libssl.so", "libcrypto.so",
            "libicu", "libmdeclarativecache5", "libkeepalive", "libsailfishapp", "libsailfishsilica",
            "sailjail", "mapplauncherd", "lipstick", "jolla-settings", "sailfishsilica", "sailfish-content-graphics",
            "nemo-qml-plugin-configuration", "nemo-qml-plugin-connectivity", "nemo-qml-plugin-systemsettings",
            "nemo-qml-plugin-dbus", "nemo-qml-plugin-notifications", "nemo-qml-plugin-time", "nemo-qml-plugin-thumbnailer",
            "qt5-qtdeclarative-import-localstorageplugin", "qt5-plugin-sqldriver-sqlite", "qt5-qtfeedback",
            "oneshot", "shadow-utils", "systemd", "coreutils", "glibc", "sailfish-version", "dconf"
        };
        for (const auto &p : prefixes) if (req.startsWith(p)) return true;
        if (req.startsWith("lib") && req.contains(".so")) {
            const int paren = req.indexOf('(');
            const QString soname = paren > 0 ? req.left(paren) : req;
            if (QFileInfo(soname).exists()) return true;
        }
        return false;
    }

    QStringList resolveDepPlan(const QString &mainPkg) {
        QStringList plan;
        QSet<QString> seen;
        QStringList queue{mainPkg};
        while (!queue.isEmpty() && plan.size() < 20) {
            const QString name = queue.takeFirst();
            if (seen.contains(name) || !repoByName.contains(name)) continue;
            seen.insert(name);
            plan.append(name);
            const auto &pkg = repoByName[name];
            // Pull official companion translation packs (which Sailfish normally selects via RPM Supplements).
            for (const QString &suffix : {"-all-translations-pack", "-l10n-all-translations"}) {
                const QString trPkg = name + suffix;
                if (repoByName.contains(trPkg) && !seen.contains(trPkg) && !bundledPkgs.contains(trPkg))
                    queue.append(trPkg);
            }
            for (const auto &req : pkg.requiresList) {
                if (shouldSkipReq(req)) continue;
                QString target;
                if (repoByName.contains(req)) target = req;
                else if (provideToPkg.contains(req)) target = provideToPkg[req];
                if (!target.isEmpty() && !seen.contains(target) && !bundledPkgs.contains(target))
                    queue.append(target);
            }
        }
        return plan;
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
        const QByteArray cpio = decompress(compressor, rpm.mid(payload));
        if (cpio.isEmpty()) { err = "Failed to decompress RPM (" + compressor + ")"; return false; }

        int pos = 0;
        bool trailer = false;
        while (pos + 110 <= cpio.size()) {
            const QByteArray h = cpio.mid(pos, 110);
            if (!h.startsWith("070701") && !h.startsWith("070702")) { err = "Invalid CPIO header"; return false; }
            const quint32 mode = h.mid(14, 8).toUInt(nullptr, 16);
            const quint32 size = h.mid(54, 8).toUInt(nullptr, 16);
            const quint32 namesize = h.mid(94, 8).toUInt(nullptr, 16);
            if (namesize == 0 || pos + 110 + int(namesize) > cpio.size()) { err = "Truncated CPIO name"; return false; }
            QString rel = QString::fromUtf8(cpio.mid(pos + 110, int(namesize) - 1));
            const int data = (pos + 110 + int(namesize) + 3) & ~3;
            if (qint64(data) + size > cpio.size()) { err = "Truncated CPIO data"; return false; }
            pos = (data + int(size) + 3) & ~3;
            if (rel == "TRAILER!!!") { trailer = true; break; }
            while (rel.startsWith("./")) rel = rel.mid(2);
            while (rel.startsWith('/')) rel = rel.mid(1);
            if (rel.isEmpty() || rel == "." || rel.contains("..") || rel.contains('\\')) continue;
            const quint32 kind = mode & 0170000;
            if (kind == 0040000) continue;
            if (!(rel.startsWith("usr/bin/") || rel.startsWith("usr/lib64/") || rel.startsWith("usr/lib/")
                  || rel.startsWith("usr/share/"))) continue;

            const QString dstPath = stageRoot + "/" + rel;
            QDir().mkpath(QFileInfo(dstPath).absolutePath());
            if (kind == 0120000) {
                const QString linkTarget = QString::fromUtf8(cpio.mid(data, int(size)));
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
            if (kind != 0100000) continue;
            const bool isBin = rel.startsWith("usr/bin/") && rel.indexOf('/', 8) < 0;
            const bool isLib = rel.startsWith("usr/lib64/") || rel.startsWith("usr/lib/");
            const bool isElf = size >= 64 && cpio[data] == 0x7f && cpio[data + 1] == 'E'
                            && cpio[data + 2] == 'L' && cpio[data + 3] == 'F';
            if ((isBin || isLib) && isElf) {
                const int mach = uchar(cpio[data + 18]) | (uchar(cpio[data + 19]) << 8);
                if (cpio[data + 4] != 2 || cpio[data + 5] != 1 || mach != 183) {
                    err = "Non-ARM64 ELF: " + rel;
                    return false;
                }
            }
            QFile out(dstPath);
            if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)
                    || out.write(cpio.constData() + data, size) != qint64(size)) {
                err = "Write failed: " + rel;
                return false;
            }
            out.close();
            if (isBin || isLib || (mode & 0111)) ::chmod(dstPath.toUtf8().constData(), 0755);
            if (isBin && isElf) bins.append(rel.mid(8));
            if (rel.startsWith("usr/share/applications/") && rel.endsWith(".desktop") && rel.indexOf('/', 23) < 0)
                desktops.append(rel.mid(23, rel.size() - 23 - 8));
        }
        if (!trailer) { err = "Missing CPIO trailer"; return false; }
        return true;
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

    bool hotBindInstalledApp(const QString &appId, const QString &pkgName, const QString &ver, const QString &arch,
                             const QString &mode, const QString &execTarget, const QString &iconName,
                             const QString &appRoot, QString &err) {
        const QString work = QDir::currentPath();
        // 1. Bind usr/share/ (relocating relative QML imports inside usr/share/<appId>/).
        const QString srcShare = appRoot + "/usr/share";
        if (QDir(srcShare).exists()) {
            const QRegularExpression localImport("(?m)^(\\s*import\\s+)\"([^\"]+)\"");
            const QString qmlAppRoot = work + "/usr/share/" + appId;
            QDirIterator it(srcShare, QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                const QString src = it.next();
                const QString rel = QDir(appRoot).relativeFilePath(src);
                const QString dst = work + "/" + rel;
                QDir().mkpath(QFileInfo(dst).absolutePath());
                if (rel.endsWith(".qml") && rel.startsWith("usr/share/" + appId + "/")) {
                    QFile f(src);
                    if (!f.open(QIODevice::ReadOnly)) continue;
                    QString qml = QString::fromUtf8(f.readAll());
                    QString out;
                    int last = 0;
                    auto mi = localImport.globalMatch(qml);
                    while (mi.hasNext()) {
                        const auto m = mi.next();
                        out += qml.mid(last, m.capturedStart() - last);
                        const QString target = QDir::cleanPath(QFileInfo(dst).absolutePath() + "/" + m.captured(2));
                        if (target.startsWith(qmlAppRoot))
                            out += m.captured(1) + "\"" + QUrl::fromLocalFile(target).toEncoded() + "\"";
                        else
                            out += m.captured(0);
                        last = m.capturedEnd();
                    }
                    out += qml.mid(last);
                    const QString header = "import \"" + QUrl::fromLocalFile(QFileInfo(dst).absolutePath()).toEncoded() + "\"\n";
                    QFile wf(dst);
                    if (wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) wf.write((header + out).toUtf8());
                } else if (rel == "usr/share/applications/" + appId + ".desktop") {
                    QFile::remove(dst);
                    QFile::copy(src, dst);
                } else if (rel.startsWith("usr/share/applications/") && rel.endsWith(".desktop")) {
                    continue;
                } else {
                    if (QFileInfo::exists(dst)) continue;
                    QFile::remove(dst);
                    ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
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
            }
            for (const QString &sub : {"qt5/qml", "qt5/plugins"}) {
                const QString srcQt = srcLib + "/" + sub;
                if (!QDir(srcQt).exists()) continue;
                QDirIterator it(srcQt, QDir::Files | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
                while (it.hasNext()) {
                    const QString src = it.next();
                    const QString rel = QDir(srcLib).relativeFilePath(src);
                    const QString dst = work + "/usr/lib64/" + rel;
                    if (QFileInfo::exists(dst)) continue;
                    QDir().mkpath(QFileInfo(dst).absolutePath());
                    QFile::remove(dst);
                    ::symlink(src.toUtf8().constData(), dst.toUtf8().constData());
                }
            }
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
        fprintf(stderr, "SFOS_PK_INSTALLED=%s app=%s mode=%s\n", qPrintable(pkgName), qPrintable(appId), qPrintable(mode));
        return true;
    }

    void runInstallPlan(const QString &txPath, const QString &mainPkg, const QStringList &plan) {
        struct State {
            QStringList plan;
            QList<QByteArray> rpms;
            int idx = 0;
            qint64 totalBytes = 0;
        };
        auto state = std::make_shared<State>();
        state->plan = plan;
        const QString mainId = repoByName[mainPkg].name + ";" + repoByName[mainPkg].version + ";"
                             + repoByName[mainPkg].arch + ";" + repoByName[mainPkg].repo;

        auto nextDownload = std::make_shared<std::function<void()>>();
        *nextDownload = [this, txPath, mainPkg, mainId, state, nextDownload]() {
            if (state->idx >= state->plan.size()) {
                emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_INSTALL, quint32(85)});
                const QString storeDir = QDir::homePath() + "/local-apps";
                const QString stage = storeDir + "/.stage-pk-" + QString::number(quint64(QDateTime::currentMSecsSinceEpoch()));
                const QString stageRoot = stage + "/root";
                QDir().mkpath(stageRoot);
                QStringList bins, desktops;
                QString err;
                for (const auto &rpm : state->rpms) {
                    if (!unpackRpmInto(rpm, stageRoot, bins, desktops, err)) {
                        QDir(stage).removeRecursively();
                        failTx(txPath, PK_ERR_INTERNAL, err);
                        return;
                    }
                }
                if (desktops.isEmpty()) {
                    QDir(stage).removeRecursively();
                    failTx(txPath, PK_ERR_INTERNAL, "RPM contains no .desktop entry");
                    return;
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
                    const QString qml1 = "usr/share/" + appId + "/qml/" + appId + ".qml";
                    const QString qml2 = "usr/share/" + appId + "/qml/main.qml";
                    if (QFileInfo(stageRoot + "/" + qml1).isFile()) { mode = "qml"; execTarget = qml1; }
                    else if (QFileInfo(stageRoot + "/" + qml2).isFile()) { mode = "qml"; execTarget = qml2; }
                }
                if (mode.isEmpty()) {
                    QDir(stage).removeRecursively();
                    failTx(txPath, PK_ERR_INTERNAL, "No runnable ARM64 ELF or QML entry in RPM");
                    return;
                }
                const auto &mp = repoByName[mainPkg];
                QFile meta(stage + "/meta.tsv");
                const QByteArray metaLine = (appId + "\t" + mainPkg + "\t" + mp.version + "\t" + mp.arch + "\t"
                                             + mode + "\t" + execTarget + "\t" + displayName + "\t" + iconName + "\n").toUtf8();
                if (!meta.open(QIODevice::WriteOnly | QIODevice::Truncate) || meta.write(metaLine) != metaLine.size()) {
                    QDir(stage).removeRecursively();
                    failTx(txPath, PK_ERR_INTERNAL, "Failed to write metadata");
                    return;
                }
                meta.close();
                const QString dest = storeDir + "/" + appId;
                QDir(dest).removeRecursively();
                if (!QDir().rename(stage, dest)) {
                    QDir(stage).removeRecursively();
                    failTx(txPath, PK_ERR_INTERNAL, "Failed to commit app directory");
                    return;
                }
                if (!hotBindInstalledApp(appId, mainPkg, mp.version, mp.arch, mode, execTarget, iconName, dest + "/root", err)) {
                    failTx(txPath, PK_ERR_INTERNAL, err);
                    return;
                }
                emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_INSTALL, quint32(100)});
                emitSignal(txPath, "Package", {PK_INFO_INSTALLED, packages[mainPkg], mp.summary});
                finishTx(txPath, PK_EXIT_SUCCESS);
                return;
            }
            const QString pkgName = state->plan[state->idx];
            const auto &p = repoByName[pkgName];
            const quint32 pct = quint32(10 + (70 * state->idx) / qMax(1, state->plan.size()));
            emitSignal(txPath, "ItemProgress", {mainId, PK_STATUS_DOWNLOAD, pct});
            auto fetchRpm = [this, txPath, p, state, nextDownload]() {
                auto *reply = net.get(makeRequest(p.baseUrl + p.href + p.query, p.useStoreAuth));
                connect(reply, &QNetworkReply::finished, this, [this, reply, txPath, state, nextDownload]() {
                    reply->deleteLater();
                    if (reply->error() != QNetworkReply::NoError) {
                        failTx(txPath, PK_ERR_NO_NETWORK, reply->errorString());
                        return;
                    }
                    const QByteArray body = reply->readAll();
                    state->totalBytes += body.size();
                    if (body.size() < 112 || state->totalBytes > 64 * 1024 * 1024) {
                        failTx(txPath, PK_ERR_INTERNAL, "RPM download invalid or too large");
                        return;
                    }
                    state->rpms.append(body);
                    state->idx++;
                    (*nextDownload)();
                });
            };
            if (p.useStoreAuth) {
                acquireStoreAuth(false, [this, txPath, fetchRpm](bool ok) {
                    if (!ok) { failTx(txPath, PK_ERR_NO_NETWORK, "Store credentials unavailable"); return; }
                    fetchRpm();
                });
            } else {
                fetchRpm();
            }
        };
        (*nextDownload)();
    }

public:
    explicit InstalledApps(QObject *parent) : QDBusVirtualObject(parent) {}

    bool start(QDBusConnection bus) {
        busConn = bus;
        QFile file("usr/share/sailfish-native/applications.tsv");
        if (!file.open(QIODevice::ReadOnly) || file.size() > 65536) {
            fprintf(stderr, "SFOS_REGISTRY_ERR=open applications.tsv failed\n");
            return false;
        }
        const QRegularExpression row("\\A([A-Za-z0-9_+.-]+)\\t([A-Za-z0-9_+.-]+)\\t([A-Za-z0-9_+.:~^-]+)\\t(aarch64|noarch)\\r?\\n?\\z");
        while (!file.atEnd()) {
            const QString line = QString::fromLatin1(file.readLine());
            if (line.trimmed().isEmpty()) continue;
            const auto match = row.match(line);
            const auto app = match.captured(1);
            const auto pkg = match.captured(2);
            if (!match.hasMatch() || app.startsWith('.') || !QFileInfo(app).isFile()
                    || !QFileInfo("usr/share/applications/" + app + ".desktop").isFile()) {
                fprintf(stderr, "SFOS_REGISTRY_SKIP=line:%s bin:%d desktop:%d\n",
                        qPrintable(line.trimmed()), int(QFileInfo(app).isFile()),
                        int(QFileInfo("usr/share/applications/" + app + ".desktop").isFile()));
                continue;
            }
            if (packages.contains(pkg)) continue;
            packages[pkg] = pkg + ";" + match.captured(3) + ";" + match.captured(4) + ";installed";
            pkgToApp[pkg] = app;
            installedFiles[pkg] = QStringList{"/usr/share/applications/" + app + ".desktop"};
            if (!QFileInfo(QDir::homePath() + "/local-apps/" + app + "/meta.tsv").isFile())
                bundledPkgs.insert(pkg);
        }
        const auto entries = QDir("usr/share/applications").entryList({"*.desktop"}, QDir::Files);
        fprintf(stderr, "SFOS_REGISTRY_LOAD=pkgs:%d desktops:%d\n", packages.size(), entries.size());
        return !packages.isEmpty() && entries.size() >= packages.size()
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
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if (member == "RepoEnable" && msg.signature() == "sb") {
                if (!bus.send(msg.createReply())) return false;
                finishTx(path, PK_EXIT_SUCCESS);
                return true;
            }
            if (member == "RefreshCache" && msg.signature() == "b") {
                const bool force = msg.arguments().first().toBool();
                if (!bus.send(msg.createReply())) return false;
                fetchRepo("apps", appsBase, QString(), false, force, [this, path, force](bool ok, const QString &err) {
                    if (!ok) { failTx(path, PK_ERR_NO_NETWORK, err); return; }
                    fetchRepo("store", storeBase, storeQuery, true, force, [this, path](bool, const QString &) {
                        // Harbour repo is optional when not signed in; keep apps repo usable.
                        finishTx(path, PK_EXIT_SUCCESS);
                    });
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
                auto afterApps = [this, path, names, onlyInstalled, emitResolved](bool ok, const QString &err) {
                    if (!ok && !onlyInstalled) { failTx(path, PK_ERR_NO_NETWORK, err); return; }
                    bool missing = false;
                    if (!onlyInstalled) {
                        for (const auto &n : names)
                            if (!packages.contains(n) && !repoByName.contains(n)) { missing = true; break; }
                    }
                    if (missing && !storeLoaded) {
                        fetchRepo("store", storeBase, storeQuery, true, false, [emitResolved](bool, const QString &) {
                            emitResolved();
                        });
                    } else emitResolved();
                };
                if (onlyInstalled || appsLoaded) afterApps(true, {});
                else fetchRepo("apps", appsBase, QString(), false, false, afterApps);
                return true;
            }
            if ((member == "InstallPackages" || member == "UpdatePackages") && msg.signature() == "tas") {
                const QStringList pkgIds = msg.arguments().at(1).toStringList();
                if (!bus.send(msg.createReply())) return false;
                if (pkgIds.isEmpty()) { failTx(path, PK_ERR_PKG_NOT_FOUND, "Empty package list"); return true; }
                const QString mainPkg = pkgIds.first().section(';', 0, 0);
                auto proceed = [this, path, mainPkg](bool ok, const QString &err) {
                    if (!ok) { failTx(path, PK_ERR_NO_NETWORK, err); return; }
                    auto afterStore = [this, path, mainPkg](bool, const QString &) {
                        if (!repoByName.contains(mainPkg)) {
                            failTx(path, PK_ERR_PKG_NOT_FOUND, "Package not found in Sailfish 5.2.0.22 / Harbour repos: " + mainPkg);
                            return;
                        }
                        bool needJolla = false;
                        for (const auto &req : repoByName[mainPkg].requiresList) {
                            if (!shouldSkipReq(req) && !repoByName.contains(req) && !provideToPkg.contains(req)) {
                                needJolla = true;
                                break;
                            }
                        }
                        auto startPlan = [this, path, mainPkg](bool, const QString &) {
                            const QStringList plan = resolveDepPlan(mainPkg);
                            fprintf(stderr, "SFOS_PK_PLAN=%s deps=%s\n", qPrintable(mainPkg), qPrintable(plan.join(",")));
                            runInstallPlan(path, mainPkg, plan);
                        };
                        if (needJolla && !jollaLoaded) fetchRepo("jolla", jollaBase, QString(), false, false, startPlan);
                        else startPlan(true, {});
                    };
                    if (!repoByName.contains(mainPkg) && !storeLoaded)
                        fetchRepo("store", storeBase, storeQuery, true, false, afterStore);
                    else afterStore(true, {});
                };
                if (appsLoaded) proceed(true, {});
                else fetchRepo("apps", appsBase, QString(), false, false, proceed);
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
                    QFile::remove("usr/share/applications/" + appId + ".desktop");
                    QFile::remove(appId);
                    QDir(QDir::homePath() + "/local-apps/" + appId).removeRecursively();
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
        }
        return bus.send(msg.createErrorReply(QDBusError::NotSupported, "Unsupported PackageKit operation: " + msg.member()));
    }
};
