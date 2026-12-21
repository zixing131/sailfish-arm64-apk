#pragma once
#include "child.h"
#include "keyguard.h"

class SessionBus {
    Child daemon, system, dconf, timed, profiled, ofono;
public:
    AndroidKeyguard keyguard{nullptr};
    bool start();
    ~SessionBus();
    static bool checkOwner();
};
