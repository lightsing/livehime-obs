#include "video-link-session.hpp"
#include "video-link-capture-format.hpp"
#include <QCoreApplication>
#include <QEventLoop>
#include <QJsonDocument>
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
Result<QJsonObject> nativeResponse(const QString &session)
{
    // Exact 8.15 e16d0 wire paths, through the production HTTP envelope parser.
    // These are offline fixtures; their opaque credential is never used by RTC.
    auto bytes = QByteArrayLiteral(R"({"code":0,"message":"0","data":{"interact_join_message":{
        "config":{"uid":7,"rtc_channel_id":"native-rtc-channel","join_token":"opaque+/=:signed bytes",
            "biz_label":"universal_multi_conn","biz_session_id":"native-session","enable_video":true,
            "enable_audio":true,"enable_external_video_capture":true,"wait_remote_timeout":20},
        "biz_extra":{"interact_scene":1},"stream_control":{"pub_sub_control":{}},"reconnect":false}}})");
    bytes.replace("native-session", session.toUtf8());
    return protocol::envelope(bytes);
}
QJsonObject nativePush(const QString &session)
{
    const auto response = nativeResponse(session);
    check(std::holds_alternative<QJsonObject>(response), "raw native success envelope parsed");
    return {{"cmd", "UNIVERSAL_INTERACT_JOIN:1"},
        {"data", std::get<QJsonObject>(response).value("interact_join_message")}};
}
Result<QJsonObject> nativeRoster(const QString &session)
{
    auto bytes = QByteArrayLiteral(R"({"code":0,"message":"0","data":{
        "biz_session_id":"native-session","business_label":"universal_multi_conn","interact_channel_id":"business-channel",
        "version":1,"members_version":2,"session_status":1,"room_owner":8,
        "members":[{"uid":7,"room_id":123,"join_time":1700000000},{"uid":8,"room_id":456,"join_time":1700000001}]}})");
    bytes.replace("native-session", session.toUtf8());
    return protocol::envelope(bytes);
}
void expireDeadline(VideoLinkSession &session)
{
    auto *deadline = session.findChild<QTimer *>(QStringLiteral("videoLinkDeadline"));
    check(deadline && deadline->isSingleShot() && deadline->isActive(), "bounded admission deadline is armed");
    deadline->stop();
    check(QMetaObject::invokeMethod(deadline, "timeout", Qt::DirectConnection), "admission deadline delivered");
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

    // Native Handle/Connect success objects and broadcasts use nested config.
    // Exercise event order through raw envelopes, including runtime setup before
    // the click. A push or HTTP acknowledgement alone never starts publication.
    QList<Call> nativeCalls;
    VideoLinkSession native([&](const VideoLinkCommand &c, Callback<QJsonObject> done) {
        nativeCalls.append({c, std::move(done)});
    });
    int nativeGrants = 0;
    QObject::connect(&native, &VideoLinkSession::joinGranted, &native, [&](const QJsonObject &p) {
        ++nativeGrants;
        check(p.value("uid").toInteger() == 7 && p.value("biz_label").toString() == "universal_multi_conn" &&
            p.value("rtc_channel_id").toString() == "native-rtc-channel" &&
            p.value("join_token").toString() == "opaque+/=:signed bytes" && p.value("enable_video").toBool() &&
            p.value("biz_extra").toObject().value("interact_scene").toInt() == 1 &&
            p.value("stream_control").toObject().contains("pub_sub_control"),
            "native config normalizes to media contract with exact opaque token and outer controls");
    });
    for (int order = 0; order < 4; ++order) {
        const auto id = QStringLiteral("native-incoming-%1").arg(order);
        native.setContext(quint64(order + 1), 7, 123, order != 2);
        auto nativeInvitation = invitation(id);
        if (order == 2) {
            auto invitationData = nativeInvitation.value("data").toObject();
            invitationData["room_id"] = 0; nativeInvitation["data"] = invitationData;
        }
        native.receive({nativeInvitation});
        if (order == 2) {
            native.receive({nativePush(id), nativePush(id)});
            check(nativeCalls.isEmpty() && nativeGrants == order && !native.canAccept() && native.canReject(),
                "matching pre-click JOIN remains private while runtime is unavailable");
            native.setContext(quint64(order + 1), 7, 123, true);
        }
        native.accept(); native.accept();
        check(nativeCalls.size() == 1 && nativeCalls.first().command.operation == VideoLinkOp::Accept,
            "one user acceptance submits Handle once despite repeat clicks");
        if (order == 1) native.receive({nativePush(id), nativePush(id)});
        check(nativeCalls.size() == 1 && nativeGrants == order, "early grant awaits successful Handle acknowledgement");
        nativeCalls.takeFirst().done(order == 0 ? nativeResponse(id) : Result<QJsonObject>{QJsonObject{}});
        if (order == 3) {
            check(nativeCalls.isEmpty() && native.message().contains(QStringLiteral("等待平台")),
                "ack-first incoming call explains that genuine platform grant is still required");
            auto unspecifiedRoomPush = nativePush(id);
            auto unspecifiedRoomData = unspecifiedRoomPush.value("data").toObject();
            unspecifiedRoomData["room_id"] = 0; unspecifiedRoomPush["data"] = unspecifiedRoomData;
            native.receive({unspecifiedRoomPush});
        }
        native.accept();
        check(nativeCalls.size() == 1 && nativeCalls.first().command.operation == VideoLinkOp::Info &&
            nativeCalls.first().command.bizSessionId == id && nativeCalls.first().command.roomId == 123 && nativeGrants == order,
            "every native delivery order requires exact owned roster with no duplicate Handle");
        native.receive({nativePush(id)});
        check(nativeCalls.size() == 1, "duplicate native push does not duplicate an in-flight roster read");
        auto conflictingPush = nativePush(id);
        auto conflictingData = conflictingPush.value("data").toObject();
        auto conflictingConfig = conflictingData.value("config").toObject();
        conflictingConfig["rtc_channel_id"] = "different-channel";
        conflictingConfig["join_token"] = "different-opaque-token";
        conflictingData["config"] = conflictingConfig; conflictingPush["data"] = conflictingData;
        native.receive({conflictingPush});
        check(nativeCalls.size() == 1, "conflicting channel/token cannot exchange candidate during scoped roster read");
        nativeCalls.takeFirst().done(nativeRoster(id));
        check(nativeGrants == order + 1 && native.phase() == VideoLinkSession::Phase::Joining,
            "native Handle response or push admits only after consent acknowledgement and roster");
        native.receive({nativePush(id), nativePush(id)}); native.accept();
        check(nativeCalls.isEmpty() && nativeGrants == order + 1, "late native duplicates cannot republish or accept again");
    }
    native.setContext(10, 7, 123, true); native.invite(8);
    nativeCalls.takeFirst().done(nativeResponse("native-connect"));
    check(nativeCalls.size() == 1 && nativeCalls.first().command.operation == VideoLinkOp::Info,
        "raw native Connect config also follows strict roster admission");
    nativeCalls.takeFirst().done(nativeRoster("native-connect"));
    check(nativeGrants == 5, "raw native outgoing grant reaches media contract");

    native.setContext(11, 7, 123, true);
    native.receive({nativePush("unscoped"), invitation("unscoped")}); native.accept();
    nativeCalls.takeFirst().done(QJsonObject{});
    check(nativeCalls.isEmpty() && nativeGrants == 5, "JOIN before a selected incoming invitation never becomes later consent");
    expireDeadline(native);
    check(nativeCalls.size() == 1 && nativeCalls.first().command.operation == VideoLinkOp::Leave &&
        nativeCalls.first().command.bizSessionId == "unscoped" && native.message().contains(QStringLiteral("未在时限内收到")),
        "accepted missing-grant timeout explains missing platform admission and releases only selected session");
    nativeCalls.takeFirst().done(QJsonObject{});
    native.receive({nativePush("unscoped"), invitation("unscoped")}); native.accept();
    check(nativeCalls.isEmpty() && nativeGrants == 5 && native.phase() == VideoLinkSession::Phase::Ended &&
        native.message().contains(QStringLiteral("未在时限内收到")), "timeout reason persists and late grant cannot revive expired consent");

    // Malformed or foreign native config never falls back to an outer identity.
    for (int invalid = 0; invalid < 16; ++invalid) {
        const auto id = QStringLiteral("native-invalid-%1").arg(invalid);
        native.setContext(quint64(20 + invalid), 7, 123, true); native.receive({invitation(id)}); native.accept();
        auto push = nativePush(id); auto d = push.value("data").toObject(); auto config = d.value("config").toObject();
        switch (invalid) {
        case 0: config["uid"] = 99; break;
        case 1: config["biz_session_id"] = "other-session"; break;
        case 2: config["enable_video"] = 1; break;
        case 3: config["enable_video"] = "true"; break;
        case 4: config.remove("rtc_channel_id"); break;
        case 5: config["join_token"] = ""; break;
        case 6: d["uid"] = 99; break;
        case 7: d["biz_session_id"] = "other-session"; break;
        case 8: d["room_id"] = 999; break;
        case 9: d["room_id"] = "invalid"; break;
        case 10: config["room_id"] = 999; break;
        case 11: config = {}; break;
        case 12: d.remove("biz_extra"); break;
        case 13: d["stream_control"] = QJsonArray{}; break;
        case 14: d["biz_label"] = "another-business"; break;
        case 15: config["enable_video"] = false; break;
        }
        d["config"] = config; push["data"] = d;
        native.receive({push});
        nativeCalls.takeFirst().done(QJsonObject{{"interact_join_message", d}});
        check(nativeCalls.isEmpty() && nativeGrants == 5 && native.phase() == VideoLinkSession::Phase::WaitingJoin,
            "wrong native scope malformed credentials and nonboolean video flags never produce roster/media");
        native.cancel(); nativeCalls.takeFirst().done(QJsonObject{});
    }
    native.setContext(40, 7, 123, true); native.receive({invitation("native-wrong-peer")}); native.accept();
    nativeCalls.takeFirst().done(nativeResponse("native-wrong-peer"));
    auto wrongNativeRoster = std::get<QJsonObject>(nativeRoster("native-wrong-peer"));
    wrongNativeRoster["members"] = QJsonArray{QJsonObject{{"uid", 7}, {"room_id", 123}}, QJsonObject{{"uid", 99}, {"room_id", 456}}};
    nativeCalls.takeFirst().done(wrongNativeRoster);
    check(nativeCalls.isEmpty() && nativeGrants == 5 && native.phase() == VideoLinkSession::Phase::Ended,
        "genuine-shaped grant still cannot admit a different peer or issue unconfirmed Quit");

    native.setContext(41, 7, 123, true); native.receive({invitation("native-timeout-pending")}); native.accept();
    auto lateHandle = nativeCalls.takeFirst(); native.receive({nativePush("native-timeout-pending")});
    expireDeadline(native); lateHandle.done(nativeResponse("native-timeout-pending")); native.accept();
    check(nativeCalls.isEmpty() && nativeGrants == 5 && native.canLeave() && !native.canInvite() &&
        native.message().contains(QStringLiteral("结果未能确认")), "unknown Handle timeout cannot republish retry Accept or infer success from early grant");
    native.leave(); nativeCalls.takeFirst().done(QJsonObject{});
    native.setContext(42, 7, 123, true); native.receive({invitation("native-timeout-roster")}); native.accept();
    nativeCalls.takeFirst().done(nativeResponse("native-timeout-roster")); auto lateRoster = nativeCalls.takeFirst();
    expireDeadline(native); lateRoster.done(nativeRoster("native-timeout-roster"));
    check(nativeGrants == 5 && nativeCalls.size() == 1 && nativeCalls.first().command.operation == VideoLinkOp::Leave &&
        native.message().contains(QStringLiteral("确认指定主播")), "roster timeout revokes candidate before late proof and explains missing peer confirmation");
    nativeCalls.takeFirst().done(QJsonObject{});
    native.setContext(43, 7, 123, true); native.receive({invitation("native-early-rejected"), nativePush("native-early-rejected")});
    native.reject();
    check(nativeCalls.size() == 1 && nativeCalls.first().command.operation == VideoLinkOp::Reject,
        "reject after pre-click candidate sends only the explicit rejection");
    nativeCalls.takeFirst().done(QJsonObject{});
    native.receive({nativePush("native-early-rejected")}); native.accept();
    check(nativeCalls.isEmpty() && nativeGrants == 5, "rejection retires early candidate without reading roster or publishing");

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

    // Native scene dimensions survive calls and absent snapshots. Only a real
    // account/room identity change starts from the constructor defaults.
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
        {"horizontal_width", 1280}, {"horizontal_height", 960}, {"vertical_width", 640}, {"vertical_height", 960}}}}}};
    VideoLinkCaptureFormat sessionFormat;
    QObject::connect(&formatSession, &VideoLinkSession::captureFormatChanged, &formatSession,
                     [&](const QJsonObject &control) { sessionFormat.request(QSize(1920, 1080), control); });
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
    check(formats.last() == updatedControl && sessionFormat.requested() == QSize(1280, 960),
          "active owned session immediately changes requested scene dimensions");
    update["room_id"] = 0;
    const auto beforeUnspecifiedRoom = formats.size();
    formatSession.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_STREAM_CONTROL"}, {"data", update}}});
    check(formats.size() == beforeUnspecifiedRoom + 1 && formats.last() == updatedControl,
          "zero room sentinel preserves owned UID session and admitted stream-control compatibility");
    const int beforeForeignUpdate = formats.size(); update["uid"] = 99;
    formatSession.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_STREAM_CONTROL"}, {"data", update}}});
    check(formats.size() == beforeForeignUpdate, "foreign UID cannot hot-update capture template");
    update["uid"] = 7; update["room_id"] = 999;
    formatSession.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_STREAM_CONTROL"}, {"data", update}}});
    check(formats.size() == beforeForeignUpdate, "foreign explicit room cannot hot-update owned capture template");
    update["room_id"] = 123; update["biz_session_id"] = "stale-session";
    formatSession.receive({QJsonObject{{"cmd", "UNIVERSAL_INTERACT_STREAM_CONTROL"}, {"data", update}}});
    check(formats.size() == beforeForeignUpdate, "stale session cannot hot-update owned capture template");
    formatSession.receive({end("format-first")});
    check(formats.last() == updatedControl && formatSession.contextVersion() == stableContext,
          "ending a call preserves native scene dimensions in the same account and room");
    formatSession.invite(8);
    check(formats.last() == updatedControl, "same-room next outgoing call retains previous scene dimensions");
    formatCalls.takeFirst().done(QJsonObject{{"interact_join_message", join("format-second").value("data")}});
    formatCalls.takeFirst().done(roster("format-second"));
    check(formats.last() == updatedControl && sessionFormat.requested() == QSize(1280, 960) &&
          formatSession.phase() == VideoLinkSession::Phase::Joining,
          "next admitted call with missing JOIN and Info resolution preserves previous dimensions");
    formatSession.receive({end("format-second"), invitation("format-third")});
    check(formats.last() == updatedControl && formatSession.phase() == VideoLinkSession::Phase::Incoming,
          "fresh incoming session preserves dimensions within unchanged account and room");
    formatSession.accept(); formatCalls.takeFirst().done(QJsonObject{});
    formatSession.receive({join("format-third")});
    auto snapshot = roster("format-third"); snapshot["stream_control"] = firstControl;
    formatCalls.takeFirst().done(snapshot);
    check(formats.last() == firstControl && sessionFormat.requested() == QSize(960, 720),
          "strictly approved UniversalInfo snapshot can update native dimensions without JOIN resolution");
    const int beforeContext = formats.size();
    formatSession.setContext(1, 7, 123, false);
    check(formats.size() == beforeContext, "same identity gate revocation preserves scene dimensions");
    formatSession.setContext(2, 7, 999, true);
    check(formats.size() == beforeContext + 1 && formats.last().isEmpty(),
          "account or room change invalidates session context independently of per-call lifetime");

    VideoLinkCaptureFormat capturePolicy;
    check(capturePolicy.requested() == QSize(1000, 800) &&
          VideoLinkCaptureFormat::initialSize({}) == QSize(1000, 800) &&
          VideoLinkCaptureFormat::initialSize(QSize(1920, 1080)) == QSize(1000, 800) &&
          VideoLinkCaptureFormat::initialSize(QSize(720, 1280)) == QSize(720, 1152) &&
          VideoLinkCaptureFormat::initialSize(QSize(1080, 1080)) == QSize(720, 1152),
          "native constructor primes horizontal vertical and square defaults before preview exists");
    capturePolicy.request(QSize(1080, 1080), {});
    check(capturePolicy.requested() == QSize(720, 1152), "cold square selects native vertical scene dimensions");
    capturePolicy.request(QSize(720, 1280), {});
    check(capturePolicy.requested() == QSize(720, 1152), "cold portrait selects native vertical scene dimensions");
    capturePolicy.request(QSize(1920, 1080), firstControl);
    check(capturePolicy.requested() == QSize(960, 720) && capturePolicy.transportSize() == QSize(960, 720),
          "complete native quartet updates exact crop and helper dimensions");
    capturePolicy.request(QSize(1920, 1080), updatedControl);
    check(capturePolicy.requested() == QSize(1280, 960), "live platform update changes dimensions without a next-call freeze");
    capturePolicy.request(QSize(1920, 1080), {});
    check(capturePolicy.requested() == QSize(1280, 960), "absent RTC resolution preserves latest horizontal pair");
    capturePolicy.request(QSize(1080, 1080), {});
    check(capturePolicy.requested() == QSize(640, 960), "rotation and square select stored vertical pair without another update");
    for (const auto &field : {"horizontal_width", "horizontal_height", "vertical_width", "vertical_height"}) {
        for (const auto &invalid : {QJsonValue(), QJsonValue(0), QJsonValue(-1), QJsonValue(640.5), QJsonValue("640")}) {
            auto resolution = firstControl.value("pub_sub_control").toObject().value("rtc_resolution").toObject();
            resolution[field] = invalid;
            const QJsonObject invalidControl{{"pub_sub_control", QJsonObject{{"rtc_resolution", resolution}}}};
            capturePolicy.request(QSize(1920, 1080), invalidControl);
            check(capturePolicy.requested() == QSize(1280, 960), "invalid or partial native quartet leaves horizontal pair unchanged");
            capturePolicy.request(QSize(720, 1280), {});
            check(capturePolicy.requested() == QSize(640, 960), "invalid or partial native quartet leaves vertical pair unchanged atomically");
        }
    }
    capturePolicy.request(QSize(1920, 1080), QJsonObject{{"unrelated_control", QJsonObject{{"width", 320}}}});
    check(capturePolicy.requested() == QSize(1280, 960), "unrelated controls preserve native dimensions");
    capturePolicy.request(QSize(1920, 1080), QJsonObject{{"pub_sub_control", QJsonObject{{"rtc_resolution", QJsonObject{
        {"horizontal_width", 1920}, {"horizontal_height", 1080}}}}}});
    check(capturePolicy.requested() == QSize(1280, 960), "horizontal-only resolution cannot replace either native pair");
    const QJsonObject unaligned{{"pub_sub_control", QJsonObject{{"rtc_resolution", QJsonObject{
        {"horizontal_width", 642}, {"horizontal_height", 721}, {"vertical_width", 721}, {"vertical_height", 1153}}}}}};
    capturePolicy.request(QSize(1920, 1080), unaligned);
    check(capturePolicy.requested() == QSize(642, 721) && capturePolicy.transportSize() == QSize(640, 720),
          "positive unaligned native dimensions retain exact crop ratio with a separate safe frame envelope");
    const QJsonObject oversized{{"pub_sub_control", QJsonObject{{"rtc_resolution", QJsonObject{
        {"horizontal_width", 7680}, {"horizontal_height", 4320}, {"vertical_width", 4320}, {"vertical_height", 7680}}}}}};
    capturePolicy.request(QSize(1920, 1080), oversized);
    check(capturePolicy.requested() == QSize(7680, 4320) && capturePolicy.transportSize() == QSize(1920, 1080),
          "large positive native dimensions retain exact crop ratio and scale into helper limits");
    capturePolicy = VideoLinkCaptureFormat{};
    capturePolicy.request(QSize(720, 1280), {});
    check(capturePolicy.requested() == QSize(720, 1152), "identity reset restores both native constructor pairs");

    QList<Call> reentryCalls;
    VideoLinkSession reentry([&](const VideoLinkCommand &command, Callback<QJsonObject> done) {
        reentryCalls.append({command, std::move(done)});
    });
    int reentryGrants = 0, reentryFormats = 0;
    QObject::connect(&reentry, &VideoLinkSession::joinGranted, &reentry, [&](const QJsonObject &) { ++reentryGrants; });
    QObject::connect(&reentry, &VideoLinkSession::captureFormatChanged, &reentry, [&](const QJsonObject &control) {
        if (control.isEmpty()) return;
        ++reentryFormats;
        reentry.setContext(2, 7, 999, true);
    });
    reentry.setContext(1, 7, 123, true); reentry.invite(8);
    reentryCalls.takeFirst().done(QJsonObject{{"interact_join_message", firstGrant}});
    auto reentrySnapshot = roster("format-first"); reentrySnapshot["stream_control"] = updatedControl;
    reentryCalls.takeFirst().done(reentrySnapshot);
    check(reentryFormats == 1 && reentryGrants == 0 && reentry.phase() == VideoLinkSession::Phase::Idle,
          "format callback changing identity cannot apply stale snapshot or admit old grant");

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
