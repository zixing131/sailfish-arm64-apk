#pragma once
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qurl.h>
#include <QtMultimedia/qaudioencodersettingscontrol.h>
#include <QtMultimedia/qmediacontainercontrol.h>
#include <QtMultimedia/qmediarecordercontrol.h>
#include <QtMultimedia/qvideoencodersettingscontrol.h>

namespace {
// Camera2 selects one AVC output per camera. These controls report that profile, not the caller's requested values.
class VideoEncoder final : public QVideoEncoderSettingsControl {
    const Selector &selector;
public:
    explicit VideoEncoder(const Selector &s) : selector(s) {}
    QStringList supportedVideoCodecs() const override { return {"video/x-h264"}; }
    QString videoCodecDescription(const QString &codec) const override { return codec == "video/x-h264" ? "H.264" : QString(); }
    QList<QSize> supportedResolutions(const QVideoEncoderSettings &settings, bool *continuous) const override {
        if (continuous) *continuous = false;
        if (selector.current().video.isEmpty() || (!settings.codec().isEmpty() && settings.codec() != "video/x-h264")) return {};
        return {selector.current().video};
    }
    QList<qreal> supportedFrameRates(const QVideoEncoderSettings &settings, bool *continuous) const override {
        if (continuous) *continuous = false;
        if (supportedResolutions(settings, nullptr).isEmpty()
                || (!settings.resolution().isEmpty() && settings.resolution() != selector.current().video)) return {};
        return {30.0};
    }
    QVideoEncoderSettings videoSettings() const override {
        QVideoEncoderSettings settings;
        settings.setResolution(selector.current().video);
        settings.setCodec("video/x-h264");
        settings.setFrameRate(30);
        settings.setBitRate(12000000);
        return settings;
    }
    void setVideoSettings(const QVideoEncoderSettings &) override {}
};

class AudioEncoder final : public QAudioEncoderSettingsControl {
public:
    QStringList supportedAudioCodecs() const override { return {"audio/mpeg, mpegversion=(int)4"}; }
    QString codecDescription(const QString &codec) const override { return supportedAudioCodecs().contains(codec) ? "AAC" : QString(); }
    QList<int> supportedSampleRates(const QAudioEncoderSettings &settings, bool *continuous) const override {
        if (continuous) *continuous = false;
        if (!settings.codec().isEmpty() && !supportedAudioCodecs().contains(settings.codec())) return {};
        return {48000};
    }
    QAudioEncoderSettings audioSettings() const override {
        QAudioEncoderSettings settings;
        settings.setCodec(supportedAudioCodecs().first());
        settings.setSampleRate(48000);
        settings.setChannelCount(2);
        settings.setBitRate(128000);
        return settings;
    }
    void setAudioSettings(const QAudioEncoderSettings &) override {}
};

class Container final : public QMediaContainerControl {
public:
    QStringList supportedContainers() const override { return {containerFormat()}; }
    QString containerFormat() const override { return QStringLiteral("video/mp4"); }
    QString containerDescription(const QString &format) const override { return format == containerFormat() ? "MPEG-4" : QString(); }
    void setContainerFormat(const QString &) override {}
};

class Recorder final : public QMediaRecorderControl {
    using Media = QMediaRecorder;
    Media::Status current = Media::UnloadedStatus;
    Media::State recording = Media::StoppedState;
    QUrl location;
    QElapsedTimer clock;
    qint64 durationMs = 0;
    bool muted = false, stopOnStart = false;
    int pending = 0;
    void update(Media::Status value) {
        if (current == value) return;
        current = value;
        emit statusChanged(current);
    }
    void complete(bool success) {
        pending = 0;
        stopOnStart = false;
        durationMs = duration();
        clock.invalidate();
        recording = Media::StoppedState;
        if (!success) {
            location.clear();
            emit error(Media::ResourceError, "Recording unavailable or interrupted");
        }
        emit durationChanged(durationMs);
        emit stateChanged(recording);
    }
public:
    QUrl outputLocation() const override { return location; }
    bool setOutputLocation(const QUrl &url) override {
        if (!url.isEmpty() || recording != Media::StoppedState) return false;
        location.clear();
        return true;
    }
    Media::State state() const override { return recording; }
    Media::Status status() const override { return current; }
    qint64 duration() const override { return clock.isValid() ? clock.elapsed() : durationMs; }
    bool isMuted() const override { return muted; }
    qreal volume() const override { return muted ? 0.0 : 1.0; }
    void setMuted(bool value) override {
        if (current == Media::StartingStatus || recording != Media::StoppedState || muted == value) return;
        muted = value;
        emit mutedChanged(muted);
        emit volumeChanged(volume());
    }
    void setVolume(qreal value) override { setMuted(value <= 0); }
    void applySettings() override {}
    void setState(Media::State requested) override {
        if (requested == Media::RecordingState) {
            if (current != Media::LoadedStatus) {
                emit error(Media::ResourceError, "An active camera preview is required");
                return;
            }
            // Qt 5.6 and CaptureView expect the state immediately; the status waits for the host.
            location.clear();
            durationMs = 0;
            pending = muted ? 4 : 2;
            recording = Media::RecordingState;
            update(Media::StartingStatus);
            emit stateChanged(recording);
        } else if (requested == Media::StoppedState && current == Media::StartingStatus) {
            if (pending) {
                complete(false);
                update(Media::LoadedStatus);
            } else stopOnStart = true;
        } else if (requested == Media::StoppedState && current == Media::RecordingStatus) {
            pending = 3;
            update(Media::FinalizingStatus);
        } else if (requested == Media::PausedState) {
            emit error(Media::FormatError, "Pause is unavailable");
        }
    }
    void available(bool ready) {
        if (recording != Media::StoppedState) {
            if (ready) return;
            complete(false);
        }
        update(ready ? Media::LoadedStatus : Media::UnloadedStatus);
    }
    int takeCommand() {
        int cmd = pending;
        pending = 0;
        return cmd;
    }
    bool reply(int cmd, const QByteArray &data) {
        if ((cmd == 2 || cmd == 4) && current == Media::StartingStatus) {
            if (data == "denied") {
                complete(false);
                update(Media::LoadedStatus);
                return true;
            }
            if (data != "recording") return false;
            clock.start();
            update(Media::RecordingStatus);
            if (stopOnStart) setState(Media::StoppedState);
            return true;
        }
        if (cmd != 3 || current != Media::FinalizingStatus) return false;
        static const QRegularExpression pattern("\\A([0-9]{8}_[0-9]{6}_[0-9]{3}\\.mp4) ([1-9][0-9]{0,17})\\z");
        const auto match = pattern.match(QString::fromLatin1(data));
        if (!match.hasMatch()) return false;
        QFileInfo file(QDir::home().absoluteFilePath("Videos/Camera/" + match.captured(1)));
        if (!file.isFile() || file.isSymLink() || file.size() <= 0) return false;
        clock.invalidate();
        durationMs = match.captured(2).toLongLong();
        location = QUrl::fromLocalFile(file.absoluteFilePath());
        emit actualLocationChanged(location);
        complete(true);
        update(Media::LoadedStatus);
        return true;
    }
};
}
