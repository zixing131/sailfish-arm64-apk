#pragma once
#include "child.h"
#include "keyguard.h"

class SessionBus {
    Child daemon, system, dconf;
public:
    AndroidKeyguard keyguard{nullptr};
    bool start();
    ~SessionBus();
    static bool checkOwner();
};
