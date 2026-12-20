#include <QtCore/qbuffer.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qtimer.h>
#include <QtMultimedia/qaudiodeviceinfo.h>
#include <QtMultimedia/qaudiooutput.h>
#include <cstdio>

// Exercise Qt's installed PulseAudio plugin, not just the native protocol used by pacat.
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    if (!qEnvironmentVariableIsSet("SFOS_DEVICE_TESTS") || qgetenv("PULSE_SINK") != "android") return 1;
    QByteArray pcm(24000 * 4, '\0');
    if (fread(pcm.data(), 1, pcm.size(), stdin) != size_t(pcm.size()) || fgetc(stdin) != EOF) return 2;
    QBuffer buffer(&pcm);
    if (!buffer.open(QIODevice::ReadOnly)) return 3;
    QAudioFormat format;
    format.setCodec("audio/pcm");
    format.setChannelCount(2);
    format.setSampleRate(48000);
    format.setSampleSize(16);
    format.setSampleType(QAudioFormat::SignedInt);
    format.setByteOrder(QAudioFormat::LittleEndian);
    const auto device = QAudioDeviceInfo::defaultOutputDevice();
    if (device.isNull() || !device.isFormatSupported(format)) return 4;
    QAudioOutput output(device, format);
    output.start(&buffer);
    if (output.state() != QAudio::ActiveState) return 5;
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, [&] {
        if (output.state() == QAudio::StoppedState) return app.exit(6);
        if (output.state() == QAudio::IdleState && buffer.atEnd() && output.processedUSecs() >= 500000) {
            puts("SFOS_QT_AUDIO=24000");
            app.quit();
        }
    });
    QTimer::singleShot(7000, [&] {
        fprintf(stderr, "Audio timeout: state=%d error=%d consumed=%lld duration=%lld\n", int(output.state()),
                int(output.error()), (long long)buffer.pos(), (long long)output.processedUSecs());
        app.exit(7);
    });
    poll.start(20);
    return app.exec();
}
