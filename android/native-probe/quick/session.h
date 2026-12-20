#pragma once
#include <QtCore/qprocess.h>
#include "keyguard.h"

class SessionBus {
    QProcess daemon, system, dconf;
public:
    AndroidKeyguard keyguard{nullptr};
    bool start();
    ~SessionBus();
    static bool checkOwner();
};
