#include "video-link-host.hpp"
#include "error-reports.hpp"
#include "live-controller.hpp"
#include "room-realtime.hpp"
#include "video-link-media.hpp"
#include "video-link-audio.hpp"
#include "video-link-rtc.hpp"
#include "video-link-session.hpp"
#include "video-link-friends.hpp"
#include "video-link-window.hpp"
#include "video-link-runtime-acquisition.hpp"
#include "rtc-host/runtime-manifest.hpp"
#include <QDir>
#include <QFileInfo>
#include <QSettings>
#include <QImage>
#include <QMutex>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <deque>

namespace livehime {
struct VideoLinkHost::Frames {
    QMutex mutex;
    VideoLinkMedia::CapturedFrame latest;
    bool active = true, queued = false;
};
struct VideoLinkHost::AudioFrames {
    QMutex mutex;
    std::deque<VideoLinkAudio::Packet> pending;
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
    friends_ = new VideoLinkFriends([this](const QString &cursor, Callback<QJsonObject> done) {
        if (!friendReadAllowed()) { done(ApiError{ApiError::Kind::Authentication, QStringLiteral("请确认当前账号和直播间。")}); return; }
        const auto account = controller_->accountEpoch();
        const auto uid = controller_->user().uid, room = controller_->room().roomId;
        const QPointer<VideoLinkHost> self(this);
        controller_->client()->videoLinkFriends(uid, room, cursor, [self, account, uid, room, done = std::move(done)](Result<QJsonObject> result) mutable {
            if (!self) return;
            if (!self->friendReadAllowed() || self->controller_->accountEpoch() != account ||
                self->controller_->user().uid != uid || self->controller_->room().roomId != room) {
                done(ApiError{ApiError::Kind::Authentication, QStringLiteral("账号或直播间已改变，请重新读取好友主播。")}); return;
            }
            done(std::move(result));
        });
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
    connect(session_, &VideoLinkSession::captureFormatChanged, this, [this](const QJsonObject &control) {
        streamControl_ = control; updateCaptureFormat();
    });
    connect(session_, &VideoLinkSession::changed, this, [this] {
        const bool incoming = session_->phase() == VideoLinkSession::Phase::Incoming;
        const bool newIncoming = incoming && !incomingRuntimePrepared_;
        incomingRuntimePrepared_ = incoming;
        updateFriendContext();
        applyPendingRuntime();
        if (session_->phase() == VideoLinkSession::Phase::Incoming && realtime_ && realtime_->classicPkUnlocked()) {
            ensureWindow();
            // Incoming requests become visible; microphone/capture remain idle
            // until explicit crop selection and Accept.
            if (window_ && !window_->isVisible()) window_->show();
            // An existing idle window may be reused for the first invitation.
            prepareRuntime(newIncoming && !VideoLinkRtc::available());
        }
    });
    health_.setInterval(250);
    connect(&health_, &QTimer::timeout, this, [this] {
        if (media_ && rtc_ && !media_->lastError().isEmpty()) failed(media_->lastError(), true);
    });
    microphoneInventory_.setInterval(500);
    connect(&microphoneInventory_, &QTimer::timeout, this, [this] { refreshMicrophones(); });
    sync();
}
VideoLinkHost::~VideoLinkHost()
{
    closing_ = true;
    delete acquisition_; acquisition_ = nullptr;
    stopMedia();
    disconnect(VideoLinkRtc::availabilityMonitor(), nullptr, this, nullptr);
    VideoLinkRtc::shutdown();
    delete window_.data();
}
void VideoLinkHost::sync()
{
    // Gate/consent revocation also changes the signaling context. Only a real
    // account or room identity change discards the native scene dimensions.
    const auto accountEpoch = controller_ ? controller_->accountEpoch() : 0;
    const auto uid = controller_ ? controller_->user().uid : 0;
    const auto roomIdentity = controller_ ? controller_->room().roomId : 0;
    const bool captureIdentityChanged = captureAccountEpoch_ != accountEpoch || captureUid_ != uid || captureRoom_ != roomIdentity;
    if (captureIdentityChanged) {
        captureAccountEpoch_ = accountEpoch; captureUid_ = uid; captureRoom_ = roomIdentity;
        streamControl_ = {}; captureFormat_ = VideoLinkCaptureFormat{};
    }
    const bool valid = controller_ && realtime_ && realtime_->classicPkUnlocked() && controller_->authenticated() &&
                       controller_->roomMatchesAccount();
    const auto room = valid && controller_->hasRemoteSession() ? controller_->room().roomId : 0;
    QString reason;
    const bool unlocked = realtime_ && realtime_->classicPkUnlocked();
    const bool provider = unlocked && VideoLinkRtc::available(&reason);
    if (window_) {
        if (!provider && acquisition_ && !acquisition_->status().isEmpty()) {
            const auto status = acquisition_->status();
            reason = acquisition_->busy() || reason.isEmpty() || reason == status ? status : status + '\n' + reason;
        }
        window_->setTransportStatus(provider, reason);
        window_->setRuntimeDetails(runtimeDetails_);
    }
    session_->setContext(controller_ ? controller_->accountEpoch() : 0, valid ? controller_->user().uid : 0, room,
        room && provider && controller_->state() != LiveController::State::Stopping);
    if (captureIdentityChanged) updateCaptureFormat();
    updateFriendContext();
}
bool VideoLinkHost::friendReadAllowed() const
{
    return controller_ && realtime_ && realtime_->classicPkUnlocked() && controller_->authenticated() &&
        controller_->roomMatchesAccount() &&
        controller_->state() != LiveController::State::Stopping && session_ && !session_->busy();
}
void VideoLinkHost::updateFriendContext()
{
    if (friends_) friends_->setContext(controller_ ? controller_->accountEpoch() : 0,
        controller_ ? controller_->user().uid : 0, controller_ ? controller_->room().roomId : 0, friendReadAllowed());
}
void VideoLinkHost::ensureWindow()
{
    if (window_ || !realtime_ || !realtime_->classicPkUnlocked()) return;
    window_ = new VideoLinkWindow(session_, parentWindow_);
    window_->setFriendsModel(friends_);
    QSettings preference(QStringLiteral("Livehime OBS"), QStringLiteral("RTC"));
    if (controller_) {
        QSettings microphonePreference(QDir(controller_->storageDirectory()).filePath("window-preferences.ini"), QSettings::IniFormat);
        microphoneUuid_ = microphonePreference.value("videoLink/microphoneSourceUuid").toString();
    }
    window_->setSelectedMicrophoneUuid(microphoneUuid_);
    connect(window_, &VideoLinkWindow::microphoneChanged, this, [this](const QString &uuid) {
        microphoneUuid_ = uuid;
        if (controller_) {
            QSettings settings(QDir(controller_->storageDirectory()).filePath("window-preferences.ini"), QSettings::IniFormat);
            settings.setValue("videoLink/microphoneSourceUuid", uuid);
        }
        updateMicrophone();
    });
    refreshMicrophones();
    microphoneInventory_.start();
    const auto configured = preference.value("runtimeDirectory").toString();
    const auto automaticCache = controller_ ? QDir(controller_->storageDirectory()).filePath("rtc-cache") : QString{};
    const auto normalizedConfigured = QDir::cleanPath(QDir::fromNativeSeparators(configured));
    const auto normalizedCache = QDir::cleanPath(QDir::fromNativeSeparators(automaticCache));
    const QRegularExpression oldAutomatic(QStringLiteral("/rtc-cache/runtimes/[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+-[0-9a-f]{16}-[0-9a-f]{32}$"),
                                           QRegularExpression::CaseInsensitiveOption);
    const bool automatic = !automaticCache.isEmpty() &&
        (normalizedConfigured.compare(normalizedCache, Qt::CaseInsensitive) == 0 ||
         normalizedConfigured.startsWith(normalizedCache + '/', Qt::CaseInsensitive) ||
         (!QFileInfo::exists(configured) && oldAutomatic.match(normalizedConfigured).hasMatch()));
    manualRuntime_ = !qEnvironmentVariableIsEmpty("LIVEHIME_RTC_RUNTIME_ROOT") || (!configured.isEmpty() && !automatic);
    connect(window_, &VideoLinkWindow::runtimeSetupRequested, this, [this] {
        if (!canChangeRuntime()) return;
        if (!qEnvironmentVariableIsEmpty("LIVEHIME_RTC_RUNTIME_ROOT")) {
            // The process override remains authoritative; Retry checks it again.
            VideoLinkRtc::retryAvailability();
            sync();
            return;
        }
        manualRuntime_ = false; prepareRuntime(true);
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
        refreshMicrophones();
        if (!media_) media_ = std::make_unique<VideoLinkMedia>();
        const auto epoch = session_->contextVersion();
        const QPointer<VideoLinkWindow> target(window_);
        const bool requested = media_->requestPreview(this, [this, target, epoch](QImage frame) {
            if (target && target->isVisible() && epoch == session_->contextVersion()) {
                target->setProgramPreview(frame); updateCaptureFormat();
            }
        });
        if (!requested && target && epoch == session_->contextVersion()) {
            const auto detail = media_->lastError();
            target->setPreviewError(detail.isEmpty() ? QStringLiteral("无法获取节目预览，请调整 OBS 视频设置后重试。") : detail);
        }
    });
    sync();
    QTimer::singleShot(0, this, [this] { prepareRuntime(); });
}
void VideoLinkHost::refreshMicrophones()
{
    if (!window_ || (!window_->isVisible() && !audio_ && microphoneInventory_.isActive())) return;
    QVector<QPair<QString, QString>> inputs;
    for (const auto &input : VideoLinkAudio::microphones()) inputs.append({input.uuid, input.label});
    microphoneInputs_ = inputs;
    window_->setMicrophoneInputs(inputs);
    updateMicrophone();
}
void VideoLinkHost::updateMicrophone()
{
    if (!audio_ || !rtc_) return;
    QString available;
    for (const auto &input : microphoneInputs_)
        if (input.first == microphoneUuid_) { available = input.first; break; }
    if (available == activeMicrophoneUuid_) return;
    rtc_->setMicrophoneEnabled(false);
    if (audioFrames_) { QMutexLocker lock(&audioFrames_->mutex); audioFrames_->pending.clear(); }
    // The bridge invalidates its revision before switching capture callbacks.
    // Old queued packets cannot survive either a switch or a removed source.
    const bool selected = audio_->selectMicrophone(available);
    activeMicrophoneUuid_ = selected ? available : QString{};
    rtc_->setMicrophoneEnabled(!activeMicrophoneUuid_.isEmpty());
}
bool VideoLinkHost::canChangeRuntime() const
{
    // Incoming is signaling only: no Accept, JOIN, or media has been authorized.
    // canReject also excludes an in-flight Reject while its phase is Incoming.
    return session_ && !rtc_ && (!session_->busy() ||
        (session_->phase() == VideoLinkSession::Phase::Incoming && session_->canReject()));
}
void VideoLinkHost::applyPendingRuntime()
{
    if (pendingRuntime_.isEmpty() || manualRuntime_ || !qEnvironmentVariableIsEmpty("LIVEHIME_RTC_RUNTIME_ROOT") || !canChangeRuntime()) return;
    const auto root = pendingRuntime_;
    pendingRuntime_.clear();
    runtimeDetails_ = pendingRuntimeDetails_;
    pendingRuntimeDetails_.clear();
    // A cache-ready and a latest-ready callback may describe the same root.
    // Re-checking it repeatedly would invalidate a running availability probe.
    if (appliedRuntime_ != root) {
        appliedRuntime_ = root;
        VideoLinkRtc::setRuntimeDirectory(root);
    }
}
void VideoLinkHost::prepareRuntime(bool retry)
{
    if (!window_ || !controller_ || !realtime_ || !realtime_->classicPkUnlocked() || !canChangeRuntime() || manualRuntime_ ||
        !qEnvironmentVariableIsEmpty("LIVEHIME_RTC_RUNTIME_ROOT")) return;
    if ((acquisition_ && acquisition_->busy()) || (runtimePreparationStarted_ && !retry)) return;
    runtimePreparationStarted_ = true;
    if (retry) {
        appliedRuntime_.clear();
        VideoLinkRtc::retryAvailability();
    }
    if (!acquisition_) {
        VideoLinkRuntimeAcquisition::Options options;
        options.cacheDirectory = QDir(controller_->storageDirectory()).filePath("rtc-cache");
        options.runtimeFiles = rtcruntime::relativeFiles();
        options.validateRuntime = [](const QString &root, QString *reason, QString *version) { return VideoLinkRtc::supportedRuntime(root, reason, version); };
        acquisition_ = new VideoLinkRuntimeAcquisition(std::move(options), this);
        connect(acquisition_, &VideoLinkRuntimeAcquisition::changed, this, [this] { sync(); });
        connect(acquisition_, &VideoLinkRuntimeAcquisition::ready, this, [this](const QString &root, const QString &version, bool latest) {
            const auto details = latest ? QStringLiteral("当前组件：官网直播姬 %1。").arg(version) :
                QStringLiteral("当前组件：直播姬 %1（已验证缓存/兼容组件）。").arg(version);
            const auto completedDetails = !latest && acquisition_ && !acquisition_->busy() ? details + '\n' + acquisition_->status() : details;
            if (!manualRuntime_ && qEnvironmentVariableIsEmpty("LIVEHIME_RTC_RUNTIME_ROOT")) {
                pendingRuntime_ = root; pendingRuntimeDetails_ = completedDetails;
                applyPendingRuntime();
            } else runtimeDetails_ = QStringLiteral("已准备已验证组件 %1；当前仍使用手动指定的目录。").arg(version);
            sync();
        });
        connect(acquisition_, &VideoLinkRuntimeAcquisition::failed, this, [this](const QString &reason) {
            if (!runtimeDetails_.isEmpty() && !runtimeDetails_.contains(reason)) runtimeDetails_ += '\n' + reason;
            sync();
        });
    }
    acquisition_->start();
}
QSize VideoLinkHost::publishSize() const
{
    return captureFormat_.transportSize();
}
void VideoLinkHost::updateCaptureFormat()
{
    if (updatingCaptureFormat_) return;
    QScopedValueRollback updating(updatingCaptureFormat_, true);
    captureFormat_.request(window_ ? window_->programSize() : QSize{}, streamControl_);
    const auto size = publishSize();
    // The helper queues its new dimensions before frames in the new format.
    if (rtc_) rtc_->setPublishSize(size);
    if (window_) window_->setCaptureAspectRatio(captureFormat_.requested());
    // Updating the crop ratio can synchronously revoke consent and stop media.
    if (media_ && mediaCaptureSize_ != size) {
        if (!media_->setCaptureFormat(size, 30)) {
            if (rtc_) failed(media_->lastError(), true);
            return;
        }
        mediaCaptureSize_ = size;
    }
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
    if (audioFrames_) { QMutexLocker lock(&audioFrames_->mutex); audioFrames_->active = false; audioFrames_->pending.clear(); }
    if (rtc_) rtc_->setMicrophoneEnabled(false);
    if (audio_) audio_->stop();
    audio_.reset(); audioFrames_.reset(); activeMicrophoneUuid_.clear();
    if (media_) media_->stop();
    media_.reset(); frames_.reset(); mediaCaptureSize_ = {};
    if (rtc_) {
        auto *rtc = rtc_.data(); rtc_.clear();
        rtc->disconnect(this); rtc->stop(); rtc->deleteLater();
    }
    if (!closing_) updateCaptureFormat();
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
    updateCaptureFormat();
    const auto format = publishSize();
    const auto run = run_, epoch = session_->contextVersion();
    const auto ownUid = controller_->user().uid, peerUid = session_->peerUid();
    auto current = [this, run, epoch, ownUid] {
        return run == run_ && epoch == session_->contextVersion() && controller_ &&
            controller_->authenticated() && controller_->user().uid == ownUid && controller_->roomMatchesAccount();
    };
    rtc_ = new VideoLinkRtc(this);
    auto *rtc = rtc_.data();
    rtc->setMicrophoneValidator([this, run](quint64 revision) {
        return run == run_ && audio_ && revision == audio_->captureRevision();
    });
    frames_ = std::make_shared<Frames>();
    const auto frames = frames_;
    connect(rtc, &VideoLinkRtc::connected, this, [this, current, run, frames] {
        if (!current()) return;
        if (!media_) media_ = std::make_unique<VideoLinkMedia>();
        const auto crop = window_ ? window_->selectedCrop() : QRectF{};
        if (!validCrop(crop)) { failed({}); return; }
        const auto size = publishSize();
        if (mediaCaptureSize_ != size) {
            if (!media_->setCaptureFormat(size, 30)) { failed(media_->lastError(), true); return; }
            mediaCaptureSize_ = size;
        }
        if (!media_->startRevisioned(crop, [this, run, frames](VideoLinkMedia::CapturedFrame frame) {
            {
                QMutexLocker lock(&frames->mutex);
                if (!frames->active) return;
                frames->latest = std::move(frame);
                if (frames->queued) return;
                frames->queued = true;
            }
            QMetaObject::invokeMethod(this, [this, run, frames] {
                VideoLinkMedia::CapturedFrame latest;
                { QMutexLocker lock(&frames->mutex); frames->queued = false;
                  if (!frames->active || run != run_) return;
                  latest = std::move(frames->latest); }
                if (rtc_ && media_ && !latest.image.isNull() && latest.revision == media_->captureRevision())
                    rtc_->sendVideoFrame(latest.image);
            }, Qt::QueuedConnection);
        })) { failed(media_->lastError(), true); return; }
        audio_ = std::make_unique<VideoLinkAudio>();
        audioFrames_ = std::make_shared<AudioFrames>();
        const auto audioFrames = audioFrames_;
        // Reception starts even when no microphone has been selected.
        if (!audio_->start({}, [this, run, audioFrames](VideoLinkAudio::Packet packet) {
            {
                QMutexLocker lock(&audioFrames->mutex);
                if (!audioFrames->active) return;
                if (audioFrames->pending.size() == 5) audioFrames->pending.pop_front();
                audioFrames->pending.push_back(std::move(packet));
                if (audioFrames->queued) return;
                audioFrames->queued = true;
            }
            QMetaObject::invokeMethod(this, [this, run, audioFrames] {
                std::deque<VideoLinkAudio::Packet> pending;
                { QMutexLocker lock(&audioFrames->mutex);
                  audioFrames->queued = false;
                  if (!audioFrames->active || run != run_) return;
                  pending.swap(audioFrames->pending); }
                if (!rtc_ || !audio_ || activeMicrophoneUuid_.isEmpty()) return;
                const auto revision = audio_->captureRevision();
                for (const auto &packet : pending)
                    if (packet.revision == revision) rtc_->sendMicrophoneAudio(packet.pcm, packet.revision);
            }, Qt::QueuedConnection);
        })) { failed(audio_->lastError(), true); return; }
        activeMicrophoneUuid_.clear();
        updateMicrophone();
        health_.start();
        session_->setMediaState(VideoLinkSession::MediaState::Joined);
    });
    connect(rtc, &VideoLinkRtc::remoteVideoFrame, this, [this, current, peerUid](const QString &uid, const QImage &frame) {
        if (!current()) return;
        bool ok = false; const auto peer = uid.toLongLong(&ok);
        if (!ok || peer != peerUid) { failed({}); return; }
        if (media_) media_->setRemoteFrame(frame);
    });
    connect(rtc, &VideoLinkRtc::remoteAudioFrame, this, [this, current, peerUid](const QString &uid, const QByteArray &pcm) {
        if (!current()) return;
        if (uid != QString::number(peerUid)) { failed({}); return; }
        if (audio_) audio_->setRemotePcm(pcm);
    });
    connect(rtc, &VideoLinkRtc::error, this, [this, current](const QString &reason) { if (current()) failed(reason); });
    connect(rtc, &VideoLinkRtc::disconnected, this, [this, current] {
        if (current()) session_->setMediaState(VideoLinkSession::MediaState::Idle);
    });
    auto fields = grant;
    fields.insert(QStringLiteral("expected_peer_uid"), QString::number(peerUid));
    if (!rtc->start(fields, format) && current()) failed({});
}
} // namespace livehime
