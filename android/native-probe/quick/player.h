#pragma once
#include <QtMultimedia/qmediaplayercontrol.h>
#include <QtMultimedia/qmediatimerange.h>

namespace {
// Keep one frame in flight. Android owns the media clock and audio, Qt owns the Gallery controls and display.
class PlayerControl final : public QMediaPlayerControl {
    using Player = QMediaPlayer;
    Renderer &renderer;
    QLocalSocket socket;
    QTimer timeout;
    QMediaContent content;
    Player::State current = Player::StoppedState;
    Player::MediaStatus status = Player::NoMedia;
    QSize size;
    qint32 length = 0, time = 0, seek = -1, nextTime = 0, bytes = 0;
    int level = 100;
    bool silent = false, audio = false, waiting = false, dirty = false, connected = false;

    void setStatus(Player::MediaStatus value) {
        if (status == value) return;
        status = value;
        emit mediaStatusChanged(status);
    }
    void setState(Player::State value) {
        if (current == value) return;
        current = value;
        dirty = true;
        emit stateChanged(current);
    }
    void reset() {
        connected = waiting = dirty = false;
        timeout.stop();
        socket.abort();
        renderer.stop();
        size = {};
        bytes = time = length = 0;
        seek = -1;
        audio = false;
        setState(Player::StoppedState);
    }
    void fail() {
        reset();
        setStatus(Player::InvalidMedia);
        emit error(Player::FormatError, "Cannot play private camera video");
    }
    void open() {
        const QUrl url = content.canonicalUrl();
        const QFileInfo file(url.toLocalFile());
        static const QRegularExpression allowed("\\A[0-9]{8}_[0-9]{6}_[0-9]{3}\\.mp4\\z");
        if (!url.isLocalFile() || !url.authority().isEmpty() || !allowed.match(file.fileName()).hasMatch()
                || file.isSymLink() || !file.isFile() || file.canonicalPath() != QDir::home().canonicalPath() + "/Videos/Camera")
            return fail();
        setStatus(Player::LoadingMedia);
        connected = true;
        timeout.start(8000);
        socket.connectToServer(QDir::current().absoluteFilePath("video"));
    }
    void request() {
        if (!connected || !length || waiting || (!dirty && current != Player::PlayingState)) return;
        waiting = true;
        dirty = false;
        QDataStream out(&socket);
        out << quint8(current == Player::PlayingState) << quint8(silent ? 0 : level) << seek;
        seek = -1;
        if (out.status() != QDataStream::Ok) return fail();
        timeout.start(6000);
    }
    void receive() {
        if (!connected) return;
        QDataStream input(&socket);
        if (!length) {
            if (socket.bytesAvailable() < 16) return;
            qint32 w, h, tracks;
            input >> w >> h >> length >> tracks;
            if (input.status() != QDataStream::Ok || length <= 0 || tracks < 0 || tracks > 1
                    || !((w == 360 && h == 640) || (w == 640 && h == 360))) return fail();
            timeout.stop();
            size = QSize(w, h);
            audio = tracks != 0;
            emit durationChanged(length);
            emit audioAvailableChanged(audio);
            emit videoAvailableChanged(true);
            emit seekableChanged(true);
            emit bufferStatusChanged(100);
            setStatus(Player::LoadedMedia);
            request();
            return;
        }
        if (!waiting) return fail();
        if (!bytes) {
            if (socket.bytesAvailable() < 8) return;
            input >> nextTime >> bytes;
            if (input.status() != QDataStream::Ok || nextTime < 0 || bytes < -1
                    || (bytes > 0 && bytes != size.width() * size.height() * 4)) return fail();
        }
        if (bytes > 0) {
            if (socket.bytesAvailable() < bytes) return;
            if (!renderer.present(socket, size, bytes, QVideoFrame::Format_RGB32)) return fail();
        }
        timeout.stop();
        bool end = bytes < 0;
        bytes = 0;
        time = qMin(length, nextTime);
        if (end && seek < 0) {
            setState(Player::StoppedState);
            setStatus(Player::EndOfMedia);
            dirty = false;
        }
        emit positionChanged(time);
        waiting = false;
        request();
    }
public:
    explicit PlayerControl(Renderer &surface) : renderer(surface) {
        socket.setReadBufferSize(640 * 360 * 4 + 16);
        timeout.setSingleShot(true);
        connect(&timeout, &QTimer::timeout, this, &PlayerControl::fail);
        connect(&socket, &QLocalSocket::connected, this, [this] {
            const auto request = QByteArray(1, 'P') + content.canonicalUrl().fileName().toLatin1();
            if (socket.write(request) != request.size()) fail();
        });
        connect(&socket, &QLocalSocket::readyRead, this, &PlayerControl::receive);
        connect(&socket, &QLocalSocket::disconnected, this, [this] { if (connected) fail(); });
        connect(&socket, static_cast<void (QLocalSocket::*)(QLocalSocket::LocalSocketError)>(&QLocalSocket::error),
                this, [this] { if (connected) fail(); });
        connect(qApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState state) {
            if (state != Qt::ApplicationActive && current == Player::PlayingState) pause();
        });
    }
    ~PlayerControl() override { connected = false; socket.abort(); renderer.stop(); }
    Player::State state() const override { return current; }
    Player::MediaStatus mediaStatus() const override { return status; }
    qint64 duration() const override { return length; }
    qint64 position() const override { return time; }
    void setPosition(qint64 target) override {
        if (!length) return;
        if (status == Player::EndOfMedia) setStatus(Player::LoadedMedia);
        seek = qBound<qint64>(0, target, length);
        dirty = true;
        request();
    }
    int volume() const override { return level; }
    void setVolume(int value) override {
        if (level == qBound(0, value, 100)) return;
        level = qBound(0, value, 100);
        emit volumeChanged(level);
        dirty = true;
        request();
    }
    bool isMuted() const override { return silent; }
    void setMuted(bool value) override {
        if (silent == value) return;
        silent = value;
        emit mutedChanged(silent);
        dirty = true;
        request();
    }
    int bufferStatus() const override { return length ? 100 : 0; }
    bool isAudioAvailable() const override { return audio; }
    bool isVideoAvailable() const override { return length > 0; }
    bool isSeekable() const override { return length > 0; }
    QMediaTimeRange availablePlaybackRanges() const override { return QMediaTimeRange(0, length); }
    qreal playbackRate() const override { return 1; }
    void setPlaybackRate(qreal) override {}
    QMediaContent media() const override { return content; }
    const QIODevice *mediaStream() const override { return nullptr; }
    void setMedia(const QMediaContent &value, QIODevice *stream) override {
        reset();
        content = value;
        emit mediaChanged(value);
        if (stream) return fail();
        if (value.isNull()) return setStatus(Player::NoMedia);
        open();
    }
    void play() override {
        if (content.isNull() || QGuiApplication::applicationState() != Qt::ApplicationActive) return;
        if (!connected) open();
        if (!connected) return;
        if (status == Player::EndOfMedia) {
            seek = 0;
            setStatus(Player::LoadedMedia);
        }
        setState(Player::PlayingState);
        request();
    }
    void pause() override {
        if (!connected) return;
        setState(Player::PausedState);
        // Gallery pauses on EndOfMedia to retain the last frame. The Android clock is already stopped.
        if (status == Player::EndOfMedia) dirty = false;
        else request();
    }
    void stop() override {
        reset();
        setStatus(Player::NoMedia);
        emit positionChanged(0);
    }
};

class PlayerService final : public QMediaService {
    Renderer renderer;
    PlayerControl player;
public:
    PlayerService() : QMediaService(nullptr), player(renderer) {}
    QMediaControl *requestControl(const char *id) override {
        if (!qstrcmp(id, QMediaPlayerControl_iid)) return &player;
        if (!qstrcmp(id, QVideoRendererControl_iid)) return &renderer;
        return nullptr;
    }
    void releaseControl(QMediaControl *control) override { if (control == &renderer) renderer.setSurface(nullptr); }
};
}
