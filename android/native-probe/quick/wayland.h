#pragma once
#include <QtGui/qwindow.h>
#include <QtGui/qimage.h>
#include <QtCore/qcoreevent.h>
#include <QtCompositor/qwaylandcompositor.h>
#include <QtCompositor/qwaylandoutput.h>
#include <QtCore/qprocess.h>
#include <QtCore/qfile.h>
#include <QtCompositor/qwaylandsurfaceview.h>
#include <memory>

class Session : public QWaylandCompositor {
public:
    explicit Session(QWindow *window);
    ~Session() override;
    bool desktop = false;
    void present(QWaylandSurface *surface, const QImage &image);
    int tick(unsigned op, const QPointF &point);
    void surfaceCreated(QWaylandSurface *surface) override;
    QImage pending;
    bool changed = false;
private:
    QWaylandOutput output;
    QProcess client, wizard;
    void startWizard();
    QFile frames;
    uchar *pixels = nullptr;
    int writing = 0;
    std::unique_ptr<QWaylandSurfaceView> focus;
};

int runClient();
