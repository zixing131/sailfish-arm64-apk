#include <QtCore/qcoreapplication.h>
#include <cstdio>
#include "network.h"

namespace {
void initSignonNetwork() {
    if (!configureNetwork())
        fprintf(stderr, "SFOS_SIGNON_NET_ERR=configureNetwork\n");
}
}

Q_COREAPP_STARTUP_FUNCTION(initSignonNetwork)
