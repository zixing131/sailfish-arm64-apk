#pragma once
#include <QtMultimedia/qcamerafocuscontrol.h>
#include <QtMultimedia/qcameralockscontrol.h>

namespace {
class FocusControl final : public QCameraFocusControl {
    using Focus = QCameraFocus;
    const Selector &selector;
    Focus::FocusModes mode;
    Focus::FocusPointMode pointMode = Focus::FocusPointAuto;
    QPointF custom{.5, .5};
    QCameraFocusZoneList zones;
public:
    explicit FocusControl(const Selector &s) : selector(s) { reset(); }
    bool automatic() const { return selector.current().focus & 1; }
    bool regions() const { return selector.current().focus & 2; }
    bool continuous() const { return selector.current().focus & 4; }
    void reset() {
        setFocusPointMode(Focus::FocusPointAuto);
        setFocusMode(continuous() ? Focus::ContinuousFocus : automatic() ? Focus::AutoFocus : Focus::InfinityFocus);
    }
    Focus::FocusModes focusMode() const override { return mode; }
    bool isFocusModeSupported(Focus::FocusModes value) const override {
        if (value == Focus::AutoFocus) return automatic();
        if (value == Focus::ContinuousFocus) return continuous();
        return !automatic() && !continuous() && value == Focus::InfinityFocus;
    }
    void setFocusMode(Focus::FocusModes value) override {
        if (value == mode || !isFocusModeSupported(value)) return;
        mode = value;
        emit focusModeChanged(mode);
    }
    Focus::FocusPointMode focusPointMode() const override { return pointMode; }
    bool isFocusPointModeSupported(Focus::FocusPointMode value) const override {
        return value == Focus::FocusPointAuto || (value == Focus::FocusPointCustom && regions());
    }
    void setFocusPointMode(Focus::FocusPointMode value) override {
        if (value == pointMode || !isFocusPointModeSupported(value)) return;
        pointMode = value;
        emit focusPointModeChanged(value);
    }
    QPointF customFocusPoint() const override { return custom; }
    void setCustomFocusPoint(const QPointF &point) override {
        if (point == custom || !regions() || !QRectF(0, 0, 1, 1).contains(point)) return;
        custom = point;
        emit customFocusPointChanged(point);
    }
    QCameraFocusZoneList focusZones() const override { return zones; }
    void indicate(QCamera::LockStatus status) {
        zones.clear();
        if (status != QCamera::Unlocked && pointMode == Focus::FocusPointCustom) {
            const auto size = selector.current().preview;
            const qreal side = qMin(size.width(), size.height()) / 6.0;
            const qreal w = side / size.width(), h = side / size.height();
            QRectF area(qBound(0.0, custom.x() - w/2, 1-w), qBound(0.0, custom.y() - h/2, 1-h), w, h);
            zones.append(QCameraFocusZone(area, status == QCamera::Locked ? QCameraFocusZone::Focused : QCameraFocusZone::Selected));
        }
        emit focusZonesChanged();
    }
};

class FocusLock final : public QCameraLocksControl {
    FocusControl &focus;
    QCamera::LockStatus status = QCamera::Unlocked;
    QTimer timeout;
    int pending = 0;
    bool active = false;
    void change(QCamera::LockStatus value, QCamera::LockChangeReason reason) {
        status = value;
        if (status != QCamera::Searching) timeout.stop();
        focus.indicate(status);
        emit lockStatusChanged(QCamera::LockFocus, status, reason);
    }
public:
    explicit FocusLock(FocusControl &control) : focus(control) {
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, [this] {
            pending = 0;
            result(3);
        });
    }
    QCamera::LockTypes supportedLocks() const override { return focus.automatic() ? QCamera::LockFocus : QCamera::NoLock; }
    QCamera::LockStatus lockStatus(QCamera::LockType type) const override {
        return type == QCamera::LockFocus ? status : QCamera::Unlocked;
    }
    void searchAndLock(QCamera::LockTypes locks) override {
        if (!active || !(locks & supportedLocks()) || status != QCamera::Unlocked) return;
        pending = 5;
        timeout.start(3000);
        change(QCamera::Searching, QCamera::UserRequest);
    }
    void unlock(QCamera::LockTypes locks) override {
        if (!(locks & QCamera::LockFocus) || status == QCamera::Unlocked) return;
        pending = active ? 6 : 0;
        change(QCamera::Unlocked, QCamera::UserRequest);
    }
    void setActive(bool value, bool open = true) {
        active = value;
        if (active) return;
        pending = open && (status != QCamera::Unlocked || pending) ? 6 : 0;
        if (status != QCamera::Unlocked) change(QCamera::Unlocked, QCamera::LockLost);
    }
    int takeCommand() {
        int cmd = pending;
        pending = 0;
        return cmd;
    }
    void result(int state) {
        if (status != QCamera::Searching || pending) return;
        if (state == 2) change(QCamera::Locked, QCamera::LockAcquired);
        if (state == 3) {
            pending = 6;
            change(QCamera::Unlocked, QCamera::LockFailed);
        }
    }
};
}
