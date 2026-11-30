#pragma once

#include <QImage>
#include <QJsonObject>
#include <QObject>
#include <memory>
#include <functional>

namespace livehime {

// The transport consumes a platform-issued JOIN and never obtains credentials
// itself. All media and third-party runtime code live in an isolated process.
class VideoLinkRtc final : public QObject {
    Q_OBJECT
public:
    explicit VideoLinkRtc(QObject *parent = nullptr);
    ~VideoLinkRtc() override;
    static bool available(QString *reason = nullptr);
    // File/ABI allowlist check only; available() also runs the media probe.
    static bool supportedRuntime(const QString &root, QString *reason = nullptr, QString *packageVersion = nullptr);
    // Optional, user-owned official runtime directory. Empty restores discovery.
    static void setRuntimeDirectory(const QString &directory);
    static QString runtimeDirectory();
    static VideoLinkRtc *availabilityMonitor();
    static void retryAvailability();
    // Final plugin-unload cleanup; ordinary stop() remains asynchronous.
    static void shutdown();
    // Structural validation only. Authorization comes from the owned JOIN flow.
    static bool validJoinFields(const QJsonObject &fields);
    bool start(const QJsonObject &authorizedJoinFields, QSize publishSize = QSize(1280, 720));
    // Ordered with subsequent frames; does not reconnect an active session.
    void setPublishSize(QSize publishSize);
    void sendVideoFrame(const QImage &croppedFrame);
    void setMicrophoneEnabled(bool enabled);
    void setMicrophoneValidator(std::function<bool(quint64)> current);
    void sendMicrophoneAudio(const QByteArray &pcm, quint64 revision = 0);
    void stop();
    bool active() const;

signals:
    void availabilityChanged();
    void connected();
    void remoteVideoFrame(const QString &uid, const QImage &frame);
    void remoteAudioFrame(const QString &uid, const QByteArray &pcm);
    void error(const QString &message);
    void disconnected();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace livehime
