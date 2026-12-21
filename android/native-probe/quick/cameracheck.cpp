#include <QtCore/qdir.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qthread.h>
#include <QtCore/qurl.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qimage.h>
#include <QtGui/qwindow.h>
#include <QtMultimedia/qabstractvideosurface.h>
#include <QtMultimedia/qcamerainfo.h>
#include <QtMultimedia/qcamerafocus.h>
#include <QtMultimedia/qcameraimagecapture.h>
#include <QtMultimedia/qmediarecorder.h>
#include <cstdio>

class Preview final : public QAbstractVideoSurface {
public:
    int frames = 0;
    QList<QVideoFrame::PixelFormat> supportedPixelFormats(QAbstractVideoBuffer::HandleType) const override {
        return {QVideoFrame::Format_YUV420P};
    }
    bool present(const QVideoFrame &frame) override {
        if (!frame.isValid() || frame.pixelFormat() != QVideoFrame::Format_YUV420P) return false;
        ++frames;
        return true;
    }
};

template<class Predicate> bool waitFor(Predicate ready) {
    QElapsedTimer timer;
    timer.start();
    while (!ready() && timer.elapsed() < 5000) {
        QCoreApplication::processEvents();
        QThread::msleep(2);
    }
    return ready();
}

// SessionChecks supplies an isolated socket with synthetic previews and a silent encoder, never Camera2.
int checkRecording(const QCameraInfo &lens) {
    if (!qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS") || QDir::current().dirName() != "gallery-test"
            || QDir::currentPath() != QDir::home().canonicalPath()) return 10;
    QWindow window;
    window.show();
    window.requestActivate();
    if (!waitFor([] { return QGuiApplication::applicationState() == Qt::ApplicationActive; })) return 11;
    Preview preview;
    QCamera camera(lens);
    QCameraImageCapture photo(&camera);
    QMediaRecorder recorder(&camera);
    camera.setViewfinder(&preview);
    camera.start();
    if (!waitFor([&] { return preview.frames && photo.isReadyForCapture(); })) return 19;
    auto *focus = camera.focus();
    const bool custom = focus->isFocusPointModeSupported(QCameraFocus::FocusPointCustom);
    if (custom) {
        focus->setFocusMode(QCameraFocus::AutoFocus);
        focus->setFocusPointMode(QCameraFocus::FocusPointCustom);
        const QPointF point(.25, .75);
        focus->setCustomFocusPoint(point);
        camera.searchAndLock(QCamera::LockFocus);
        if (camera.lockStatus() != QCamera::Searching || !waitFor([&] { return camera.lockStatus() == QCamera::Locked; })) return 20;
        auto zones = focus->focusZones();
        if (zones.size() != 1 || !zones.first().area().contains(point) || zones.first().status() != QCameraFocusZone::Focused) return 21;
    }
    int exposed = -1, saved = -1;
    QString path;
    QObject::connect(&photo, &QCameraImageCapture::imageExposed, [&](int id) { exposed = id; });
    QObject::connect(&photo, &QCameraImageCapture::imageSaved, [&](int id, const QString &value) {
        if (id == exposed) { saved = id; path = value; }
    });
    int request = photo.capture("/ignored.jpg");
    if (request < 0 || photo.isReadyForCapture() || !waitFor([&] { return saved == request && photo.isReadyForCapture(); })
            || QFileInfo(path).canonicalPath() != QDir::home().canonicalPath() + "/Pictures/Camera") return 26;
    QImage jpeg(path);
    if (jpeg.size() != QSize(8, 6) || qGreen(jpeg.pixel(0, 0)) < 245) return 27;
    puts("SFOS_STILL_CHECK=synthetic-jpeg-readback");
    if (custom) {
        camera.unlock();
        if (camera.lockStatus() != QCamera::Unlocked || !focus->focusZones().isEmpty()) return 22;
        int before = preview.frames;
        if (!waitFor([&] { return preview.frames >= before + 2; })) return 23;
        camera.searchAndLock(QCamera::LockFocus);
        if (camera.lockStatus() != QCamera::Searching || !waitFor([&] { return camera.lockStatus() == QCamera::Unlocked; })
                || !focus->focusZones().isEmpty()) return 24;
        puts("SFOS_FOCUS_CHECK=synthetic-lock-unlock-failure");
    }
    camera.setCaptureMode(QCamera::CaptureVideo);
    if (!waitFor([&] { return preview.frames && recorder.status() == QMediaRecorder::LoadedStatus; })
            || photo.isReadyForCapture() || recorder.setOutputLocation(QUrl::fromLocalFile("/ignored.mp4"))) return 12;
    recorder.record();
    if (recorder.state() != QMediaRecorder::RecordingState || recorder.status() != QMediaRecorder::StartingStatus) return 13;
    if (!waitFor([&] { return recorder.state() == QMediaRecorder::StoppedState; })
            || recorder.error() == QMediaRecorder::NoError || !recorder.actualLocation().isEmpty()) return 14;
    recorder.setMuted(true);
    recorder.record();
    recorder.stop();
    if (recorder.state() != QMediaRecorder::StoppedState || !recorder.actualLocation().isEmpty()) return 18;
    recorder.record();
    if (!waitFor([&] { return recorder.status() == QMediaRecorder::RecordingStatus && recorder.duration() >= 3600; })
            || recorder.error() != QMediaRecorder::NoError || !recorder.isMuted() || preview.frames < 12) return 15;
    recorder.stop();
    if (recorder.status() != QMediaRecorder::FinalizingStatus
            || !waitFor([&] { return recorder.status() == QMediaRecorder::LoadedStatus; })
            || recorder.state() != QMediaRecorder::StoppedState || recorder.duration() <= 0
            || !recorder.actualLocation().isLocalFile() || recorder.outputLocation() != recorder.actualLocation()) return 16;
    camera.setCaptureMode(QCamera::CaptureStillImage);
    if (!photo.isReadyForCapture() || recorder.status() != QMediaRecorder::UnloadedStatus) return 17;
    camera.unload();
    printf("SFOS_VIDEO_CHECK=%lldms preview=%d\n", static_cast<long long>(recorder.duration()), preview.frames);
    return 0;
}

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    const auto lenses = QCameraInfo::availableCameras();
    if (lenses.isEmpty() || QCameraInfo::defaultCamera() != lenses.first()) return 1;
    int front = 0, rear = 0, videos = 0, regions = 0;
    bool selectedFocus = false;
    QCameraInfo videoLens;
    for (const auto &lens : lenses) {
        QCamera camera(lens);
        QCameraImageCapture capture(&camera);
        camera.load();
        QCoreApplication::processEvents();
        if (camera.error() != QCamera::NoError || camera.status() != QCamera::LoadedStatus
                || QCameraInfo(camera).deviceName() != lens.deviceName()
                || QCameraInfo(camera).orientation() != lens.orientation()
                || QCameraInfo(camera).position() != lens.position()) return 2;
        const auto sizes = camera.supportedViewfinderResolutions();
        const auto photos = capture.supportedResolutions();
        if (sizes.isEmpty() || sizes.first().isEmpty() || photos.isEmpty() || photos.first().isEmpty()
                || !capture.supportedImageCodecs().contains("jpeg") || capture.isReadyForCapture()
                || !camera.isCaptureModeSupported(QCamera::CaptureStillImage)) return 3;
        const bool custom = camera.focus()->isFocusPointModeSupported(QCameraFocus::FocusPointCustom);
        if (custom) {
            if (!(camera.supportedLocks() & QCamera::LockFocus) || !camera.focus()->isFocusModeSupported(QCameraFocus::AutoFocus)) return 25;
            ++regions;
        }
        QMediaRecorder recorder(&camera);
        if (camera.isCaptureModeSupported(QCamera::CaptureVideo)) {
            if (!videos || (custom && !selectedFocus)) videoLens = lens;
            selectedFocus |= custom;
            ++videos;
            camera.setCaptureMode(QCamera::CaptureVideo);
            const auto video = recorder.videoSettings();
            if (!recorder.isAvailable() || camera.captureMode() != QCamera::CaptureVideo
                    || recorder.supportedResolutions() != QList<QSize>{video.resolution()} || video.resolution().isEmpty()
                    || recorder.supportedFrameRates() != QList<qreal>{30} || video.bitRate() != 12000000
                    || !recorder.supportedVideoCodecs().contains("video/x-h264")
                    || !recorder.supportedContainers().contains("video/mp4")
                    || recorder.supportedAudioSampleRates() != QList<int>{48000}) return 5;
            recorder.record();
            if (recorder.state() != QMediaRecorder::StoppedState || recorder.error() == QMediaRecorder::NoError) return 6;
        } else if (!recorder.supportedResolutions().isEmpty()) return 7;
        if (lens.position() == QCamera::BackFace) ++rear;
        if (lens.position() == QCamera::FrontFace) ++front;
        camera.unload();
        if (camera.status() != QCamera::UnloadedStatus) return 4;
    }
    printf("SFOS_CAMERA_CHECK=%d front=%d rear=%d focus=%d video=%d\n", lenses.size(), front, rear, regions, videos);
    return videos ? checkRecording(videoLens) : 0;
}
