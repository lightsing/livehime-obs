#include "video-link-host.hpp"
#include "error-reports.hpp"
#include "live-controller.hpp"
#include "room-realtime.hpp"
#include "video-link-media.hpp"
#include "video-link-rtc.hpp"
#include "video-link-session.hpp"
#include "video-link-window.hpp"
#include <QImage>
#include <QMutex>
#include <QMutexLocker>

namespace livehime {
struct VideoLinkHost::Frames {
    QMutex mutex;
    QImage latest;
    bool active = true, queued = false;
};
namespace {
bool validCrop(QRectF crop) {
    return crop.isValid() && crop.width() > 0 && crop.height() > 0 && QRectF(0, 0, 1, 1).contains(crop);
}
}
VideoLinkHost::VideoLinkHost(LiveController *controller, RoomRealtime *realtime, ErrorReports *reports,
                             QWidget *window, QObject *parent)
    : QObject(parent), controller_(controller), realtime_(realtime), reports_(reports), parentWindow_(window)
{
    session_ = new VideoLinkSession([this](const VideoLinkCommand &command, Callback<QJsonObject> done) {
        if (!controller_ || !realtime_ || !realtime_->classicPkUnlocked() || !controller_->authenticated() ||
            !controller_->roomMatchesAccount() || controller_->user().uid != command.uid ||
            controller_->room().roomId != command.roomId) {
            done(ApiError{ApiError::Kind::Authentication, QStringLiteral("账号或直播间已改变，请重新确认。")}); return;
        }
        if ((command.operation == VideoLinkOp::Invite || command.operation == VideoLinkOp::Accept) &&
            (!controller_->hasRemoteSession() || controller_->state() == LiveController::State::Stopping ||
             !VideoLinkRtc::available() || !window_ || !validCrop(window_->selectedCrop()))) {
            done(ApiError{ApiError::Kind::InvalidInput, QStringLiteral("请先选择共享区域并确认视频通道可用。")}); return;
        }
        controller_->client()->videoLink(command, std::move(done));
    }, this);
    connect(controller, &LiveController::changed, this, [this] { sync(); });
    connect(VideoLinkRtc::availabilityMonitor(), &VideoLinkRtc::availabilityChanged, this, [this] { sync(); });
    connect(controller, &LiveController::roomChanged, this, [this] { sync(); });
    connect(realtime, &RoomRealtime::contextChanged, this, [this] { sync(); });
    connect(realtime, &RoomRealtime::stopped, this, [this] { session_->setContext(0, 0, 0, false); stopMedia(); });
    connect(realtime, &RoomRealtime::events, session_, &VideoLinkSession::receive);
    if (reports) connect(session_, &VideoLinkSession::problem, reports, &ErrorReports::report);
    connect(session_, &VideoLinkSession::joinGranted, this, [this](const QJsonObject &data) { startMedia(data); });
    connect(session_, &VideoLinkSession::leaveRequested, this, [this] { stopMedia(); });
    connect(session_, &VideoLinkSession::changed, this, [this] {
        if (session_->phase() == VideoLinkSession::Phase::Incoming && realtime_ && realtime_->classicPkUnlocked()) {
            ensureWindow();
            // Incoming requests become visible; microphone/capture remain idle
            // until explicit crop selection and Accept.
            if (window_ && !window_->isVisible()) window_->show();
        }
    });
    health_.setInterval(250);
    connect(&health_, &QTimer::timeout, this, [this] {
        if (media_ && rtc_ && !media_->lastError().isEmpty()) failed(media_->lastError(), true);
    });
    sync();
}
VideoLinkHost::~VideoLinkHost()
{
    stopMedia();
    disconnect(VideoLinkRtc::availabilityMonitor(), nullptr, this, nullptr);
    VideoLinkRtc::shutdown();
    delete window_.data();
}
void VideoLinkHost::sync()
{
    const bool valid = controller_ && realtime_ && realtime_->classicPkUnlocked() && controller_->authenticated() &&
                       controller_->roomMatchesAccount();
    const auto room = valid && controller_->hasRemoteSession() ? controller_->room().roomId : 0;
    QString reason;
    const bool provider = VideoLinkRtc::available(&reason);
    if (window_) window_->setTransportStatus(provider, reason);
    session_->setContext(controller_ ? controller_->accountEpoch() : 0, valid ? controller_->user().uid : 0, room,
        room && provider && controller_->state() != LiveController::State::Stopping);
}
void VideoLinkHost::ensureWindow()
{
    if (window_ || !realtime_ || !realtime_->classicPkUnlocked()) return;
    window_ = new VideoLinkWindow(session_, parentWindow_);
    connect(window_, &VideoLinkWindow::runtimeDirectorySelected, this, [this](const QString &directory) {
        if (session_->busy()) return;
        VideoLinkRtc::setRuntimeDirectory(directory);
        sync();
    });
    connect(window_, &VideoLinkWindow::cropChanged, this, [this](QRectF crop) {
        if (!validCrop(crop)) {
            // Clearing the sharing selection is an immediate withdrawal of
            // consent, including when the JOIN/HTTP response is still pending.
            if (session_->canLeave()) session_->leave();
            else if (session_->canCancel()) session_->cancel();
            else if (controller_ && session_->phase() != VideoLinkSession::Phase::Idle &&
                     session_->phase() != VideoLinkSession::Phase::Incoming && session_->phase() != VideoLinkSession::Phase::Ended)
                session_->setContext(controller_->accountEpoch(), controller_->user().uid, controller_->room().roomId, false);
        }
        if (media_ && validCrop(crop)) media_->setCrop(crop);
        sync();
    });
    connect(window_, &VideoLinkWindow::previewRequested, this, [this] {
        if (!window_ || !window_->isVisible() || !realtime_ || !realtime_->classicPkUnlocked()) return;
        if (!media_) media_ = std::make_unique<VideoLinkMedia>();
        const auto epoch = session_->contextVersion();
        const QPointer<VideoLinkWindow> target(window_);
        const bool requested = media_->requestPreview(this, [this, target, epoch](QImage frame) {
            if (target && target->isVisible() && epoch == session_->contextVersion()) target->setProgramPreview(frame);
        });
        if (!requested && target && epoch == session_->contextVersion()) {
            const auto detail = media_->lastError();
            target->setPreviewError(detail.isEmpty() ? QStringLiteral("无法获取节目预览，请调整 OBS 视频设置后重试。") : detail);
        }
    });
    sync();
}
void VideoLinkHost::show()
{
    ensureWindow();
    if (!window_) return;
    sync();
    if (window_->isMinimized()) window_->showNormal(); else window_->show();
    window_->raise(); window_->activateWindow();
}
void VideoLinkHost::stopMedia()
{
    health_.stop();
    ++run_;
    if (frames_) { QMutexLocker lock(&frames_->mutex); frames_->active = false; frames_->latest = {}; }
    if (media_) media_->stop();
    media_.reset(); frames_.reset();
    if (rtc_) {
        auto *rtc = rtc_.data(); rtc_.clear();
        rtc->disconnect(this); rtc->stop(); rtc->deleteLater();
    }
}
void VideoLinkHost::failed(const QString &reason, bool trustedLocal)
{
    // Transport strings are not trusted as export-safe diagnostics. The fixed
    // report contains no JOIN fields, URLs, peer identifiers, or credentials.
    const auto text = trustedLocal && !reason.isEmpty() ? reason : QStringLiteral("视频媒体连接未能完成，已停止采集并释放本次连线。");
    session_->setMediaState(VideoLinkSession::MediaState::Failed, text);
    if (reports_) reports_->report(PluginIssue::local(QStringLiteral("视频连线"), text));
}
void VideoLinkHost::startMedia(const QJsonObject &grant)
{
    if (!controller_ || !realtime_ || !realtime_->classicPkUnlocked() || !controller_->authenticated() ||
        !controller_->roomMatchesAccount() || !controller_->hasRemoteSession() ||
        !window_ || !validCrop(window_->selectedCrop()) || !VideoLinkRtc::available()) {
        failed({}); return;
    }
    stopMedia();
    const auto run = run_, epoch = session_->contextVersion();
    const auto ownUid = controller_->user().uid, peerUid = session_->peerUid();
    auto current = [this, run, epoch, ownUid] {
        return run == run_ && epoch == session_->contextVersion() && controller_ &&
            controller_->authenticated() && controller_->user().uid == ownUid && controller_->roomMatchesAccount();
    };
    rtc_ = new VideoLinkRtc(this);
    auto *rtc = rtc_.data();
    frames_ = std::make_shared<Frames>();
    const auto frames = frames_;
    connect(rtc, &VideoLinkRtc::connected, this, [this, current, run, frames] {
        if (!current()) return;
        if (!media_) media_ = std::make_unique<VideoLinkMedia>();
        const auto crop = window_ ? window_->selectedCrop() : QRectF{};
        if (!validCrop(crop)) { failed({}); return; }
        if (!media_->start(crop, [this, run, frames](QImage frame) {
            {
                QMutexLocker lock(&frames->mutex);
                if (!frames->active) return;
                frames->latest = std::move(frame);
                if (frames->queued) return;
                frames->queued = true;
            }
            QMetaObject::invokeMethod(this, [this, run, frames] {
                QImage latest;
                { QMutexLocker lock(&frames->mutex); frames->queued = false;
                  if (!frames->active || run != run_) return;
                  latest = std::move(frames->latest); }
                if (rtc_ && !latest.isNull()) rtc_->sendVideoFrame(latest);
            }, Qt::QueuedConnection);
        })) { failed(media_->lastError(), true); return; }
        health_.start();
        session_->setMediaState(VideoLinkSession::MediaState::Joined);
    });
    connect(rtc, &VideoLinkRtc::remoteVideoFrame, this, [this, current, peerUid](const QString &uid, const QImage &frame) {
        if (!current()) return;
        bool ok = false; const auto peer = uid.toLongLong(&ok);
        if (!ok || peer != peerUid) { failed({}); return; }
        if (media_) media_->setRemoteFrame(frame);
    });
    connect(rtc, &VideoLinkRtc::error, this, [this, current](const QString &reason) { if (current()) failed(reason); });
    connect(rtc, &VideoLinkRtc::disconnected, this, [this, current] {
        if (current()) session_->setMediaState(VideoLinkSession::MediaState::Idle);
    });
    auto fields = grant;
    fields.insert(QStringLiteral("expected_peer_uid"), QString::number(peerUid));
    if (!rtc->start(fields) && current()) failed({});
}
} // namespace livehime
