#pragma once
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QJsonObject>
#include <QSize>
#include <QVector>
#include <QPair>
#include <memory>
#include "video-link-capture-format.hpp"

class QWidget;
class QJsonObject;
namespace livehime {
class LiveController;
class RoomRealtime;
class ErrorReports;
class VideoLinkSession;
class VideoLinkWindow;
class VideoLinkRtc;
class VideoLinkMedia;
class VideoLinkAudio;
class VideoLinkRuntimeAcquisition;
class VideoLinkFriends;
class VideoLinkHost final : public QObject {
public:
    VideoLinkHost(LiveController *, RoomRealtime *, ErrorReports *, QWidget *window, QObject *parent);
    ~VideoLinkHost() override;
    void show();
private:
    void sync();
    void ensureWindow();
    void stopMedia();
    void startMedia(const QJsonObject &grant);
    void failed(const QString &reason, bool trustedLocal = false);
    void prepareRuntime(bool retry = false);
    bool canChangeRuntime() const;
    void applyPendingRuntime();
    QSize publishSize() const;
    void updateCaptureFormat();
    bool friendReadAllowed() const;
    void updateFriendContext();
    void refreshMicrophones();
    void updateMicrophone();
    QPointer<LiveController> controller_;
    QPointer<RoomRealtime> realtime_;
    QPointer<ErrorReports> reports_;
    QPointer<QWidget> parentWindow_;
    VideoLinkSession *session_ = nullptr;
    VideoLinkFriends *friends_ = nullptr;
    QPointer<VideoLinkWindow> window_;
    QPointer<VideoLinkRtc> rtc_;
    std::unique_ptr<VideoLinkMedia> media_;
    std::unique_ptr<VideoLinkAudio> audio_;
    struct Frames;
    std::shared_ptr<Frames> frames_;
    struct AudioFrames;
    std::shared_ptr<AudioFrames> audioFrames_;
    QString microphoneUuid_, activeMicrophoneUuid_;
    QVector<QPair<QString, QString>> microphoneInputs_;
    QTimer microphoneInventory_;
    quint64 run_ = 0;
    QTimer health_;
    VideoLinkRuntimeAcquisition *acquisition_ = nullptr;
    QJsonObject streamControl_;
    VideoLinkCaptureFormat captureFormat_;
    quint64 captureAccountEpoch_ = 0;
    qint64 captureUid_ = 0, captureRoom_ = 0;
    QSize mediaCaptureSize_;
    QString runtimeDetails_, pendingRuntime_, pendingRuntimeDetails_;
    QString appliedRuntime_;
    bool runtimePreparationStarted_ = false;
    bool incomingRuntimePrepared_ = false;
    bool manualRuntime_ = false;
    bool closing_ = false;
    bool updatingCaptureFormat_ = false;
};
} // namespace livehime
