#include <QtCore/qcoreapplication.h>
#include <QtMultimedia/qcamerainfo.h>
#include <QtMultimedia/qcameraimagecapture.h>
#include <cstdio>

// Check the public API used by QtMultimedia QML. Do not start a sensor or request a capture.
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const auto lenses = QCameraInfo::availableCameras();
    if (lenses.isEmpty() || QCameraInfo::defaultCamera() != lenses.first()) return 1;
    int front = 0, rear = 0;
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
                || camera.isCaptureModeSupported(QCamera::CaptureVideo)) return 3;
        if (lens.position() == QCamera::BackFace) ++rear;
        if (lens.position() == QCamera::FrontFace) ++front;
        camera.unload();
        if (camera.status() != QCamera::UnloadedStatus) return 4;
    }
    printf("SFOS_CAMERA_CHECK=%d front=%d rear=%d\n", lenses.size(), front, rear);
    return 0;
}
