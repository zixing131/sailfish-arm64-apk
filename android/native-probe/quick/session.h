#pragma once
#include <QtCore/qprocess.h>

class SessionBus {
    QProcess daemon;
public:
    bool start();
    ~SessionBus();
    static bool checkOwner();
};
