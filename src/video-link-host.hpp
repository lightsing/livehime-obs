#pragma once
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <memory>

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
    QPointer<LiveController> controller_;
    QPointer<RoomRealtime> realtime_;
    QPointer<ErrorReports> reports_;
    QPointer<QWidget> parentWindow_;
    VideoLinkSession *session_ = nullptr;
    QPointer<VideoLinkWindow> window_;
    QPointer<VideoLinkRtc> rtc_;
    std::unique_ptr<VideoLinkMedia> media_;
    struct Frames;
    std::shared_ptr<Frames> frames_;
    quint64 run_ = 0;
    QTimer health_;
};
} // namespace livehime
