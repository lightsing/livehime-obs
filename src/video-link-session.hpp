#pragma once

#include "plugin-issue.hpp"
#include <QJsonArray>
#include <QObject>
#include <QHash>
#include <QTimer>

namespace livehime {
// Room-scoped signaling only. No media is started by a broadcast or HTTP ack.
class VideoLinkSession final : public QObject {
    Q_OBJECT
public:
    using Send = std::function<void(const VideoLinkCommand &, Callback<QJsonObject>)>;
    enum class Phase { Idle, Outgoing, Incoming, WaitingJoin, Joining, Connected, Ending, Ended };
    enum class MediaState { Idle, Joining, Joined, Failed };
    explicit VideoLinkSession(Send send, QObject *parent = nullptr);
    void setContext(quint64 accountEpoch, qint64 uid, qint64 liveRoom, bool actionsAllowed);
    void receive(const QJsonArray &events);
    void invite(qint64 peerUid);
    void accept();
    void reject();
    void cancel();
    void leave();
    void setMediaState(MediaState, const QString &detail = {});
    bool canInvite() const;
    bool canAccept() const;
    bool canReject() const;
    bool canCancel() const;
    bool canLeave() const;
    bool busy() const { return pending_ || (phase_ != Phase::Idle && phase_ != Phase::Ended); }
    Phase phase() const { return phase_; }
    qint64 peerUid() const { return peer_; }
    quint64 contextVersion() const { return epoch_; }
    QString phaseLabel() const;
    QString message() const { return message_; }
    QString invitationText() const { return invitation_; }
signals:
    void changed();
    // Validated native JOIN config with its outer stream_control/biz_extra.
    // Token bytes are preserved; never format or log this payload.
    void joinGranted(const QJsonObject &data);
    void captureFormatChanged(const QJsonObject &streamControl);
    void leaveRequested();
    void problem(const PluginIssue &issue);
private:
    bool online() const { return uid_ > 0 && room_ > 0; }
    void command(VideoLinkOp, const QString &finishedDetail = {});
    void finish(const QString &detail, bool uncertain = false);
    void tryJoin();
    void readRoster();
    bool validRoster(const QJsonObject &) const;
    bool selfOnlyRoster(const QJsonObject &) const;
    void arm(int milliseconds);
    Send send_;
    QTimer deadline_;
    QTimer rosterTimer_;
    quint64 epoch_ = 0, accountEpoch_ = 0, revision_ = 0;
    qint64 uid_ = 0, room_ = 0, peer_ = 0;
    QString session_, channel_, message_, invitation_;
    QJsonObject grant_;
    QHash<QString, qint64> retired_;
    Phase phase_ = Phase::Idle;
    bool allowed_ = false, pending_ = false, consent_ = false, uncertain_ = false, media_ = false;
    bool rosterApproved_ = false, rosterReading_ = false;
    bool inviteAcknowledged_ = false, candidateOnly_ = false;
    int source_ = 0;
    qint64 uncertainUntil_ = 0;
};
} // namespace livehime
