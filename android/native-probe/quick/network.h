#pragma once
#include <QtCore/qfile.h>
#include <QtNetwork/qsslconfiguration.h>
#include <QtNetwork/qsslcertificate.h>
#include <QtNetwork/qsslsocket.h>
#include <nss.h>

// Only configure the glibc process: leave Android's resolver and TLS settings alone.
inline bool configureNetwork() {
    if (__nss_configure_lookup("hosts", "sfos") != 0) return false;
    QFile roots(QString::fromUtf8(qgetenv("SSL_CERT_FILE")));
    if (!roots.open(QIODevice::ReadOnly)) return false;
    const auto certificates = QSslCertificate::fromData(roots.readAll());
    if (certificates.isEmpty()) return false;
    auto config = QSslConfiguration::defaultConfiguration();
    config.setCaCertificates(certificates);
    config.setPeerVerifyMode(QSslSocket::VerifyPeer);
    QSslConfiguration::setDefaultConfiguration(config);
    return true;
}
