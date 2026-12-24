#include <QtCore/qdatastream.h>
#include <QtCore/qdir.h>
#include <QtCore/qfile.h>
#include <QtCore/qpointer.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qset.h>
#include <QtCore/qtimer.h>
#include <QtGui/qguiapplication.h>
#include <QtMultimedia/qabstractvideosurface.h>
#include <QtMultimedia/qcameracontrol.h>
#include <QtMultimedia/qcameraflashcontrol.h>
#include <QtMultimedia/qcameraimagecapturecontrol.h>
#include <QtMultimedia/qcamerainfocontrol.h>
#include <QtMultimedia/qcameraviewfindersettingscontrol.h>
#include <QtMultimedia/qimageencodercontrol.h>
#include <QtMultimedia/qmediaencodersettings.h>
#include <QtMultimedia/qmediaserviceproviderplugin.h>
#include <QtMultimedia/qmediavideoprobecontrol.h>
#include <QtMultimedia/qvideodeviceselectorcontrol.h>
#include <QtMultimedia/qvideorenderercontrol.h>
#include <QtMultimedia/qvideosurfaceformat.h>
#include <QtNetwork/qlocalsocket.h>
#include <cstdio>
#include <cstring>

namespace {
struct Lens {
    QCamera::Position face = QCamera::UnspecifiedPosition;
    int orientation = 0;     // Qt QCameraInfo::orientation() (CCW degrees to natural display)
    int rawOrientation = 0;  // Android Camera2 SENSOR_ORIENTATION (CW degrees)
    QSize preview, photo, video;
    quint8 focus = 0;
    QString description() const {
        if (face == QCamera::UnspecifiedPosition) return {};
        return face == QCamera::FrontFace ? QStringLiteral("Front camera") : QStringLiteral("Rear camera");
    }
};

// Android IDs never cross the socket. A session uses the same indices as HostCamera's immutable list.
QList<Lens> readLenses() {
    QFile file("cameras");
    if (!file.open(QIODevice::ReadOnly)) return {};
    QDataStream data(&file);
    quint8 count;
    data >> count;
    if (data.status() != QDataStream::Ok || count > 16 || file.size() != 1 + 16 * count) return {};
    QList<Lens> result;
    for (int i = 0; i < count; i++) {
        quint8 face;
        quint16 angle, w, h, pw, ph, vw, vh;
        quint8 focus;
        data >> face >> angle >> w >> h >> pw >> ph >> vw >> vh >> focus;
        if (data.status() != QDataStream::Ok || focus > 7 || (focus & 3) == 2) return {};
        if (data.status() != QDataStream::Ok || (face != 1 && face != 2) || angle >= 360 || angle % 90
                || !w || !h || ((w | h) & 1) || uint(w) * h > 640 * 480 || !pw || !ph || uint(pw) * ph > 13000000) return {};
        if ((vw || vh) && (vw < 640 || vw > 1280 || ((vw | vh) & 1) || vw * 9 != vh * 16)) return {};
        int qtAngle = (360 - angle) % 360;
        result.append(Lens{face == 1 ? QCamera::BackFace : QCamera::FrontFace, qtAngle, angle, {w, h}, {pw, ph}, {vw, vh}, focus});
    }
    fprintf(stderr, "SFOS_CAMERA_DEVICES=%d\n", result.size());
    return result;
}

class Selector final : public QVideoDeviceSelectorControl {
    int index = 0;
public:
    const QList<Lens> lenses;
    explicit Selector(const QList<Lens> &list) : lenses(list) {}
    int deviceCount() const override { return lenses.size(); }
    int defaultDevice() const override { return 0; }
    int selectedDevice() const override { return index; }
    const Lens &current() const { return lenses.at(index); }
    QString deviceName(int i) const override { return i >= 0 && i < deviceCount() ? QString::number(i) : QString(); }
    QString deviceDescription(int i) const override { return deviceName(i).isEmpty() ? QString() : lenses.at(i).description(); }
    void setSelectedDevice(int i) override {
        if (i == index || i < 0 || i >= deviceCount()) return;
        index = i;
        emit selectedDeviceChanged(i);
        emit selectedDeviceChanged(deviceName(i));
    }
};

}

#include "recorder.h"
#include "focus.h"

namespace {
Lens lookup(const QList<Lens> &list, const QByteArray &id) {
    int i = id.toInt();
    return id == QByteArray::number(i) ? list.value(i) : Lens{};
}

class Info final : public QCameraInfoControl {
    const Selector &selector;
public:
    explicit Info(const Selector &s) : selector(s) {}
    QCamera::Position cameraPosition(const QString &id) const override { return lookup(selector.lenses, id.toLatin1()).face; }
    int cameraOrientation(const QString &id) const override { return lookup(selector.lenses, id.toLatin1()).orientation; }
};

class Viewfinder final : public QCameraViewfinderSettingsControl2 {
    const Selector &selector;
public:
    explicit Viewfinder(const Selector &s) : selector(s) {}
    QCameraViewfinderSettings viewfinderSettings() const override {
        QCameraViewfinderSettings settings;
        settings.setResolution(selector.current().preview);
        settings.setPixelFormat(QVideoFrame::Format_YUV420P);
        settings.setPixelAspectRatio(1, 1);
        settings.setMinimumFrameRate(30.0);
        settings.setMaximumFrameRate(30.0);
        return settings;
    }
    QList<QCameraViewfinderSettings> supportedViewfinderSettings() const override { return {viewfinderSettings()}; }
    void setViewfinderSettings(const QCameraViewfinderSettings &) override {} // One negotiated stream per lens.
};

class ViewfinderV1 final : public QCameraViewfinderSettingsControl {
    const Selector &selector;
public:
    explicit ViewfinderV1(const Selector &s) : selector(s) {}
    bool isViewfinderParameterSupported(ViewfinderParameter p) const override {
        return p == Resolution || p == PixelAspectRatio || p == PixelFormat
            || p == MinimumFrameRate || p == MaximumFrameRate;
    }
    QVariant viewfinderParameter(ViewfinderParameter p) const override {
        switch (p) {
        case Resolution: return selector.current().preview;
        case PixelAspectRatio: return QSize(1, 1);
        case PixelFormat: return QVariant::fromValue(QVideoFrame::Format_YUV420P);
        case MinimumFrameRate:
        case MaximumFrameRate: return 30.0;
        default: return {};
        }
    }
    void setViewfinderParameter(ViewfinderParameter, const QVariant &) override {}
};

class FlashControl final : public QCameraFlashControl {
    QCameraExposure::FlashModes current = QCameraExposure::FlashOff;
    int pendingCmd = 0; // 7 = torch on, 8 = torch off
public:
    QCameraExposure::FlashModes flashMode() const override { return current; }
    void setFlashMode(QCameraExposure::FlashModes mode) override {
        const bool wantTorch = (mode & (QCameraExposure::FlashTorch | QCameraExposure::FlashVideoLight)) != 0;
        const bool hadTorch = (current & (QCameraExposure::FlashTorch | QCameraExposure::FlashVideoLight)) != 0;
        current = mode;
        if (wantTorch != hadTorch) pendingCmd = wantTorch ? 7 : 8;
    }
    bool isFlashModeSupported(QCameraExposure::FlashModes mode) const override {
        return mode == QCameraExposure::FlashOff || mode == QCameraExposure::FlashAuto
            || mode == QCameraExposure::FlashTorch || mode == QCameraExposure::FlashVideoLight;
    }
    bool isFlashReady() const override { return true; }
    int takeCommand() {
        int c = pendingCmd;
        pendingCmd = 0;
        return c;
    }
    void reset() {
        current = QCameraExposure::FlashOff;
        pendingCmd = 0;
    }
};

class VideoProbe final : public QMediaVideoProbeControl {
public:
    explicit VideoProbe(QObject *parent = nullptr) : QMediaVideoProbeControl(parent) {}
};

class Encoder final : public QImageEncoderControl {
    const Selector &selector;
public:
    explicit Encoder(const Selector &s) : selector(s) {}
    QStringList supportedImageCodecs() const override { return {"jpeg"}; }
    QString imageCodecDescription(const QString &codec) const override { return codec == "jpeg" ? "JPEG" : QString(); }
    QList<QSize> supportedResolutions(const QImageEncoderSettings &settings, bool *continuous) const override {
        if (continuous) *continuous = false;
        if (!settings.codec().isEmpty() && settings.codec() != "jpeg") return {};
        return {selector.current().photo};
    }
    QImageEncoderSettings imageSettings() const override {
        QImageEncoderSettings settings;
        settings.setCodec("jpeg");
        settings.setResolution(selector.current().photo);
        return settings;
    }
    void setImageSettings(const QImageEncoderSettings &) override {} // Camera2's fixed JPEG output.
};

class Renderer final : public QVideoRendererControl {
    QPointer<QAbstractVideoSurface> target;
    QByteArray scratch, rotated;
    QVideoFrame::PixelFormat negotiated = QVideoFrame::Format_Invalid;
    static void transformPlane(const uchar *src, int sw, int sh, uchar *dst, int rotCw, bool mirrorX) {
        const bool swap = (rotCw == 90 || rotCw == 270);
        const int dw = swap ? sh : sw;
        const int dh = swap ? sw : sh;
        for (int y = 0; y < dh; ++y) {
            uchar *row = dst + y * dw;
            for (int x = 0; x < dw; ++x) {
                const int mx = mirrorX ? (dw - 1 - x) : x;
                int sx, sy;
                switch (rotCw) {
                case 90:  sx = y;          sy = sh - 1 - mx; break;
                case 180: sx = sw - 1 - mx; sy = sh - 1 - y;  break;
                case 270: sx = sw - 1 - y; sy = mx;          break;
                default:  sx = mx;         sy = y;           break;
                }
                row[x] = src[sy * sw + sx];
            }
        }
    }
    static QVideoFrame::PixelFormat pickFormat(QAbstractVideoSurface *s) {
        const auto fmts = s->supportedPixelFormats();
        if (fmts.isEmpty() || fmts.contains(QVideoFrame::Format_YUV420P)) return QVideoFrame::Format_YUV420P;
        if (fmts.contains(QVideoFrame::Format_NV21)) return QVideoFrame::Format_NV21;
        if (fmts.contains(QVideoFrame::Format_NV12)) return QVideoFrame::Format_NV12;
        if (fmts.contains(QVideoFrame::Format_Y8)) return QVideoFrame::Format_Y8;
        if (fmts.contains(QVideoFrame::Format_RGB32)) return QVideoFrame::Format_RGB32;
        if (fmts.contains(QVideoFrame::Format_ARGB32)) return QVideoFrame::Format_ARGB32;
        return QVideoFrame::Format_YUV420P;
    }
    static QVideoFrame convertYuv420p(const uchar *yuv, int w, int h, QVideoFrame::PixelFormat dstFmt) {
        const int yBytes = w * h;
        const int uvBytes = (w / 2) * (h / 2);
        const uchar *yPlane = yuv;
        const uchar *uPlane = yuv + yBytes;
        const uchar *vPlane = yuv + yBytes + uvBytes;
        if (dstFmt == QVideoFrame::Format_YUV420P) {
            QVideoFrame frame(yBytes + 2 * uvBytes, QSize(w, h), w, dstFmt);
            if (frame.map(QAbstractVideoBuffer::WriteOnly)) {
                memcpy(frame.bits(), yuv, size_t(yBytes + 2 * uvBytes));
                frame.unmap();
            }
            return frame;
        }
        if (dstFmt == QVideoFrame::Format_NV21 || dstFmt == QVideoFrame::Format_NV12) {
            QVideoFrame frame(yBytes + 2 * uvBytes, QSize(w, h), w, dstFmt);
            if (frame.map(QAbstractVideoBuffer::WriteOnly)) {
                uchar *dst = frame.bits();
                memcpy(dst, yPlane, size_t(yBytes));
                uchar *uvDst = dst + yBytes;
                const bool nv21 = (dstFmt == QVideoFrame::Format_NV21);
                for (int i = 0; i < uvBytes; ++i) {
                    uvDst[2 * i]     = nv21 ? vPlane[i] : uPlane[i];
                    uvDst[2 * i + 1] = nv21 ? uPlane[i] : vPlane[i];
                }
                frame.unmap();
            }
            return frame;
        }
        if (dstFmt == QVideoFrame::Format_Y8) {
            QVideoFrame frame(yBytes, QSize(w, h), w, dstFmt);
            if (frame.map(QAbstractVideoBuffer::WriteOnly)) {
                memcpy(frame.bits(), yPlane, size_t(yBytes));
                frame.unmap();
            }
            return frame;
        }
        // RGB32 / ARGB32 (little-endian BGRA in Qt).
        QVideoFrame frame(w * h * 4, QSize(w, h), w * 4, dstFmt);
        if (frame.map(QAbstractVideoBuffer::WriteOnly)) {
            uchar *dst = frame.bits();
            const int cw = w / 2;
            for (int y = 0; y < h; ++y) {
                const uchar *yr = yPlane + y * w;
                const uchar *ur = uPlane + (y >> 1) * cw;
                const uchar *vr = vPlane + (y >> 1) * cw;
                uchar *out = dst + y * w * 4;
                for (int x = 0; x < w; ++x) {
                    const int c = int(yr[x]) - 16;
                    const int d = int(ur[x >> 1]) - 128;
                    const int e = int(vr[x >> 1]) - 128;
                    const int yv = 298 * c;
                    int r = (yv + 409 * e + 128) >> 8;
                    int g = (yv - 100 * d - 208 * e + 128) >> 8;
                    int b = (yv + 516 * d + 128) >> 8;
                    out[0] = uchar(b < 0 ? 0 : (b > 255 ? 255 : b));
                    out[1] = uchar(g < 0 ? 0 : (g > 255 ? 255 : g));
                    out[2] = uchar(r < 0 ? 0 : (r > 255 ? 255 : r));
                    out[3] = 255;
                    out += 4;
                }
            }
            frame.unmap();
        }
        return frame;
    }
public:
    QAbstractVideoSurface *surface() const override { return target; }
    void setSurface(QAbstractVideoSurface *s) override {
        if (s != target) stop();
        target = s;
        negotiated = QVideoFrame::Format_Invalid;
    }
    QVideoFrame::PixelFormat negotiatedFormat() const { return negotiated; }
    void stop() { if (target && target->isActive()) target->stop(); }
    bool present(QLocalSocket &socket, QSize size, int length, QVideoFrame::PixelFormat format = QVideoFrame::Format_YUV420P,
                 int rotCw = 0, bool mirrored = false, const QSet<VideoProbe *> *probes = nullptr) {
        if (format != QVideoFrame::Format_YUV420P) {
            QVideoFrame frame(length, size, size.width() * (format == QVideoFrame::Format_RGB32 ? 4 : 1), format);
            if (!frame.map(QAbstractVideoBuffer::WriteOnly)) return false;
            bool read = frame.mappedBytes() == length && socket.read(reinterpret_cast<char *>(frame.bits()), length) == length;
            frame.unmap();
            if (!read) return false;
            if (probes) for (auto *p : *probes) emit p->videoFrameProbed(frame);
            if (!target) return true;
            if (!target->isActive() && !target->start(QVideoSurfaceFormat(size, frame.pixelFormat()))) return false;
            return target->present(frame);
        }
        scratch.resize(length);
        if (socket.read(scratch.data(), length) != length) return false;
        const bool needTransform = (rotCw != 0 || mirrored);
        const bool swap = (rotCw == 90 || rotCw == 270);
        const QSize dstSize = needTransform
            ? QSize(swap ? size.height() : size.width(), swap ? size.width() : size.height())
            : size;
        const uchar *yuvPtr = reinterpret_cast<const uchar *>(scratch.constData());
        if (needTransform) {
            rotated.resize(length);
            uchar *dst = reinterpret_cast<uchar *>(rotated.data());
            const int sw = size.width(), sh = size.height();
            const int yBytes = sw * sh;
            const int uvBytes = (sw / 2) * (sh / 2);
            transformPlane(yuvPtr, sw, sh, dst, rotCw, mirrored);
            transformPlane(yuvPtr + yBytes, sw / 2, sh / 2, dst + yBytes, rotCw, mirrored);
            transformPlane(yuvPtr + yBytes + uvBytes, sw / 2, sh / 2, dst + yBytes + uvBytes, rotCw, mirrored);
            yuvPtr = dst;
        }
        const bool hasProbes = probes && !probes->isEmpty();
        QVideoFrame yuvFrame;
        if (hasProbes) {
            yuvFrame = convertYuv420p(yuvPtr, dstSize.width(), dstSize.height(), QVideoFrame::Format_YUV420P);
            for (auto *p : *probes) emit p->videoFrameProbed(yuvFrame);
        }
        if (!target) return true;
        const auto dstFmt = pickFormat(target);
        negotiated = dstFmt;
        if (!target->isActive()) {
            if (!target->start(QVideoSurfaceFormat(dstSize, dstFmt))) return false;
        } else if (target->surfaceFormat().frameSize() != dstSize || target->surfaceFormat().pixelFormat() != dstFmt) {
            target->stop();
            if (!target->start(QVideoSurfaceFormat(dstSize, dstFmt))) return false;
        }
        if (dstFmt == QVideoFrame::Format_YUV420P && yuvFrame.isValid()) return target->present(yuvFrame);
        QVideoFrame outFrame = convertYuv420p(yuvPtr, dstSize.width(), dstSize.height(), dstFmt);
        return outFrame.isValid() && target->present(outFrame);
    }
};

class Capture final : public QCameraImageCaptureControl {
    int sequence = 0;
    bool active = false;
    QString requestedPath;
public:
    int pending = 0;
    bool isReadyForCapture() const override { return active && !pending; }
    QCameraImageCapture::DriveMode driveMode() const override { return QCameraImageCapture::SingleImageCapture; }
    void setDriveMode(QCameraImageCapture::DriveMode) override {}
    int capture(const QString &location) override {
        if (!isReadyForCapture()) {
            emit error(-1, QCameraImageCapture::NotReadyError, "Camera not ready");
            return -1;
        }
        requestedPath = location.trimmed();
        pending = ++sequence;
        emit readyForCaptureChanged(false);
        return pending;
    }
    void cancelCapture() override {
        if (!pending) return;
        int id = pending;
        pending = 0;
        requestedPath.clear();
        emit error(id, QCameraImageCapture::ResourceError, "Capture interrupted");
        if (active) emit readyForCaptureChanged(true);
    }
    void setActive(bool running) {
        if (running == active) return;
        active = running;
        if (!active) cancelCapture();
        emit readyForCaptureChanged(isReadyForCapture());
    }
    bool saved(const QByteArray &name, int id) {
        if (id != pending) return true;
        static const QRegularExpression pattern("\\A[0-9]{8}_[0-9]{6}_[0-9]{3}\\.jpg\\z");
        const QString leaf = QString::fromLatin1(name);
        if (!pattern.match(leaf).hasMatch()) return false;
        const QString path = QDir::home().absoluteFilePath("Pictures/Camera/" + leaf);
        const QFileInfo file(path);
        if (!file.isFile() || file.isSymLink() || file.size() == 0
                || file.canonicalPath() != QDir::home().canonicalPath() + "/Pictures/Camera") return false;
        QString finalPath = path;
        const QString want = requestedPath;
        requestedPath.clear();
        if (!want.isEmpty()) {
            QString dest = want;
            if (QFileInfo(dest).isDir() || dest.endsWith('/')) {
                dest = QDir(dest).absoluteFilePath(leaf);
            } else if (!dest.startsWith('/')) {
                dest = QDir::home().absoluteFilePath("Pictures/Camera/" + dest);
            }
            if (!dest.endsWith(".jpg", Qt::CaseInsensitive) && !dest.endsWith(".jpeg", Qt::CaseInsensitive))
                dest += ".jpg";
            if (dest != path) {
                QDir().mkpath(QFileInfo(dest).absolutePath());
                QFile::remove(dest);
                if (QFile::rename(path, dest)) {
                    finalPath = dest;
                } else if (QFile::copy(path, dest)) {
                    QFile::remove(path);
                    finalPath = dest;
                }
            }
        }
        pending = 0;
        emit imageExposed(id);
        emit imageSaved(id, finalPath);
        emit readyForCaptureChanged(isReadyForCapture());
        return true;
    }
};

class Control final : public QCameraControl {
    const Selector &selector;
    const Recorder &recorder;
    QCamera::State requested = QCamera::UnloadedState;
    QCamera::Status actual = QCamera::UnloadedStatus;
    QCamera::CaptureModes mode = QCamera::CaptureStillImage;
public:
    Control(const Selector &s, const Recorder &r) : selector(s), recorder(r) {}
    QCamera::State state() const override { return requested; }
    QCamera::Status status() const override { return actual; }
    void setState(QCamera::State state) override {
        if (requested == state && !(state == QCamera::ActiveState && actual == QCamera::UnavailableStatus)) return;
        requested = state;
        emit stateChanged(state);
    }
    void update(QCamera::Status status) {
        if (actual == status) return;
        actual = status;
        emit statusChanged(status);
    }
    QCamera::CaptureModes captureMode() const override { return mode; }
    bool isCaptureModeSupported(QCamera::CaptureModes value) const override {
        return value == QCamera::CaptureStillImage || (value == QCamera::CaptureVideo && !selector.current().video.isEmpty());
    }
    void setCaptureMode(QCamera::CaptureModes value) override {
        if (mode == value) return;
        if (!isCaptureModeSupported(value)) return emit error(QCamera::NotSupportedFeatureError, "Unsupported capture mode");
        if (recorder.state() != QMediaRecorder::StoppedState) return emit error(QCamera::InvalidRequestError, "Recording in progress");
        mode = value;
        emit captureModeChanged(mode);
    }
    bool canChangeProperty(PropertyChangeType, QCamera::Status) const override { return true; }
};

class CameraService final : public QMediaService {
    Selector selector;
    Info info;
    Viewfinder viewfinder;
    ViewfinderV1 viewfinderV1;
    FlashControl flash;
    Encoder encoder;
    Renderer renderer;
    QSet<VideoProbe *> probes;
    Capture capture;
    VideoEncoder video;
    AudioEncoder audio;
    Container container;
    Recorder recorder;
    FocusControl focus;
    FocusLock locks;
    Control control;
    QLocalSocket socket;
    QTimer timeout;
    int length = 0, still = 0, command = 0, focusResult = 0, previewsSinceCapture = 0;
    bool streaming = false;

    void updateMode() {
        bool active = streaming && control.status() == QCamera::ActiveStatus;
        capture.setActive(active && control.captureMode() == QCamera::CaptureStillImage);
        locks.setActive(active && control.captureMode() == QCamera::CaptureStillImage);
        recorder.available(active && control.captureMode() == QCamera::CaptureVideo && !selector.current().video.isEmpty());
    }

    void stop() {
        streaming = false;
        timeout.stop();
        socket.abort();
        length = still = command = previewsSinceCapture = 0;
        capture.setActive(false);
        locks.setActive(false, false);
        recorder.available(false);
        renderer.stop();
        for (auto *p : probes) emit p->flush();
    }
    void failed() {
        if (!streaming) return;
        stop();
        control.update(QCamera::UnavailableStatus);
        fprintf(stderr, "SFOS_CAMERA_UNAVAILABLE\n");
        emit control.error(QCamera::InvalidRequestError, "Android camera unavailable or permission denied");
    }
    void sync() {
        stop();
        if (!control.isCaptureModeSupported(control.captureMode())) control.setCaptureMode(QCamera::CaptureStillImage);
        if (control.state() == QCamera::UnloadedState) return control.update(QCamera::UnloadedStatus);
        if (QGuiApplication::applicationState() != Qt::ApplicationActive) {
            // Settle quietly to LoadedStatus while backgrounded; bouncing LoadingStatus -> singleShot(0)
            // -> LoadedStatus causes jolla-camera's QML state watcher to re-request ActiveState in a 100% CPU loop.
            control.update(QCamera::LoadedStatus);
            return;
        }
        if (control.state() == QCamera::LoadedState) {
            if (control.status() == QCamera::LoadedStatus) return;
            // Synchronous readiness re-enters CaptureView's cameraState binding before it can request ActiveState.
            control.update(QCamera::LoadingStatus);
            QTimer::singleShot(0, this, [this] {
                if (control.status() == QCamera::LoadingStatus) control.update(QCamera::LoadedStatus);
            });
            return;
        }
        streaming = true;
        control.update(QCamera::StartingStatus);
        timeout.start(12000);
        socket.connectToServer(QDir::current().absoluteFilePath("camera"));
    }
    void request() {
        if (!streaming) return;
        // Interleave at least 5 live preview frames between continuous still captures (e.g. SailAuth QR scan loop)
        // so synchronous captureToLocation() in onReadyForCaptureChanged never starves the viewfinder.
        still = (capture.pending && previewsSinceCapture >= 5) ? capture.pending : 0;
        length = 0;
        command = flash.takeCommand();
        if (!command) command = locks.takeCommand();
        if (!command) command = still ? 1 : recorder.takeCommand();
        if (!socket.putChar(char(command))) return failed();
        if (command == 5) {
            auto point = focus.customFocusPoint();
            QDataStream data(&socket);
            data << quint8(focus.focusPointMode() == QCameraFocus::FocusPointCustom)
                 << quint16(qRound(point.x() * 65535)) << quint16(qRound(point.y() * 65535));
            if (data.status() != QDataStream::Ok) return failed();
        }
        timeout.start(12000);
    }
    void receive() {
        if (!streaming) return;
        const auto size = selector.current().preview;
        if (!length) {
            if (socket.bytesAvailable() < 4) return;
            qint32 bytes;
            QDataStream(&socket) >> bytes;
            if (!command) {
                focusResult = quint32(bytes) >> 24;
                if (focusResult > 3) return failed();
                bytes &= 0xffffff;
            }
            if (bytes <= 0 || (command ? bytes > 64 : bytes != size.width() * size.height() * 3 / 2)) return failed();
            length = bytes;
        }
        if (socket.bytesAvailable() < length) return;
        if (command == 7 || command == 8) {
            if (socket.read(length).isEmpty()) return failed();
        } else if (command == 5 || command == 6) {
            if (socket.read(length) != (command == 5 ? "searching" : "reset")) return failed();
        } else if (command >= 2) {
            if (!recorder.reply(command, socket.read(length))) return failed();
        } else if (still) {
            previewsSinceCapture = 0;
            if (!capture.saved(socket.read(length), still)) return failed();
        } else {
            const auto &lens = selector.current();
            const bool mirrored = (lens.face == QCamera::FrontFace);
            if (!renderer.present(socket, size, length, QVideoFrame::Format_YUV420P, lens.rawOrientation, mirrored, &probes)) return failed();
            if (previewsSinceCapture < 1000) previewsSinceCapture++;
            locks.result(focusResult);
            if (control.status() != QCamera::ActiveStatus) {
                fprintf(stderr, "SFOS_CAMERA_PREVIEW=%dx%d fmt=%d probes=%d\n",
                        size.width(), size.height(), int(renderer.negotiatedFormat()), probes.size());
                locks.setActive(control.captureMode() == QCamera::CaptureStillImage);
                control.update(QCamera::ActiveStatus);
                updateMode();
            }
        }
        request();
    }
public:
    explicit CameraService(const QList<Lens> &lenses) : QMediaService(nullptr), selector(lenses), info(selector),
            viewfinder(selector), viewfinderV1(selector), encoder(selector), video(selector), focus(selector), locks(focus), control(selector, recorder) {
        socket.setReadBufferSize(640 * 480 * 3 / 2 + 4);
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, &CameraService::failed);
        connect(&control, &QCameraControl::stateChanged, this, &CameraService::sync);
        connect(&control, &QCameraControl::captureModeChanged, this, &CameraService::updateMode);
        connect(&selector, static_cast<void (QVideoDeviceSelectorControl::*)(int)>(
                &QVideoDeviceSelectorControl::selectedDeviceChanged), this, [this] { flash.reset(); sync(); focus.reset(); });
        if (auto *gui = qobject_cast<QGuiApplication *>(QCoreApplication::instance()))
            connect(gui, &QGuiApplication::applicationStateChanged, this, &CameraService::sync);
        connect(&socket, &QLocalSocket::connected, this, [this] {
            if (!socket.putChar(char(selector.selectedDevice()))) return failed();
            request();
        });
        connect(&socket, &QLocalSocket::readyRead, this, &CameraService::receive);
        connect(&socket, &QLocalSocket::disconnected, this, &CameraService::failed);
        connect(&socket, static_cast<void (QLocalSocket::*)(QLocalSocket::LocalSocketError)>(&QLocalSocket::error),
                this, &CameraService::failed);
    }
    ~CameraService() override { stop(); }
    QMediaControl *requestControl(const char *id) override {
        if (!qstrcmp(id, QCameraControl_iid)) return &control;
        if (!qstrcmp(id, QCameraFocusControl_iid)) return &focus;
        if (!qstrcmp(id, QCameraLocksControl_iid)) return &locks;
        if (!qstrcmp(id, QCameraInfoControl_iid)) return &info;
        if (!qstrcmp(id, QVideoDeviceSelectorControl_iid)) return &selector;
        if (!qstrcmp(id, QVideoRendererControl_iid)) return &renderer;
        if (!qstrcmp(id, QCameraViewfinderSettingsControl2_iid)) return &viewfinder;
        if (!qstrcmp(id, QCameraViewfinderSettingsControl_iid)) return &viewfinderV1;
        if (!qstrcmp(id, QCameraFlashControl_iid)) return &flash;
        if (!qstrcmp(id, QMediaVideoProbeControl_iid)) {
            auto *probe = new VideoProbe(this);
            probes.insert(probe);
            return probe;
        }
        if (!qstrcmp(id, QImageEncoderControl_iid)) return &encoder;
        if (!qstrcmp(id, QCameraImageCaptureControl_iid)) return &capture;
        if (!qstrcmp(id, QMediaRecorderControl_iid)) return &recorder;
        if (!qstrcmp(id, QVideoEncoderSettingsControl_iid)) return &video;
        if (!qstrcmp(id, QAudioEncoderSettingsControl_iid)) return &audio;
        if (!qstrcmp(id, QMediaContainerControl_iid)) return &container;
        return nullptr;
    }
    void releaseControl(QMediaControl *c) override {
        if (c == &renderer) {
            renderer.setSurface(nullptr);
        } else if (auto *p = dynamic_cast<VideoProbe *>(c)) {
            probes.remove(p);
            delete p;
        }
    }
};
}

#include "player.h"

namespace {
class AudioPreviewControl final : public QMediaPlayerControl {
    using Player = QMediaPlayer;
    QLocalSocket socket;
    QMediaContent content;
    Player::State current = Player::StoppedState;
    Player::MediaStatus status = Player::NoMedia;
    qint64 length = 0;
    int level = 100;
    bool silent = false;
    bool headerRead = false;

    void setStatus(Player::MediaStatus v) { if (status != v) { status = v; emit mediaStatusChanged(status); } }
    void setState(Player::State v) { if (current != v) { current = v; emit stateChanged(current); } }
    void resetSocket() {
        headerRead = false;
        if (socket.state() != QLocalSocket::UnconnectedState) socket.abort();
    }
    QString localPath() const {
        const QUrl u = content.canonicalUrl();
        if (u.isLocalFile()) return u.toLocalFile();
        const QString s = u.toString();
        return s.startsWith('/') ? s : QString();
    }
public:
    AudioPreviewControl() {
        connect(&socket, &QLocalSocket::connected, this, [this] {
            const QByteArray path = localPath().toUtf8();
            if (path.isEmpty() || path.size() > 1024) { stop(); return; }
            QByteArray pkt;
            QDataStream ds(&pkt, QIODevice::WriteOnly);
            ds << quint8('A') << quint16(path.size());
            pkt.append(path);
            if (socket.write(pkt) != pkt.size()) stop();
        });
        connect(&socket, &QLocalSocket::readyRead, this, [this] {
            while (socket.bytesAvailable() >= 4) {
                qint32 v = 0;
                QDataStream(&socket) >> v;
                if (!headerRead) {
                    headerRead = true;
                    length = qMax<qint64>(0, v);
                    emit durationChanged(length);
                    emit audioAvailableChanged(true);
                    setStatus(Player::LoadedMedia);
                } else if (v < 0) {
                    resetSocket();
                    setState(Player::StoppedState);
                    setStatus(Player::EndOfMedia);
                    break;
                }
            }
        });
        connect(&socket, &QLocalSocket::disconnected, this, [this] {
            if (current == Player::PlayingState) {
                setState(Player::StoppedState);
                setStatus(Player::EndOfMedia);
            }
        });
    }
    ~AudioPreviewControl() override { resetSocket(); }
    Player::State state() const override { return current; }
    Player::MediaStatus mediaStatus() const override { return status; }
    qint64 duration() const override { return length; }
    qint64 position() const override { return 0; }
    void setPosition(qint64) override {}
    int volume() const override { return level; }
    void setVolume(int v) override { level = qBound(0, v, 100); emit volumeChanged(level); }
    bool isMuted() const override { return silent; }
    void setMuted(bool v) override { silent = v; emit mutedChanged(silent); }
    int bufferStatus() const override { return 100; }
    bool isAudioAvailable() const override { return !localPath().isEmpty(); }
    bool isVideoAvailable() const override { return false; }
    bool isSeekable() const override { return false; }
    QMediaTimeRange availablePlaybackRanges() const override { return QMediaTimeRange(0, length); }
    qreal playbackRate() const override { return 1; }
    void setPlaybackRate(qreal) override {}
    QMediaContent media() const override { return content; }
    const QIODevice *mediaStream() const override { return nullptr; }
    void setMedia(const QMediaContent &value, QIODevice *) override {
        resetSocket();
        content = value;
        length = 0;
        setState(Player::StoppedState);
        emit mediaChanged(value);
        setStatus(localPath().isEmpty() ? Player::NoMedia : Player::LoadedMedia);
    }
    void play() override {
        if (localPath().isEmpty()) return;
        resetSocket();
        setStatus(Player::LoadingMedia);
        setState(Player::PlayingState);
        socket.connectToServer(QDir::current().absoluteFilePath("video"));
    }
    void pause() override { stop(); }
    void stop() override {
        resetSocket();
        setState(Player::StoppedState);
        if (!localPath().isEmpty()) setStatus(Player::LoadedMedia);
    }
};

class AudioPreviewService final : public QMediaService {
    AudioPreviewControl player;
public:
    AudioPreviewService() : QMediaService(nullptr) {}
    QMediaControl *requestControl(const char *id) override {
        return !qstrcmp(id, QMediaPlayerControl_iid) ? &player : nullptr;
    }
    void releaseControl(QMediaControl *) override {}
};
}

class CameraPlugin final : public QMediaServiceProviderPlugin, public QMediaServiceSupportedDevicesInterface,
        public QMediaServiceDefaultDeviceInterface, public QMediaServiceCameraInfoInterface {
    Q_OBJECT
    Q_INTERFACES(QMediaServiceSupportedDevicesInterface QMediaServiceDefaultDeviceInterface QMediaServiceCameraInfoInterface)
    Q_PLUGIN_METADATA(IID "org.qt-project.qt.mediaserviceproviderfactory/5.0" FILE "camera.json")
    const QList<Lens> lenses = readLenses();
public:
    QMediaService *create(const QString &key) override {
        if (key == Q_MEDIASERVICE_MEDIAPLAYER) {
            if (QFileInfo(QCoreApplication::arguments().first()).fileName() == "jolla-gallery")
                return new PlayerService;
            return new AudioPreviewService;
        }
        return key == Q_MEDIASERVICE_CAMERA && !lenses.isEmpty() ? new CameraService(lenses) : nullptr;
    }
    void release(QMediaService *service) override { delete service; }
    QList<QByteArray> devices(const QByteArray &key) const override {
        QList<QByteArray> ids;
        if (key == Q_MEDIASERVICE_CAMERA) for (int i = 0; i < lenses.size(); i++) ids << QByteArray::number(i);
        return ids;
    }
    QByteArray defaultDevice(const QByteArray &key) const override { return devices(key).value(0); }
    QString deviceDescription(const QByteArray &, const QByteArray &device) override { return lookup(lenses, device).description(); }
    QCamera::Position cameraPosition(const QByteArray &device) const override { return lookup(lenses, device).face; }
    int cameraOrientation(const QByteArray &device) const override { return lookup(lenses, device).orientation; }
};

#include "camera.moc"
