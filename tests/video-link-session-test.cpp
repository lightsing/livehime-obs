#include "video-link-session.hpp"
#include "video-link-capture-format.hpp"
#include <QCoreApplication>
#include <QEventLoop>
#include <QUrlQuery>
#include <cstdio>
#include <cstdlib>

using namespace livehime;
namespace {
void check(bool ok, const char *why) { if (!ok) { std::fprintf(stderr, "%s\n", why); std::exit(1); } }
QJsonObject invitation(QString session = "s1", qint64 uid = 7, qint64 initiator = 8, qint64 peer = 7) {
    return {{"cmd", "UNIVERSAL_INTERACT_INVITATION"}, {"data", QJsonObject{{"uid", uid}, {"initiator", initiator},
        {"peer_uid", peer}, {"biz_session_id", session}, {"biz_label", "universal_multi_conn"},
        {"source", 0}, {"invitation_timeout", 60}, {"user_info", QJsonObject{{"uname", "Peer"}}}}}};
}
QJsonObject join(QString session = "s1", qint64 uid = 7) {
    return {{"cmd", "UNIVERSAL_INTERACT_JOIN"}, {"data", QJsonObject{{"uid", uid}, {"biz_session_id", session},
        {"rtc_channel_id", "r1"}, {"join_token", "credential-never-display"}, {"enable_video", true},
        {"biz_label", "universal_multi_conn"}}}};
}
QJsonObject end(QString session = "s1") {
    return {{"cmd", "UNIVERSAL_INTERACT_LEAVE"}, {"data", QJsonObject{{"uid", 7}, {"biz_session_id", session},
        {"rtc_channel_id", "r1"}, {"biz_label", "universal_multi_conn"}, {"close_user_reason", 2}}}};
}
struct Call { VideoLinkCommand command; Callback<QJsonObject> done; };
QJsonObject roster(const QString &session) {
    return {{"biz_session_id", session}, {"business_label", "universal_multi_conn"},
        {"members", QJsonArray{QJsonObject{{"uid", 7}, {"room_id", 123}}, QJsonObject{{"uid", 8}, {"room_id", 456}}}}};
}
QJsonObject selfOnlyRoster(const QString &session) {
    auto result = roster(session);
    result["members"] = QJsonArray{QJsonObject{{"uid", 7}, {"room_id", 123}}};
    return result;
}
void waitForRosterRetry()
{
    QEventLoop loop;
    QTimer::singleShot(2300, &loop, &QEventLoop::quit);
    loop.exec();
}
}
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QList<Call> calls;
    auto approveRoster = [&](const QString &id) {
        check(!calls.isEmpty() && calls.first().command.operation == VideoLinkOp::Info, "grant requires owned roster request");
        check(calls.first().command.bizSessionId == id && calls.first().command.roomId == 123, "roster query bound to granted owned session");
        calls.takeFirst().done(roster(id));
    };
    VideoLinkSession s([&](const VideoLinkCommand &c, Callback<QJsonObject> done) { calls.append({c, std::move(done)}); });
    int joins = 0, leaves = 0;
    QObject::connect(&s, &VideoLinkSession::joinGranted, &s, [&](const QJsonObject &p) {
        ++joins; check(p.value("join_token").toString() == "credential-never-display", "grant payload preserved privately");
    });
    QObject::connect(&s, &VideoLinkSession::leaveRequested, &s, [&] { ++leaves; });
    s.invite(8); check(calls.isEmpty(), "no anonymous requests");
    s.setContext(1, 7, 123, false);
    s.invite(8); s.receive({join()}); check(calls.isEmpty() && joins == 0, "gate blocks join and invite");
    s.receive({invitation()}); check(s.canReject() && !s.canAccept(), "decline possible while media unsupported");
    s.setContext(1, 7, 123, true); s.accept();
    check(s.invitationText().isEmpty(), "accept immediately clears invitation prompt");
    check(calls.size() == 1 && calls[0].command.operation == VideoLinkOp::Accept && calls[0].command.peerUid == 8, "explicit accept uses inviter");
    s.receive({join("s1", 99), join("other"), join()}); check(joins == 0, "grant needs own uid session and ack");
    calls.takeFirst().done(QJsonObject{});
    check(joins == 0, "HTTP ack and grant cannot start media without two-member roster");
    approveRoster("s1");
    check(joins == 1 && s.phase() == VideoLinkSession::Phase::Joining, "join after consent ack and correlated grant");
    s.receive({join(), invitation()}); check(joins == 1, "duplicate broadcasts do not repeat media");
    s.setMediaState(VideoLinkSession::MediaState::Joined);
    check(s.canLeave() && s.phase() == VideoLinkSession::Phase::Connected, "media success independent of HTTP");
    check(s.invitationText().isEmpty(), "connected session has no stale invitation prompt");
    s.leave(); check(leaves == 1 && calls.size() == 1, "leave stops local media before ack");
    check(s.phase() == VideoLinkSession::Phase::Ending && s.phaseLabel() == QStringLiteral("正在挂断") && s.busy() &&
        !s.canInvite() && !s.canLeave() && s.invitationText().isEmpty(), "async quit accurately exposes termination state");
    s.receive({end()}); calls.takeFirst().done(QJsonObject{});
    s.receive({join(), invitation()}); check(joins == 1 && s.phase() == VideoLinkSession::Phase::Ended, "late ack and retired grants ignored");
    check(!s.busy(), "terminal acknowledgement clears busy state");
    s.invite(8); check(calls.size() == 1, "single outgoing peer");
    s.receive({join("s2")}); calls.takeFirst().done(QJsonObject{});
    check(joins == 1 && calls.size() == 1 && calls.first().command.operation == VideoLinkOp::Info,
        "outgoing JOIN without inviter echo queries candidate roster after ack");
    s.receive({invitation("s2", 7, 7, 9)}); check(joins == 1, "another peer cannot grant outgoing consent");
    approveRoster("s2"); check(joins == 2, "outgoing call works when server never echoes invitation to inviter");
    s.setContext(1, 7, 456, true); check(leaves == 2 && s.canInvite(), "room switch stops media and clears consent");
    s.receive({join("s2")}); check(joins == 2, "old room join cannot start media");
    s.invite(8); auto stale = calls.takeFirst();
    s.setContext(2, 10, 789, true); stale.done(QJsonObject{});
    check(s.phase() == VideoLinkSession::Phase::Idle && s.canInvite(), "old account callback ignored");
    s.setContext(3, 7, 123, true); s.receive({invitation("s3")}); s.accept();
    auto accept = calls.takeFirst(); s.receive({end("s3")}); accept.done(QJsonObject{});
    s.receive({join("s3")}); check(joins == 2, "revoked invitation beats late accept");
    s.invite(8); ApiError lost{ApiError::Kind::Timeout, "lost"}; lost.outcomeUnknown = true;
    calls.takeFirst().done(lost); check(!s.canInvite(), "unknown mutations require new context before retry");
    s.setContext(4, 7, 123, true);
    auto timed = invitation("s4"); auto data = timed.value("data").toObject(); data["invitation_timeout"] = 1; timed["data"] = data;
    s.receive({timed}); QEventLoop loop; QTimer::singleShot(1100, &loop, &QEventLoop::quit); loop.exec();
    s.receive({invitation("s4"), join("s4")}); check(!s.canAccept() && joins == 2, "timeout retires invitation");

    s.setContext(5, 7, 123, true); s.receive({invitation("s5")}); s.accept();
    calls.takeFirst().done(lost);
    check(s.canLeave() && !s.canInvite(), "known session supports manual recovery after unknown accept");
    s.leave(); calls.takeFirst().done(QJsonObject{});
    check(s.canInvite(), "confirmed quit clears uncertainty without restarting stream");
    s.receive({invitation("s6")}); s.accept(); calls.takeFirst().done(QJsonObject{}); s.receive({join("s6")}); approveRoster("s6");
    const int beforeFailure = leaves;
    s.setMediaState(VideoLinkSession::MediaState::Failed, "local media failure");
    check(leaves == beforeFailure + 1 && calls.size() == 1 && calls.first().command.operation == VideoLinkOp::Leave,
        "media failure stops locally and releases granted server session once");
    calls.takeFirst().done(QJsonObject{}); check(s.canInvite(), "media failure cleanup permits retry");
    const int beforeGroup = joins;
    s.receive({invitation("s7")}); s.accept(); calls.takeFirst().done(QJsonObject{}); s.receive({join("s7")});
    auto group = roster("s7"); auto members = group.value("members").toArray(); members.append(QJsonObject{{"uid", 9}}); group["members"] = members;
    calls.takeFirst().done(group);
    check(joins == beforeGroup && calls.isEmpty() && s.phase() == VideoLinkSession::Phase::Ended,
        "unconfirmed group snapshot never starts media or mutates another session");

    // Independent outbound flows deliberately contain no self INVITATION echo.
    QList<Call> outbound;
    VideoLinkSession o([&](const VideoLinkCommand &command, Callback<QJsonObject> done) { outbound.append({command, std::move(done)}); });
    int outgoingGrants = 0;
    QObject::connect(&o, &VideoLinkSession::joinGranted, &o, [&](const QJsonObject &) { ++outgoingGrants; });
    auto approveOutbound = [&](const QString &id) {
        check(outbound.size() == 1 && outbound.first().command.operation == VideoLinkOp::Info &&
            outbound.first().command.bizSessionId == id, "candidate read is exact and read-only");
        outbound.takeFirst().done(roster(id));
    };
    o.setContext(1, 7, 123, true); o.invite(8); outbound.takeFirst().done(QJsonObject{});
    check(outbound.isEmpty() && outgoingGrants == 0, "ack alone cannot invent a media session");
    o.receive({join("ack-first")}); approveOutbound("ack-first");
    check(outgoingGrants == 1, "ack-before-JOIN admits after strict roster without self echo");
    o.setContext(2, 7, 123, true); o.invite(8);
    outbound.takeFirst().done(QJsonObject{{"interact_join_message", join("native-ack").value("data")}});
    approveOutbound("native-ack");
    check(outgoingGrants == 2, "verified native Connect ACK JOIN object uses same strict roster admission");

    o.setContext(3, 7, 123, true); o.invite(8); outbound.takeFirst().done(QJsonObject{});
    o.receive({join("wrong-peer")});
    auto wrong = roster("wrong-peer"); wrong["members"] = QJsonArray{QJsonObject{{"uid", 7}, {"room_id", 123}}, QJsonObject{{"uid", 99}}};
    outbound.takeFirst().done(wrong);
    check(outbound.isEmpty() && outgoingGrants == 2 && o.phase() == VideoLinkSession::Phase::Outgoing,
        "wrong peer roster neither publishes nor Quits an unconfirmed session");
    o.receive({join("wrong-peer")}); check(outbound.isEmpty(), "rejected candidate is not retried by stale grant");
    o.receive({join("group-candidate")});
    auto outgoingGroup = roster("group-candidate"); auto groupMembers = outgoingGroup.value("members").toArray();
    groupMembers.append(QJsonObject{{"uid", 9}}); outgoingGroup["members"] = groupMembers;
    outbound.takeFirst().done(outgoingGroup);
    check(outbound.isEmpty() && outgoingGrants == 2 && o.phase() == VideoLinkSession::Phase::Outgoing,
        "outgoing group candidate never receives publication or Quit");
    o.receive({invitation("right-peer", 7, 7, 8), join("right-peer")}); approveOutbound("right-peer");
    check(outgoingGrants == 3, "later matching invitation can still complete acknowledged outgoing call");

    o.setContext(4, 7, 123, true); o.invite(8); outbound.takeFirst().done(QJsonObject{});
    o.receive({join("old-candidate")}); auto oldRoster = outbound.takeFirst();
    o.receive({invitation("new-candidate", 7, 7, 8), join("new-candidate")});
    oldRoster.done(roster("old-candidate"));
    check(outgoingGrants == 3 && outbound.size() == 1, "late prior-candidate roster cannot authorize media or mutation");
    approveOutbound("new-candidate"); check(outgoingGrants == 4, "new matching invitation supersedes in-flight candidate safely");

    o.setContext(5, 7, 123, true); o.invite(8); o.receive({join("unknown")}); outbound.takeFirst().done(lost);
    o.receive({join("unknown")});
    check(outbound.isEmpty() && outgoingGrants == 4 && !o.canInvite(), "unknown invite outcome cannot use stored JOIN or query candidate");

    o.setContext(6, 7, 123, true); o.invite(8); outbound.takeFirst().done(QJsonObject{}); o.receive({join("unconfirmed")});
    auto unconfirmedRead = outbound.takeFirst(); o.cancel();
    check(outbound.size() == 1 && outbound.first().command.operation == VideoLinkOp::Cancel && outbound.first().command.bizSessionId.isEmpty(),
        "cancel never mutates an unconfirmed candidate session ID");
    unconfirmedRead.done(roster("unconfirmed")); outbound.takeFirst().done(QJsonObject{});
    check(outgoingGrants == 4, "cancel invalidates in-flight roster approval");
    o.invite(8); outbound.takeFirst().done(QJsonObject{}); o.receive({join("unconfirmed")});
    check(outbound.isEmpty(), "previous call grant cannot bind a new acknowledged invitation");
    o.receive({join("fresh-call")}); approveOutbound("fresh-call");
    check(outgoingGrants == 5, "new acknowledged call still accepts its fresh roster-verified grant");
    o.setContext(7, 0, 0, false);

    QList<Call> retries;
    VideoLinkSession r([&](const VideoLinkCommand &command, Callback<QJsonObject> done) { retries.append({command, std::move(done)}); });
    int retriedGrants = 0;
    QObject::connect(&r, &VideoLinkSession::joinGranted, &r, [&](const QJsonObject &) { ++retriedGrants; });
    r.setContext(1, 7, 123, true); r.invite(8);
    retries.takeFirst().done(QJsonObject{{"interact_join_message", join("waiting-peer").value("data")}});
    retries.takeFirst().done(selfOnlyRoster("waiting-peer"));
    check(retries.isEmpty() && retriedGrants == 0 && r.phase() == VideoLinkSession::Phase::Outgoing,
        "native ACK self-only roster waits without retiring session publishing or Quit");
    r.receive({join("waiting-peer")});
    check(retries.isEmpty(), "duplicate JOIN honors pending roster backoff");
    waitForRosterRetry();
    check(retries.size() == 1 && retries.first().command.operation == VideoLinkOp::Info &&
        retries.first().command.bizSessionId == "waiting-peer", "self-only admission retries same session read-only");
    retries.takeFirst().done(roster("waiting-peer"));
    check(retriedGrants == 1 && r.phase() == VideoLinkSession::Phase::Joining && r.message().isEmpty(),
        "peer joining later admits preserved ACK grant and clears waiting status");

    r.setContext(2, 7, 123, true); r.receive({invitation("incoming-retry")}); r.accept(); retries.takeFirst().done(QJsonObject{});
    r.receive({join("incoming-retry")}); retries.takeFirst().done(ApiError{ApiError::Kind::Timeout, "temporary"});
    check(retries.isEmpty() && retriedGrants == 1 && r.phase() == VideoLinkSession::Phase::WaitingJoin,
        "consented incoming session tolerates temporary roster failure without publication or Quit");
    waitForRosterRetry();
    check(retries.size() == 1 && retries.first().command.operation == VideoLinkOp::Info, "temporary roster error schedules bounded retry");
    retries.takeFirst().done(roster("incoming-retry"));
    check(retriedGrants == 2, "incoming accepted session recovers after temporary roster error");

    r.setContext(3, 7, 123, true); r.receive({invitation("incoming-self")}); r.accept(); retries.takeFirst().done(QJsonObject{});
    r.receive({join("incoming-self")}); retries.takeFirst().done(selfOnlyRoster("incoming-self"));
    check(retries.isEmpty() && r.phase() == VideoLinkSession::Phase::WaitingJoin && retriedGrants == 2,
        "accepted incoming self-only roster also preserves consent while waiting");
    r.receive({invitation("incoming-replacement")});
    check(r.phase() == VideoLinkSession::Phase::Incoming && r.canAccept() && retries.isEmpty(),
        "changed incoming session cancels retry and requires fresh explicit consent");
    r.setContext(4, 7, 123, true); r.invite(8);
    retries.takeFirst().done(QJsonObject{{"interact_join_message", join("cancel-retry").value("data")}});
    retries.takeFirst().done(selfOnlyRoster("cancel-retry")); r.cancel();
    check(retries.size() == 1 && retries.first().command.operation == VideoLinkOp::Cancel && retries.first().command.bizSessionId.isEmpty(),
        "cancel during unconfirmed retry uses native outgoing cancellation only");
    auto cancelRetry = retries.takeFirst();
    QList<Call> revokedCalls;
    VideoLinkSession revoked([&](const VideoLinkCommand &command, Callback<QJsonObject> done) { revokedCalls.append({command, std::move(done)}); });
    revoked.setContext(1, 7, 123, true); revoked.invite(8);
    revokedCalls.takeFirst().done(QJsonObject{{"interact_join_message", join("revoked-retry").value("data")}});
    revokedCalls.takeFirst().done(selfOnlyRoster("revoked-retry"));
    revoked.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_OPERATION"}, {"data", QJsonObject{
        {"biz_label", "universal_multi_conn"}, {"biz_session_id", "revoked-retry"}, {"operator_uid", 8}, {"operation_type", 3}}}}});
    waitForRosterRetry();
    check(retries.isEmpty() && retriedGrants == 2 && r.phase() == VideoLinkSession::Phase::Ending,
        "pending cancellation cancels roster retry and cannot publish or send Quit");
    check(revokedCalls.isEmpty() && revoked.phase() == VideoLinkSession::Phase::Ended,
        "server withdrawal cancels self-only retry without publication or Quit");
    cancelRetry.done(QJsonObject{});
    r.setContext(5, 7, 123, true); r.invite(8);
    retries.takeFirst().done(QJsonObject{{"interact_join_message", join("retry-replaced").value("data")}});
    retries.takeFirst().done(selfOnlyRoster("retry-replaced"));
    r.receive({invitation("retry-replaced", 7, 7, 8)});
    r.receive({invitation("replacement", 7, 7, 8), join("replacement")});
    check(retries.size() == 1 && retries.first().command.operation == VideoLinkOp::Info &&
        retries.first().command.bizSessionId == "replacement", "new matching invitation cancels prior same-peer retry");
    retries.takeFirst().done(roster("replacement"));
    check(retriedGrants == 3, "replacement session can admit only its fresh strict roster");

    // Template lifetime follows the approved interaction session, even when
    // account/room contextVersion never changes between consecutive calls.
    QList<Call> formatCalls;
    QList<QJsonObject> formats;
    VideoLinkSession formatSession([&](const VideoLinkCommand &command, Callback<QJsonObject> done) {
        formatCalls.append({command, std::move(done)});
    });
    QObject::connect(&formatSession, &VideoLinkSession::captureFormatChanged, &formatSession,
                     [&](const QJsonObject &control) { formats.append(control); });
    formatSession.setContext(1, 7, 123, true);
    const auto stableContext = formatSession.contextVersion();
    const QJsonObject firstControl{{"pub_sub_control", QJsonObject{{"rtc_resolution", QJsonObject{
        {"horizontal_width", 960}, {"horizontal_height", 720}, {"vertical_width", 720}, {"vertical_height", 1280}}}}}};
    const QJsonObject updatedControl{{"pub_sub_control", QJsonObject{{"rtc_resolution", QJsonObject{
        {"horizontal_width", 1280}, {"horizontal_height", 960}}}}}};
    formatSession.invite(8);
    auto firstJoin = join("format-first");
    auto firstGrant = firstJoin.value("data").toObject(); firstGrant["stream_control"] = firstControl;
    firstJoin["data"] = firstGrant;
    formatCalls.takeFirst().done(QJsonObject{{"interact_join_message", firstGrant}});
    check(formats.last().isEmpty() && formatCalls.size() == 1,
          "unapproved JOIN template cannot configure host before strict roster admission");
    formatCalls.takeFirst().done(roster("format-first"));
    check(formats.last() == firstControl, "approved own JOIN forwards exact native stream_control path");
    formatSession.setMediaState(VideoLinkSession::MediaState::Joined);
    auto update = firstGrant; update["stream_control"] = updatedControl;
    formatSession.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_STREAM_CONTROL"}, {"data", update}}});
    check(formats.last() == updatedControl, "active owned session template update reaches host policy");
    const int beforeForeignUpdate = formats.size(); update["uid"] = 99;
    formatSession.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_STREAM_CONTROL"}, {"data", update}}});
    check(formats.size() == beforeForeignUpdate, "foreign UID cannot hot-update capture template");
    update["uid"] = 7; update["room_id"] = 999;
    formatSession.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_STREAM_CONTROL"}, {"data", update}}});
    check(formats.size() == beforeForeignUpdate, "foreign explicit room cannot hot-update owned capture template");
    formatSession.receive({end("format-first")});
    check(formats.last().isEmpty() && formatSession.contextVersion() == stableContext,
          "ending call clears its template without needing account or room change");
    formatSession.invite(8);
    check(formats.last().isEmpty(), "same-room next outgoing call starts without previous template");
    formatCalls.takeFirst().done(QJsonObject{{"interact_join_message", join("format-second").value("data")}});
    formatCalls.takeFirst().done(roster("format-second"));
    check(formats.last().isEmpty() && formatSession.phase() == VideoLinkSession::Phase::Joining,
          "next admitted call with no server template retains native fallback, never prior call ratio");
    formatSession.receive({end("format-second"), invitation("format-third")});
    check(formats.last().isEmpty() && formatSession.phase() == VideoLinkSession::Phase::Incoming,
          "fresh incoming session clears template within unchanged account and room");

    VideoLinkCaptureFormat capturePolicy;
    capturePolicy.request(QSize(1920, 1080), firstControl);
    check(capturePolicy.requested() == QSize(960, 720) && capturePolicy.freeze() == QSize(960, 720),
          "host freezes negotiated non-square template as shared media/helper contract");
    capturePolicy.request(QSize(1920, 1080), updatedControl);
    check(capturePolicy.pendingChange() && capturePolicy.requested() == QSize(1280, 960) &&
          capturePolicy.effective() == QSize(960, 720) && capturePolicy.freeze() == QSize(960, 720),
          "active platform update cannot silently change either side of running raw video contract");
    capturePolicy.release();
    check(!capturePolicy.pendingChange() && capturePolicy.freeze() == QSize(1280, 960),
          "released next run applies actual latest negotiated format");
    capturePolicy.release(); capturePolicy.request(QSize(1920, 1080), {});
    check(capturePolicy.freeze() == QSize(1280, 720), "same-room next run without template uses native horizontal fallback");
    check(VideoLinkCaptureFormat::resolve(QSize(720, 1280), firstControl) == QSize(720, 1280) &&
          VideoLinkCaptureFormat::resolve(QSize(1080, 1080), {}) == QSize(720, 1280),
          "portrait and native square orientation choose vertical specifications");
    auto invalidControl = firstControl;
    invalidControl["pub_sub_control"] = QJsonObject{{"rtc_resolution", QJsonObject{
        {"horizontal_width", 1920}, {"horizontal_height", 1920}}}};
    check(VideoLinkCaptureFormat::resolve(QSize(1920, 1080), invalidControl) == QSize(1280, 720),
          "unsupported platform dimensions fall back within shared provider/capture limits");

    VideoLinkCommand c{VideoLinkOp::Invite, 7, 123, 8, {}, 0};
    auto request = protocol::videoLink(c, "csrf", 1700000000);
    QUrlQuery q(QString::fromUtf8(request.body));
    check(request.method == "POST" && request.changesState && request.url.path() == "/xlive/app-blink/v2/universalInteract/Connect" &&
        q.queryItemValue("business_label") == "universal_multi_conn" && q.queryItemValue("cancel_current") == "0" &&
        q.hasQueryItem("invited_type") && !q.hasQueryItem("room_id") && !q.hasQueryItem("invite_uids"), "native single peer Connect fields");
    check(!request.signedBytes.contains("csrf") && q.queryItemValue("csrf") == "csrf" && q.hasQueryItem("sign"), "sign precedes csrf");
    c.bizSessionId = "s1";
    for (auto op : {VideoLinkOp::Accept, VideoLinkOp::Reject, VideoLinkOp::Cancel}) {
        c.operation = op; request = protocol::videoLink(c, "csrf", 1700000000); q = QUrlQuery(QString::fromUtf8(request.body));
        check(request.url.path() == "/xlive/app-blink/v1/universalInteract/Handle" && q.queryItemValue("biz_session_id") == "s1" &&
            q.queryItemValue("action_type") == (op == VideoLinkOp::Cancel ? "0" : "1"), "invitation handle differs from application/cancel action type");
        check(q.queryItemValue("action") == (op == VideoLinkOp::Accept ? "1" : op == VideoLinkOp::Reject ? "2" : "3"), "native handle actions");
    }
    c.operation = VideoLinkOp::Leave; request = protocol::videoLink(c, "csrf", 1700000000);
    check(request.url.path() == "/xlive/app-blink/v1/universalInteract/Quit", "universal quit never legacy cancelNew");
    c.operation = VideoLinkOp::Info; request = protocol::videoLink(c, "csrf", 1700000000); q = QUrlQuery(request.url);
    check(request.method == "GET" && !request.changesState && request.url.path() == "/xlive/app-blink/v2/universalInteract/UniversalInfo" &&
        q.queryItemValue("room_id") == "123" && q.queryItemValue("biz_session_id") == "s1" && q.queryItemValue("csrf") == "csrf" &&
        !request.signedBytes.contains("csrf"), "owned native roster GET signs before csrf");
    c.uid = 0; check(protocol::videoLink(c, "csrf", 0).url.isEmpty(), "invalid identity rejected");
    c.uid = 7; c.operation = static_cast<VideoLinkOp>(99);
    check(protocol::videoLink(c, "csrf", 0).url.isEmpty(), "unknown operations never map to cancel");
    return 0;
}
