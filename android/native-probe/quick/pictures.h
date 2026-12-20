#pragma once
#include "child.h"
#include <QtCore/qdir.h>

// Only Gallery waits for its Tracker endpoint. Lipstick and other apps keep running independently.
class PictureIndex {
    Child worker;
public:
    bool start() {
        auto dir = QDir::current();
        worker.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        worker.start(dir.absoluteFilePath("ld-linux-aarch64.so.1"), {"--inhibit-cache", dir.absoluteFilePath("pictures")});
        return worker.waitForReadyRead(5000) && worker.readLine() == "ready\n";
    }
    ~PictureIndex() {
        if (worker.state() == QProcess::NotRunning) return;
        worker.terminate();
        if (!worker.waitForFinished(500)) { worker.kill(); worker.waitForFinished(300); }
    }
};
