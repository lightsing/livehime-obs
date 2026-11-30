#include "video-link-session.hpp"
#include <QPointer>
#include <QDateTime>
#include <algorithm>
#include <cmath>

namespace livehime {
namespace {
qint64 number(const QJsonValue &v, qint64 fallback = 0)
{
    if (v.isString()) { bool ok = false; auto n = v.toString().toLongLong(&ok); return ok ? n : fallback; }
    if (!v.isDouble()) return fallback;
    auto n = v.toDouble();
    return std::isfinite(n) && std::floor(n) == n && std::abs(n) <= 9007199254740991.0 ? qint64(n) : fallback;
}
bool identifier(const QString &s)
{
    return !s.isEmpty() && s.size() <= 512 && std::none_of(s.begin(), s.end(), [](QChar c) { return c.isSpace() || c.category() == QChar::Other_Control; });
}
bool nativeVideo(const QJsonObject &data) { return data.value("biz_label").toString() == "universal_multi_conn"; }
QJsonObject joinConfig(const QJsonObject &data)
{
    // 8.15 secret e16d0 and bililive dbfb40 read the same wire shape:
    // interact_join_message/data -> config, plus outer stream_control/biz_extra.
    // Flat data remains the internal media contract. Never invent credentials or
    // combine conflicting identities from two different grant representations.
    if (!data.contains("config")) return data;
    if (!data.value("config").isObject()) return {};
    auto config = data.value("config").toObject();
    for (auto i = config.begin(); i != config.end(); ++i)
        if (data.contains(i.key()) && data.value(i.key()) != i.value()) return {};
    for (const auto &key : {"stream_control", "biz_extra"}) {
        if (!data.value(key).isObject()) return {};
        config.insert(key, data.value(key));
    }
    for (const auto &key : {"room_id", "trace_id", "reconnect"})
        if (data.contains(key)) config.insert(key, data.value(key));
    return config;
}
bool ownedRoom(const QJsonObject &data, qint64 room)
{
    if (!data.contains("room_id")) return true;
    const auto explicitRoom = number(data.value("room_id"), -1);
    // Native broadcasts may use zero for an unspecified room. This never
    // establishes ownership: the scoped roster must still prove our live room.
    return explicitRoom == 0 || explicitRoom == room;
}
constexpr int RosterRefreshMs = 10000;
constexpr int WaitingRosterRetryMs = 2000;
bool transientRosterFailure(const ApiError &error)
{
    return error.kind == ApiError::Kind::Network || error.kind == ApiError::Kind::Timeout ||
        (error.kind == ApiError::Kind::Http && error.httpStatus >= 500 && error.httpStatus <= 599);
}
}

VideoLinkSession::VideoLinkSession(Send send, QObject *parent)
    : QObject(parent), send_(std::move(send)), deadline_(this), rosterTimer_(this)
{
    deadline_.setObjectName(QStringLiteral("videoLinkDeadline"));
    deadline_.setSingleShot(true);
    rosterTimer_.setSingleShot(true);
    connect(&rosterTimer_, &QTimer::timeout, this, &VideoLinkSession::readRoster);
    connect(&deadline_, &QTimer::timeout, this, [this] {
        const bool waiting = phase_ == Phase::WaitingJoin;
        const bool release = !pending_ && !session_.isEmpty() && (media_ || waiting);
        const auto detail = waiting ? (pending_ ?
            QStringLiteral("接受邀请的结果未能确认，请先核实或挂断本次连线后重试。") : grant_.isEmpty() ?
            QStringLiteral("已接受邀请，但未在时限内收到平台视频准入，请重新发起连线。") :
            QStringLiteral("已收到视频准入，但未能在时限内确认指定主播，请重新发起连线。")) :
            QStringLiteral("本次连线等待已超时，请重新发起。");
        finish(detail, pending_);
        if (release) command(VideoLinkOp::Leave, detail);
    });
}
bool VideoLinkSession::canInvite() const { return online() && allowed_ && !pending_ && !uncertain_ && (phase_ == Phase::Idle || phase_ == Phase::Ended); }
bool VideoLinkSession::canAccept() const { return online() && allowed_ && !pending_ && phase_ == Phase::Incoming; }
bool VideoLinkSession::canReject() const { return online() && !pending_ && phase_ == Phase::Incoming; }
bool VideoLinkSession::canCancel() const { return online() && !pending_ && (phase_ == Phase::Outgoing || phase_ == Phase::WaitingJoin); }
bool VideoLinkSession::canLeave() const { return online() && !pending_ && !candidateOnly_ && !session_.isEmpty() && (phase_ == Phase::Joining || phase_ == Phase::Connected || uncertain_); }
void VideoLinkSession::arm(int milliseconds) { deadline_.start(std::clamp(milliseconds, 1000, 120000)); }

void VideoLinkSession::setContext(quint64 accountEpoch, qint64 uid, qint64 room, bool allowed)
{
    if (accountEpoch_ == accountEpoch && uid_ == uid && room_ == room) {
        if (allowed_ == allowed) return;
        allowed_ = allowed;
        if (!allowed && consent_) {
            const bool release = media_ && !pending_ && !session_.isEmpty();
            finish(QStringLiteral("当前连线条件已失效，已停止视频。"), pending_);
            if (release) command(VideoLinkOp::Leave);
        }
        else emit changed();
        return;
    }
    ++epoch_; ++revision_;
    deadline_.stop();
    rosterTimer_.stop();
    const bool stop = media_;
    accountEpoch_ = accountEpoch; uid_ = uid; room_ = room; allowed_ = allowed;
    peer_ = 0; source_ = 0; phase_ = Phase::Idle;
    pending_ = consent_ = uncertain_ = media_ = false;
    rosterApproved_ = rosterReading_ = false;
    inviteAcknowledged_ = candidateOnly_ = false;
    uncertainUntil_ = 0;
    session_.clear(); channel_.clear(); grant_ = {}; retired_.clear(); message_.clear(); invitation_.clear();
    if (stop) emit leaveRequested();
    emit captureFormatChanged({});
    emit changed();
}
void VideoLinkSession::finish(const QString &detail, bool uncertain)
{
    ++revision_;
    deadline_.stop();
    rosterTimer_.stop(); rosterApproved_ = rosterReading_ = false;
    if (!session_.isEmpty()) retired_.insert(session_, QDateTime::currentMSecsSinceEpoch());
    const auto grantedSession = grant_.value("biz_session_id").toString();
    if (identifier(grantedSession)) retired_.insert(grantedSession, QDateTime::currentMSecsSinceEpoch());
    // Keep the recent event window bounded without permanently disabling calls.
    while (retired_.size() > 256) {
        auto oldest = retired_.begin();
        for (auto i = retired_.begin(); i != retired_.end(); ++i) if (i.value() < oldest.value()) oldest = i;
        retired_.erase(oldest);
    }
    const bool stop = media_;
    pending_ = consent_ = media_ = false; uncertain_ = uncertain_ || uncertain;
    inviteAcknowledged_ = false;
    if (uncertain) {
        // A lost mutation cannot be immediately repeated. Keep a bounded local
        // waiting window; expiry only enables a new explicit user action.
        uncertainUntil_ = QDateTime::currentMSecsSinceEpoch() + 120000;
        const auto revision = revision_;
        QTimer::singleShot(120000, this, [this, revision] {
            if (revision != revision_ || !uncertain_ || QDateTime::currentMSecsSinceEpoch() < uncertainUntil_) return;
            uncertain_ = false;
            message_ = QStringLiteral("上次请求的等待期已结束，可重新确认并发起邀请。");
            emit changed();
        });
    }
    grant_ = {}; channel_.clear(); phase_ = Phase::Ended; message_ = detail; invitation_.clear();
    if (stop) emit leaveRequested();
    emit changed();
}
void VideoLinkSession::invite(qint64 peer)
{
    if (!canInvite() || peer <= 0 || peer == uid_) return;
    ++revision_;
    peer_ = peer; session_.clear(); channel_.clear(); grant_ = {}; invitation_.clear(); source_ = 0;
    rosterApproved_ = rosterReading_ = false;
    inviteAcknowledged_ = candidateOnly_ = false;
    consent_ = true; phase_ = Phase::Outgoing;
    command(VideoLinkOp::Invite);
}
void VideoLinkSession::accept()
{
    if (!canAccept()) return;
    consent_ = true; phase_ = Phase::WaitingJoin; invitation_.clear();
    command(VideoLinkOp::Accept);
}
void VideoLinkSession::reject() { if (canReject()) command(VideoLinkOp::Reject); }
void VideoLinkSession::cancel()
{
    if (!canCancel()) return;
    // Once Accept has committed, release the admitted interaction session.
    // Handle(action=3) is the native outgoing invitation cancellation path.
    command(phase_ == Phase::WaitingJoin && !session_.isEmpty() ? VideoLinkOp::Leave : VideoLinkOp::Cancel);
}
void VideoLinkSession::leave()
{
    if (!canLeave()) return;
    // Revoke local media consent immediately, before the HTTP request completes.
    const bool stop = media_; media_ = consent_ = false; grant_ = {}; invitation_.clear(); phase_ = Phase::Ending;
    if (stop) emit leaveRequested();
    command(VideoLinkOp::Leave);
}
void VideoLinkSession::command(VideoLinkOp op, const QString &finishedDetail)
{
    ++revision_;
    const bool terminating = op == VideoLinkOp::Reject || op == VideoLinkOp::Cancel || op == VideoLinkOp::Leave;
    if (terminating) {
        consent_ = false; invitation_.clear(); phase_ = Phase::Ending;
        rosterTimer_.stop(); rosterReading_ = false;
    }
    pending_ = true;
    message_ = finishedDetail;
    if (op == VideoLinkOp::Accept) message_ = QStringLiteral("正在确认接受邀请，请稍候。");
    arm(60000);
    emit changed();
    const auto revision = revision_, epoch = epoch_;
    const QPointer<VideoLinkSession> self(this);
    // An unconfirmed JOIN candidate is read-only; cancellation must not mutate
    // the candidate's session. Native outgoing cancellation supports an empty ID.
    send_({op, uid_, room_, peer_, candidateOnly_ ? QString{} : session_, source_}, [self, epoch, revision, op, terminating, finishedDetail](Result<QJsonObject> result) {
        if (!self || self->epoch_ != epoch || self->revision_ != revision) return;
        self->pending_ = false;
        if (const auto *error = std::get_if<ApiError>(&result)) {
            auto issue = PluginIssue::api(QStringLiteral("视频连线"), *error);
            emit self->problem(issue);
            if (!self || self->epoch_ != epoch || self->revision_ != revision) return;
            self->finish(error->message, error->outcomeUnknown);
            return;
        }
        if (terminating) {
            self->uncertain_ = false;
            self->finish(finishedDetail.isEmpty() ? QStringLiteral("本次视频连线已结束。") : finishedDetail);
            return;
        }
        if (op == VideoLinkOp::Invite) {
            self->phase_ = Phase::Outgoing;
            self->inviteAcknowledged_ = true;
        }
        if (op == VideoLinkOp::Invite || op == VideoLinkOp::Accept) {
            // Both Connect and Handle bind secret.dll 3e57c0 -> e16d0.
            // An Accept response may be the only delivery of the genuine grant.
            const auto join = std::get<QJsonObject>(result).value("interact_join_message").toObject();
            if (!join.isEmpty()) self->receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_JOIN"}, {"data", join}}});
            if (!self || self->epoch_ != epoch || self->revision_ != revision) return;
        }
        if (op == VideoLinkOp::Accept && self->grant_.isEmpty() && self->phase_ == Phase::WaitingJoin)
            self->message_ = QStringLiteral("已接受邀请，正在等待平台下发本次视频准入。");
        self->tryJoin();
        if (self && self->epoch_ == epoch && self->revision_ == revision) emit self->changed();
    });
}
void VideoLinkSession::tryJoin()
{
    if (!online() || !allowed_ || !consent_ || pending_ || grant_.isEmpty() ||
        (phase_ != Phase::Outgoing && phase_ != Phase::WaitingJoin)) return;
    if (session_.isEmpty() && phase_ == Phase::Outgoing && inviteAcknowledged_) {
        const auto candidate = grant_.value("biz_session_id").toString();
        if (!identifier(candidate) || retired_.contains(candidate)) return;
        session_ = candidate;
        candidateOnly_ = true;
    }
    if (session_.isEmpty() || retired_.contains(session_)) return;
    if (grant_.value("biz_session_id").toString() != session_) return;
    if (!rosterApproved_) { readRoster(); return; }
    channel_ = grant_.value("rtc_channel_id").toString();
    phase_ = Phase::Joining; media_ = true; invitation_.clear(); arm(20000);
    const auto payload = grant_; grant_ = {};
    const auto revision = revision_, epoch = epoch_;
    const QPointer<VideoLinkSession> self(this);
    emit joinGranted(payload);
    if (self && self->revision_ == revision && self->epoch_ == epoch && self->media_)
        self->rosterTimer_.start(RosterRefreshMs);
}
bool VideoLinkSession::validRoster(const QJsonObject &data) const
{
    if (data.value("biz_session_id").toString() != session_ ||
        data.value("business_label").toString() != "universal_multi_conn" || !data.value("members").isArray()) return false;
    const auto members = data.value("members").toArray();
    if (members.size() != 2) return false;
    bool own = false, peer = false;
    for (const auto &value : members) {
        const auto member = value.toObject();
        const auto uid = number(member.value("uid"));
        if (uid == uid_ && !own && number(member.value("room_id")) == room_) own = true;
        else if (uid == peer_ && !peer) peer = true;
        else return false;
    }
    return own && peer;
}
bool VideoLinkSession::selfOnlyRoster(const QJsonObject &data) const
{
    if (data.value("biz_session_id").toString() != session_ ||
        data.value("business_label").toString() != "universal_multi_conn" || !data.value("members").isArray()) return false;
    const auto members = data.value("members").toArray();
    if (members.size() != 1) return false;
    const auto member = members.first().toObject();
    return number(member.value("uid")) == uid_ && number(member.value("room_id")) == room_;
}
void VideoLinkSession::readRoster()
{
    if (pending_ || rosterReading_ || rosterTimer_.isActive() || !online() || !allowed_ || !consent_ || session_.isEmpty() ||
        (phase_ != Phase::Outgoing && phase_ != Phase::WaitingJoin && phase_ != Phase::Joining && phase_ != Phase::Connected)) return;
    rosterReading_ = true;
    if (!media_) message_ = QStringLiteral("已收到视频准入，正在确认本次连线成员。");
    const auto revision = revision_, epoch = epoch_;
    const auto queriedSession = session_;
    const QPointer<VideoLinkSession> self(this);
    send_({VideoLinkOp::Info, uid_, room_, peer_, queriedSession, source_}, [self, epoch, revision, queriedSession](Result<QJsonObject> result) {
        if (!self || self->epoch_ != epoch || self->revision_ != revision || self->session_ != queriedSession) return;
        self->rosterReading_ = false;
        const auto *data = std::get_if<QJsonObject>(&result);
        if (!data || !self->validRoster(*data)) {
            const auto *error = std::get_if<ApiError>(&result);
            const bool waiting = !self->media_ && !self->rosterApproved_ && self->consent_ &&
                ((self->phase_ == Phase::Outgoing && self->inviteAcknowledged_) || self->phase_ == Phase::WaitingJoin);
            if (waiting && self->deadline_.isActive() && self->deadline_.remainingTime() > 0 &&
                ((data && self->selfOnlyRoster(*data)) || (error && transientRosterFailure(*error)))) {
                // Connect can issue a JOIN before the invited peer accepts.
                // Preserve this same-session grant without publishing, retiring
                // it, or extending the original invitation/admission deadline.
                self->message_ = data ? QStringLiteral("正在等待指定主播进入本次连线。") :
                                       QStringLiteral("准入信息暂时不可用，正在重试确认。");
                self->rosterTimer_.start(std::min(WaitingRosterRetryMs, self->deadline_.remainingTime()));
                emit self->changed();
                return;
            }
            if (!self->media_ && !self->rosterApproved_ && self->phase_ == Phase::Outgoing && self->inviteAcknowledged_) {
                // Do not Quit a session whose ownership/peer relationship has
                // not been established. A later matching invitation/JOIN can
                // still complete this explicitly acknowledged outgoing call.
                self->retired_.insert(queriedSession, QDateTime::currentMSecsSinceEpoch());
                self->session_.clear(); self->grant_ = {}; self->candidateOnly_ = false;
                self->message_ = QStringLiteral("当前准入信息与指定主播不匹配，正在等待本次邀请的有效准入。");
                emit self->changed();
                return;
            }
            const bool release = self->media_ || self->rosterApproved_;
            self->finish(QStringLiteral("无法确认本次为指定两位主播的视频连线，已停止视频。"));
            if (release) self->command(VideoLinkOp::Leave);
            return;
        }
        self->candidateOnly_ = false;
        self->rosterApproved_ = true;
        self->message_.clear();
        const auto joinControl = self->grant_.value("stream_control").toObject();
        const auto snapshotControl = data->value("stream_control").toObject();
        auto current = [&] {
            return self && self->epoch_ == epoch && self->revision_ == revision && self->session_ == queriedSession;
        };
        if (!joinControl.isEmpty()) {
            emit self->captureFormatChanged(joinControl);
            if (!current()) return;
        }
        if (!snapshotControl.isEmpty()) {
            emit self->captureFormatChanged(snapshotControl);
            if (!current()) return;
        }
        self->tryJoin();
        if (!current()) return;
        if (self->media_) self->rosterTimer_.start(RosterRefreshMs);
        emit self->changed();
    });
}
void VideoLinkSession::receive(const QJsonArray &events)
{
    if (!online()) return;
    const auto now = QDateTime::currentMSecsSinceEpoch();
    for (auto i = retired_.begin(); i != retired_.end();) {
        if (now - i.value() > 10 * 60 * 1000) i = retired_.erase(i); else ++i;
    }
    for (const auto &value : events) {
        const auto event = value.toObject();
        const auto cmd = event.value("cmd").toString().section(':', 0, 0);
        const auto rawData = event.value("data").toObject();
        const auto data = cmd == "UNIVERSAL_INTERACT_JOIN" ? joinConfig(rawData) : rawData;
        if (!nativeVideo(data)) continue;
        const auto session = data.value("biz_session_id").toString();
        if (!identifier(session)) continue;
        if (!ownedRoom(data, room_)) continue;
        if (cmd == "UNIVERSAL_INTERACT_STREAM_CONTROL" && session == session_ && number(data.value("uid")) == uid_ &&
            rosterApproved_ && consent_) {
            const auto control = data.value("stream_control").toObject();
            if (!control.isEmpty()) emit captureFormatChanged(control);
            continue;
        }
        // An authoritative owned-session leave can resolve a lost HTTP outcome.
        if (cmd == "UNIVERSAL_INTERACT_LEAVE" && session == session_ && number(data.value("uid")) == uid_) {
            const auto channel = data.value("rtc_channel_id").toString();
            if (!channel_.isEmpty() && channel != channel_) continue;
            uncertain_ = false; finish(QStringLiteral("服务器已结束本次视频连线。")); continue;
        }
        if (cmd == "UNIVERSAL_INTERACT_OPERATION" && session == session_) {
            const auto operation = number(data.value("operation_type"));
            const auto actor = number(data.value("operator_uid"));
            if ((actor == peer_ || actor == uid_) && (operation == 2 || operation == 3)) {
                uncertain_ = false; finish(QStringLiteral("邀请已被拒绝或撤回。")); continue;
            }
        }
        if (retired_.contains(session)) continue;
        if (cmd == "UNIVERSAL_INTERACT_INVITATION") {
            if (number(data.value("uid")) != uid_) continue;
            const auto initiator = number(data.value("initiator"));
            const auto peer = initiator == uid_ ? number(data.value("peer_uid")) : initiator;
            if (peer <= 0 || peer == uid_) continue;
            if (initiator == uid_) {
                const bool replaceWaiting = inviteAcknowledged_ && !media_ && !rosterApproved_;
                if (phase_ != Phase::Outgoing || peer != peer_ ||
                    (!session_.isEmpty() && session_ != session && !candidateOnly_ && !replaceWaiting)) continue;
                if (!session_.isEmpty() && session_ != session) {
                    ++revision_; rosterReading_ = rosterApproved_ = false; rosterTimer_.stop();
                    retired_.insert(session_, QDateTime::currentMSecsSinceEpoch());
                    if (grant_.value("biz_session_id").toString() != session) grant_ = {};
                }
                candidateOnly_ = false;
                session_ = session; tryJoin(); emit changed(); continue;
            }
            if (phase_ == Phase::WaitingJoin && peer == peer_ && session_ != session && !media_ && !rosterApproved_)
                finish(QStringLiteral("邀请会话已变化，请重新确认本次邀请。"));
            if (phase_ == Phase::Incoming && session_ == session) continue;
            if (phase_ != Phase::Idle && phase_ != Phase::Ended) continue;
            if (uncertain_) continue;
            ++revision_; phase_ = Phase::Incoming; peer_ = peer; session_ = session;
            rosterApproved_ = rosterReading_ = false;
            inviteAcknowledged_ = candidateOnly_ = false;
            consent_ = pending_ = false; grant_ = {}; source_ = int(number(data.value("source")));
            invitation_ = QStringLiteral("%1 邀请你进行视频连线").arg(data.value("user_info").toObject().value("uname").toString().left(80));
            message_.clear();
            const auto seconds = number(data.value("invitation_timeout"), 60);
            arm(int(std::clamp<qint64>(seconds, 1, 120) * 1000)); emit changed();
        } else if (cmd == "UNIVERSAL_INTERACT_JOIN") {
            // An invitation-scoped grant can precede the click/runtime setup.
            // Retain it privately; tryJoin still requires explicit consent, a
            // successful Handle response and strict same-session roster proof.
            const bool incomingCandidate = phase_ == Phase::Incoming && session == session_;
            if ((!incomingCandidate && (!allowed_ || !consent_)) || number(data.value("uid")) != uid_ ||
                (phase_ != Phase::Outgoing && phase_ != Phase::WaitingJoin && !incomingCandidate) ||
                (!session_.isEmpty() && session != session_) ||
                !identifier(data.value("rtc_channel_id").toString()) ||
                data.value("join_token").toString().isEmpty() || data.value("join_token").toString().size() > 65536 ||
                !data.value("enable_video").toBool(false)) continue;
            // Keep the candidate whose roster is being confirmed. Repeated
            // broadcasts cannot exchange its channel/token during that read or
            // its bounded retry window; a new session requires fresh scope.
            if (!grant_.isEmpty() && (rosterReading_ || rosterTimer_.isActive()) && data != grant_) continue;
            grant_ = data; tryJoin(); emit changed();
        }
    }
}
void VideoLinkSession::setMediaState(MediaState state, const QString &detail)
{
    if (state == MediaState::Joined && media_ && consent_ && phase_ == Phase::Joining) {
        deadline_.stop(); phase_ = Phase::Connected; message_.clear(); emit changed();
    } else if ((state == MediaState::Failed || state == MediaState::Idle) && media_) {
        const bool release = online() && !pending_ && !session_.isEmpty();
        finish(detail.isEmpty() ? QStringLiteral("媒体连接已停止。") : detail);
        if (release) command(VideoLinkOp::Leave);
    }
}
QString VideoLinkSession::phaseLabel() const
{
    if (!online()) return QStringLiteral("开播后可使用");
    switch (phase_) {
    case Phase::Idle: return QStringLiteral("尚未连线");
    case Phase::Outgoing: return QStringLiteral("等待对方接受");
    case Phase::Incoming: return QStringLiteral("收到视频邀请");
    case Phase::WaitingJoin: return QStringLiteral("等待服务器准入");
    case Phase::Joining: return QStringLiteral("正在连接视频");
    case Phase::Connected: return QStringLiteral("视频连线中");
    case Phase::Ending: return QStringLiteral("正在挂断");
    case Phase::Ended: return QStringLiteral("连线已结束");
    }
    return {};
}
} // namespace livehime
