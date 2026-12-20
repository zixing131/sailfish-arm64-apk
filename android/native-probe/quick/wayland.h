#pragma once
#include <QtGui/qwindow.h>
#include <QtGui/qimage.h>
#include <QtCore/qcoreevent.h>
#include <QtCompositor/qwaylandcompositor.h>
#include <QtCompositor/qwaylandoutput.h>
#include <QtCore/qprocess.h>

class Session : public QWaylandCompositor {
public:
    explicit Session(QWindow *window);
    void surfaceCreated(QWaylandSurface *surface) override;
    QImage pending;
    bool changed = false;
private:
    QWaylandOutput output;
    QProcess client;
};

int runClient();
