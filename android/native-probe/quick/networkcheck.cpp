#include <QtCore/qurl.h>
#include <QtNetwork/qhostaddress.h>
#include "network.h"
#include <QtCore/qcoreapplication.h>
#include <QtCore/qcryptographichash.h>
#include <QtCore/qtimer.h>
#include <QtNetwork/qhostinfo.h>
#include <QtNetwork/qnetworkaccessmanager.h>
#include <QtNetwork/qnetworkreply.h>
#include <cstdio>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (!configureNetwork()) return 1;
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
