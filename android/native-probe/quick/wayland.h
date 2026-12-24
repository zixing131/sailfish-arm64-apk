#pragma once
#include <QtGui/qwindow.h>
#include <QtGui/qimage.h>
#include <QtCore/qcoreevent.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCompositor/qwaylandcompositor.h>
#include <QtCompositor/qwaylandoutput.h>
#include "child.h"
#include <QtCore/qfile.h>
#include "frame-rows.h"
#include <QtCompositor/qwaylandsurfaceview.h>
#include <map>
#include <memory>

class Session : public QWaylandCompositor {
public:
    explicit Session(QWindow *window);
    ~Session() override;
    bool desktop = false;
    void present(QWaylandSurface *surface, const QImage &image);
    static constexpr int contacts = 10;
    int tick(unsigned op, const quint32 *points);
    void goToSwitcher();
    void restartKeyboard();
    void surfaceCreated(QWaylandSurface *surface) override;
    QImage pending;
    bool changed = false;
    bool missedVsync = false;
    QElapsedTimer frameCallbackTimer;
    qint64 minCallbackNs = 4000000LL;
private:
    QWaylandOutput output;
    Child client, wizard, keyboard;
    std::map<QString, Child> applications;
    void startWizard();
    void startKeyboard();
    void launch(QProcess &process, const QString &binary);
    bool openApplication(const QString &entry);
    bool shuttingDown = false;
    QFile frames;
    const QSize desktopSize;
    const int frameBytes;
    uchar *pixels = nullptr;
    int ahbDesktopFds[2] = {-1, -1};
    uchar *ahbDesktopPtr[2] = {nullptr, nullptr};
    int ahbDesktopStride = 0;
    size_t ahbDesktopBytes = 0;
    bool ahbDesktopReady = false;
    bool writingAhb = false;
    int writing = 0, packing = 0, publishedPacking = -1;
    int radioRequest = 0;
    unsigned pressed = 0;
    FrameRows rows;
    std::unique_ptr<QWaylandSurfaceView> focus;
};

int runClient();
#ifdef SFOS_SESSION
#include <functional>
class QGuiApplication;
int runQmlApp(QGuiApplication &app, const QString &name, const QString &qmlRelPath = QString());
int runXdgOpen(const QString &target);
bool registerHotLocalApp(const QString &app, const QString &mode, const QString &target);
void unregisterHotLocalApp(const QString &app);
void restartMaliitKeyboard();
void setMissingLibRepairHandler(std::function<void(const QString &, const QStringList &, std::function<void()>)> handler);
#endif
