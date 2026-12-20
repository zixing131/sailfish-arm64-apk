#pragma once
#include <QtCore/qobject.h>
#include <QtDBus/qdbusserver.h>

// Read-only reflection of the Android user's Keyguard for this app's private, ephemeral device bus.
// Authentication, credential enrollment and changes are handled exclusively by Android.
class AndroidKeyguard : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.nemomobile.devicelock.DeviceLock")
    Q_PROPERTY(bool Enabled READ enabled)
    Q_PROPERTY(uint State READ state)
    Q_PROPERTY(bool Unlocking READ unlocking)
public:
    explicit AndroidKeyguard(QObject *parent);
    bool listen();
    bool enabled() const { return secured; }
    bool unlocking() const { return false; }
    void update(unsigned flags);
public slots:
    Q_SCRIPTABLE uint state() const { return locked ? 1u : 0u; }
signals:
    Q_SCRIPTABLE void stateChanged(uint state);
private:
    bool secured = false;
    bool locked = true;
    QDBusServer *server = nullptr;
    QStringList peers;
};
