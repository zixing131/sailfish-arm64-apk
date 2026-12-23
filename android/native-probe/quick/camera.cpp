#include <QtCore/qdatastream.h>
#include <QtCore/qdir.h>
#include <QtCore/qfile.h>
#include <QtCore/qpointer.h>
#include <QtCore/qregularexpression.h>
#include <QtCore/qtimer.h>
#include <QtGui/qguiapplication.h>
#include <QtMultimedia/qabstractvideosurface.h>
#include <QtMultimedia/qcameracontrol.h>
#include <QtMultimedia/qcameraimagecapturecontrol.h>
#include <QtMultimedia/qcamerainfocontrol.h>
#include <QtMultimedia/qcameraviewfindersettingscontrol.h>
#include <QtMultimedia/qimageencodercontrol.h>
#include <QtMultimedia/qmediaencodersettings.h>
#include <QtMultimedia/qmediaserviceproviderplugin.h>
#include <QtMultimedia/qvideodeviceselectorcontrol.h>
#include <QtMultimedia/qvideorenderercontrol.h>
#include <QtMultimedia/qvideosurfaceformat.h>
#include <QtNetwork/qlocalsocket.h>
#include <cstdio>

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
        return settings;
    }
    QList<QCameraViewfinderSettings> supportedViewfinderSettings() const override { return {viewfinderSettings()}; }
    void setViewfinderSettings(const QCameraViewfinderSettings &) override {} // One negotiated stream per lens.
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
    QByteArray scratch;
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
public:
    QAbstractVideoSurface *surface() const override { return target; }
    void setSurface(QAbstractVideoSurface *s) override {
        if (s != target) stop();
        target = s;
    }
    void stop() { if (target && target->isActive()) target->stop(); }
    bool present(QLocalSocket &socket, QSize size, int length, QVideoFrame::PixelFormat format = QVideoFrame::Format_YUV420P,
                 int rotCw = 0, bool mirrored = false) {
        if (format != QVideoFrame::Format_YUV420P || (rotCw == 0 && !mirrored)) {
            QVideoFrame frame(length, size, size.width() * (format == QVideoFrame::Format_RGB32 ? 4 : 1), format);
            if (!frame.map(QAbstractVideoBuffer::WriteOnly)) return false;
            bool read = frame.mappedBytes() == length && socket.read(reinterpret_cast<char *>(frame.bits()), length) == length;
            frame.unmap();
            if (!read || !target) return false;
            if (!target->isActive() && !target->start(QVideoSurfaceFormat(size, frame.pixelFormat()))) return false;
            return target->present(frame);
        }
        scratch.resize(length);
        if (socket.read(scratch.data(), length) != length || !target) return false;
        const bool swap = (rotCw == 90 || rotCw == 270);
        const QSize dstSize(swap ? size.height() : size.width(), swap ? size.width() : size.height());
        QVideoFrame frame(length, dstSize, dstSize.width(), format);
        if (!frame.map(QAbstractVideoBuffer::WriteOnly)) return false;
        if (frame.mappedBytes() != length) { frame.unmap(); return false; }
        const uchar *src = reinterpret_cast<const uchar *>(scratch.constData());
        uchar *dst = frame.bits();
        const int sw = size.width(), sh = size.height();
        const int yBytes = sw * sh;
        const int uvBytes = (sw / 2) * (sh / 2);
        transformPlane(src, sw, sh, dst, rotCw, mirrored);
        transformPlane(src + yBytes, sw / 2, sh / 2, dst + yBytes, rotCw, mirrored);
        transformPlane(src + yBytes + uvBytes, sw / 2, sh / 2, dst + yBytes + uvBytes, rotCw, mirrored);
        frame.unmap();
        if (!target->isActive() && !target->start(QVideoSurfaceFormat(dstSize, format))) return false;
        return target->present(frame);
    }
};

class Capture final : public QCameraImageCaptureControl {
    int sequence = 0;
    bool active = false;
public:
    int pending = 0;
    bool isReadyForCapture() const override { return active && !pending; }
    QCameraImageCapture::DriveMode driveMode() const override { return QCameraImageCapture::SingleImageCapture; }
    void setDriveMode(QCameraImageCapture::DriveMode) override {}
    int capture(const QString &) override {
        if (!isReadyForCapture()) {
            emit error(-1, QCameraImageCapture::NotReadyError, "Camera not ready");
            return -1;
        }
        pending = ++sequence;
        emit readyForCaptureChanged(false);
        return pending;
    }
    void cancelCapture() override {
        if (!pending) return;
        int id = pending;
        pending = 0;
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
        pending = 0;
        emit imageExposed(id);
        emit imageSaved(id, path);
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
        if (requested == state) return;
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
    Encoder encoder;
    Renderer renderer;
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
    int length = 0, still = 0, command = 0, focusResult = 0;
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
        length = still = command = 0;
        capture.setActive(false);
        locks.setActive(false, false);
        recorder.available(false);
        renderer.stop();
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
        if (control.state() == QCamera::LoadedState || QGuiApplication::applicationState() != Qt::ApplicationActive) {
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
        still = capture.pending;
        length = 0;
        command = locks.takeCommand();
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
        if (command == 5 || command == 6) {
            if (socket.read(length) != (command == 5 ? "searching" : "reset")) return failed();
        } else if (command >= 2) {
            if (!recorder.reply(command, socket.read(length))) return failed();
        } else if (still) {
            if (!capture.saved(socket.read(length), still)) return failed();
        } else {
            const auto &lens = selector.current();
            const bool mirrored = (lens.face == QCamera::FrontFace);
            if (!renderer.present(socket, size, length, QVideoFrame::Format_YUV420P, lens.rawOrientation, mirrored)) return failed();
            locks.result(focusResult);
            if (control.status() != QCamera::ActiveStatus) {
                fprintf(stderr, "SFOS_CAMERA_PREVIEW=%dx%d\n", size.width(), size.height());
                locks.setActive(control.captureMode() == QCamera::CaptureStillImage);
                control.update(QCamera::ActiveStatus);
                updateMode();
            }
        }
        request();
    }
public:
    explicit CameraService(const QList<Lens> &lenses) : QMediaService(nullptr), selector(lenses), info(selector),
            viewfinder(selector), encoder(selector), video(selector), focus(selector), locks(focus), control(selector, recorder) {
        socket.setReadBufferSize(640 * 480 * 3 / 2 + 4);
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, &CameraService::failed);
        connect(&control, &QCameraControl::stateChanged, this, &CameraService::sync);
        connect(&control, &QCameraControl::captureModeChanged, this, &CameraService::updateMode);
        connect(&selector, static_cast<void (QVideoDeviceSelectorControl::*)(int)>(
                &QVideoDeviceSelectorControl::selectedDeviceChanged), this, [this] { sync(); focus.reset(); });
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
        if (!qstrcmp(id, QImageEncoderControl_iid)) return &encoder;
        if (!qstrcmp(id, QCameraImageCaptureControl_iid)) return &capture;
        if (!qstrcmp(id, QMediaRecorderControl_iid)) return &recorder;
        if (!qstrcmp(id, QVideoEncoderSettingsControl_iid)) return &video;
        if (!qstrcmp(id, QAudioEncoderSettingsControl_iid)) return &audio;
        if (!qstrcmp(id, QMediaContainerControl_iid)) return &container;
        return nullptr;
    }
    void releaseControl(QMediaControl *c) override { if (c == &renderer) renderer.setSurface(nullptr); }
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
