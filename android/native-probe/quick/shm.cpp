#include <QtCore/qobject.h>
#include <QtCore/qsize.h>
#include <QtGui/qopenglcontext.h>
#include <QtCompositor/private/qwlclientbufferintegration_p.h>
#include <QtCompositor/private/qwlclientbufferintegrationplugin_p.h>

// Qt 5.6 calls the buffer integration on every attach, including non-EGL wl_shm buffers.
class ShmIntegration final : public QtWayland::ClientBufferIntegration {
public:
    void initializeHardware(QtWayland::Display *) override {
        qInfo("SFOS_WAYLAND_INTEGRATION=shm");
    }
    void initialize(wl_resource *resource) override {
        if (!wl_shm_buffer_get(resource)) qFatal("Unsupported Wayland buffer");
    }
    void bindTextureToBuffer(wl_resource *) override {
        qFatal("Wayland shm textures belong to the Android compositor");
    }
};

class ShmPlugin final : public QtWayland::ClientBufferIntegrationPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QtWaylandClientBufferIntegrationFactoryInterface_iid FILE "shm.json")
public:
    QtWayland::ClientBufferIntegration *create(const QString &key, const QStringList &) override {
        return (key == QStringLiteral("sfos-shm") || key == QStringLiteral("wayland-egl"))
            ? new ShmIntegration : nullptr;
    }
};

#include "shm.moc"
