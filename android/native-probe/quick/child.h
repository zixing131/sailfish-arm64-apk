#pragma once
#include <QtCore/qprocess.h>
#include <csignal>
#include <sys/prctl.h>
#include <unistd.h>

// Terminate our own service children if Android reclaims the supervisor before its destructors run.
class Child final : public QProcess {
    const pid_t parentId = getpid();
    void setupChildProcess() override {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM, 0, 0, 0) != 0 || getppid() != parentId) _exit(125);
    }
};
