#include <QtCore/qdir.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qthread.h>
#include <QtCore/qurl.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qwindow.h>
#include <QtMultimedia/qabstractvideosurface.h>
#include <QtMultimedia/qcamerainfo.h>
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
    camera.setCaptureMode(QCamera::CaptureVideo);
    camera.start();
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
    if (!waitFor([&] { return recorder.status() == QMediaRecorder::RecordingStatus && recorder.duration() >= 1800; })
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
    int front = 0, rear = 0, videos = 0;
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
        QMediaRecorder recorder(&camera);
        if (camera.isCaptureModeSupported(QCamera::CaptureVideo)) {
            if (!videos++) videoLens = lens;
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
    printf("SFOS_CAMERA_CHECK=%d front=%d rear=%d video=%d\n", lenses.size(), front, rear, videos);
    return videos ? checkRecording(videoLens) : 0;
}
