#pragma once
#include "child.h"
#include "keyguard.h"

class SessionBus {
    bool startCommunications();
    Child daemon, system, dconf, timed, profiled, ofono, ambience, accounts, history, voice;
public:
    AndroidKeyguard keyguard{nullptr};
    bool start();
    ~SessionBus();
    static bool checkOwner();
    static void syncInstalledDbusServices(bool reloadDaemons = false);
};
