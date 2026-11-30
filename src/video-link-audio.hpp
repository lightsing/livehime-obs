#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>
#include <functional>
#include <memory>

namespace livehime {
// Control methods run on the host thread. The bounded send callback runs on a
// worker and must not call control methods (stop waits for it to finish).
class VideoLinkAudio final {
public:
    struct Microphone { QString uuid, label; };
    struct Packet { QByteArray pcm; quint64 revision = 0; };
    VideoLinkAudio();
    ~VideoLinkAudio();
    static void registerSource();
    static void removeStaleSources();
    static QVector<Microphone> microphones();
    // Empty UUID is receive-only. A failed switch also suspends old capture.
    bool start(QString uuid, std::function<void(Packet)> send);
    bool selectMicrophone(QString uuid);
    void stop();
    void setRemotePcm(QByteArray pcm);
    QString lastError() const;
    quint64 captureRevision() const;
    QString remoteSourceUuid() const;
private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
} // namespace livehime
