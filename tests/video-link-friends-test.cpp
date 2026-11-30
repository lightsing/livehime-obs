#include "video-link-friends.hpp"
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrlQuery>
#include <cstdio>
#include <cstdlib>
using namespace livehime;
namespace {
void check(bool ok, const char *why) { if (!ok) { std::fprintf(stderr,"FAIL: %s\n",why); std::exit(1); } }
QJsonObject user(qint64 id, QString reason = {}) { return {{"uid",QString::number(id)},{"uname",QStringLiteral("好友%1").arg(id)},{"reason",reason},{"can_status",999}}; }
QJsonObject page(QJsonArray users, bool end = true, QString cursor = {}) { return {{"users",users},{"end",end},{"session_id",cursor},{"total",users.size()}}; }
struct Read { QString cursor; Callback<QJsonObject> done; };
}
int main(int argc, char **argv)
{
    QCoreApplication app(argc,argv); QList<Read> reads;
    VideoLinkFriends friends([&](const QString &cursor, Callback<QJsonObject> done) { reads.append({cursor,std::move(done)}); });
    friends.refresh(); friends.more(); check(reads.isEmpty(),"unavailable context never reads friend list");
    friends.setContext(1,7,123,true); check(reads.isEmpty(),"valid account and room do not automatically fetch");
    friends.refresh(); friends.refresh(); friends.more();
    check(reads.size()==1 && reads.first().cursor.isEmpty() && friends.pending(),"one explicit initial read with the configured empty cursor");
    reads.takeFirst().done(page({user(7),user(8),user(9,QStringLiteral("主播未开播"))},false,"next-a"));
    check(friends.entries().size()==2 && friends.canSelect(8) && !friends.canSelect(9) && friends.hasMore(),
          "own UID omitted, unknown status not guessed, explicit server unavailable reason disables selection");
    friends.more(); check(reads.size()==1 && reads.first().cursor=="next-a","explicit next page uses native session_id cursor");
    reads.takeFirst().done(page({user(8,QStringLiteral("主播暂不可连线")),user(10)},true,"done"));
    check(friends.entries().size()==3 && !friends.canSelect(8) && friends.canSelect(10) && !friends.hasMore(),
          "later page updates duplicates and native end stops pagination");
    friends.more(); check(reads.isEmpty(),"end never triggers speculative request");
    friends.refresh(); check(friends.entries().isEmpty() && !friends.canSelect(10),"refresh clears previous list before request");
    reads.takeFirst().done(page({})); check(friends.entries().isEmpty() && friends.message().contains(QStringLiteral("暂无")),"empty success is represented honestly");
    friends.refresh(); reads.takeFirst().done(ApiError{ApiError::Kind::Network,"not exposed"});
    check(!friends.pending() && friends.entries().isEmpty() && friends.message().contains(QStringLiteral("失败")),"failed request has retry state and no stale list");
    friends.refresh(); auto oldRoom = reads.takeFirst(); friends.setContext(1,7,124,true); oldRoom.done(page({user(11)}));
    check(friends.entries().isEmpty() && !friends.fresh(),"old-room response cannot populate current friend list");
    friends.refresh(); auto oldAccount = reads.takeFirst(); friends.setContext(2,12,124,true); oldAccount.done(page({user(11)}));
    check(friends.entries().isEmpty(),"old-account response is ignored");
    friends.refresh(); auto revoked = reads.takeFirst(); friends.setContext(2,12,124,false); revoked.done(page({user(11)}));
    check(friends.entries().isEmpty() && !friends.allowed(),"revoked unlock/account/room permission discards pending response");
    friends.setContext(2,12,124,true); friends.refresh();
    QJsonArray many; for(int i=100;i<701;++i) many.append(user(i));
    reads.takeFirst().done(page(many,false,"large-next"));
    check(friends.entries().size()==601 && friends.hasMore(),"native cursor continues beyond 500 total entries");
    friends.more(); reads.takeFirst().done(page({user(800)},false,"large-next"));
    check(friends.entries().size()==602 && friends.canSelect(800) && friends.hasMore(),
          "stable server paging session is accepted when it adds users");
    friends.more(); reads.takeFirst().done(page({user(800)},false,"large-next"));
    check(!friends.pending() && !friends.hasMore() && friends.message().contains(QStringLiteral("未返回新好友")),
          "unchanged page stops further reads and preserves the useful list");
    friends.refresh(); reads.takeFirst().done(QJsonObject{{"users","invalid"},{"end",true}});
    check(friends.entries().isEmpty() && !friends.fresh(),"malformed response never presents selectable stale users");
    // Synthetic raw HTTP JSON shaped from the 8.15 native field parser, not a
    // claimed live capture. Exercise the same envelope -> model boundary as send().
    friends.refresh();
    reads.takeFirst().done(protocol::envelope(R"({"code":0,"message":"0","ttl":1,"data":{"total":4,"end":false,"session_id":"opaque-session","users":[{"uid":12,"uname":"Self"},{"uid":"42","room_id":100,"uname":"Anchor","can_status":999,"face":"https://i0.hdslb.com/example.jpg","area_name":"Gaming"},null,{"uid":"bad","uname":"Invalid"},{"uid":43,"uname":"Offline","reason":"主播未开播","can_status":0}]}})"));
    check(friends.entries().size()==2 && friends.canSelect(42) && !friends.canSelect(43) && friends.hasMore() &&
          friends.message().contains(QStringLiteral("跳过 2")), "raw native-shaped response tolerates invalid rows without guessing can_status");
    friends.more();
    check(reads.first().cursor=="opaque-session", "raw server session reaches the next explicit request unchanged");
    reads.takeFirst().done(protocol::envelope(R"({"code":0,"message":"0","data":{"users":[{"uid":44,"uname":"Next"}],"end":false}})"));
    check(friends.entries().size()==3 && friends.canSelect(44) && !friends.hasMore() &&
          friends.message().contains(QStringLiteral("分页信息无效")), "incomplete continuation preserves valid rows and exposes truncated pagination");
    friends.refresh(); reads.takeFirst().done(protocol::envelope(R"({"code":0,"data":{"users":[{"uid":45,"uname":"Terminal"}]}})"));
    check(friends.canSelect(45) && !friends.hasMore() && friends.message().contains(QStringLiteral("未提供分页状态")),
          "missing end and session match native terminal defaults without implying complete coverage");
    friends.refresh(); reads.takeFirst().done(protocol::envelope(R"({"code":0,"data":{"total":0,"users":null,"end":true,"session_id":null}})"));
    check(friends.fresh() && friends.entries().isEmpty() && !friends.hasMore() && friends.message().contains(QStringLiteral("暂无")),
          "native terminal empty response does not require an array or token");
    friends.refresh(); reads.takeFirst().done(protocol::envelope(R"({"code":0,"data":{}})"));
    check(friends.fresh() && friends.entries().isEmpty() && !friends.hasMore(), "native missing fields retain empty terminal defaults");
    friends.refresh(); reads.takeFirst().done(protocol::envelope(R"({"code":-101,"message":"https://example.test/?token=do-not-show","data":null})"));
    check(friends.message().contains(QStringLiteral("重新登录")) && friends.message().contains("-101") &&
          !friends.message().contains("do-not-show") && !friends.message().contains("https"), "auth error is actionable with numeric code and without server secrets");
    friends.refresh(); auto httpError = ApiError{ApiError::Kind::Http, "Cookie: do-not-show"}; httpError.httpStatus=412;
    reads.takeFirst().done(httpError);
    check(friends.message().contains("HTTP 412") && !friends.message().contains("do-not-show"), "HTTP rejection retains safe status and actionable advice");
    friends.refresh(); reads.takeFirst().done(protocol::envelope("not JSON"));
    check(!friends.fresh() && friends.message().contains(QStringLiteral("格式无效")), "raw malformed JSON reaches an actionable response-format error");
    friends.refresh(); reads.takeFirst().done(page({user(46,QStringLiteral("主播未开播"))}));
    check(friends.entries().size()==1 && !friends.canSelect(46) && friends.message().contains(QStringLiteral("当前均不可选")),
          "disabled records remain visible and distinct from an empty friend list");
    const auto request = protocol::videoLinkFriends("cursor +/", "test-csrf",1700000000);
    const QUrlQuery query(request.url);
    check(request.method=="GET" && !request.changesState && request.body.isEmpty() &&
          request.url.path()=="/xlive/app-blink/v1/universalInteract/FriendList" &&
          query.queryItemValue("session_id", QUrl::FullyDecoded)=="cursor +/" && !query.hasQueryItem("page") && !query.hasQueryItem("room_id"),
          "normal native FriendList request is read-only and uses cursor without invented pagination fields");
    check(query.hasQueryItem("sign") && query.queryItemValue("csrf")=="test-csrf" && !request.signedBytes.contains("csrf"),
          "friend read reuses existing authenticated request signing and CSRF ordering");
    const auto initial = protocol::videoLinkFriends({}, "test-csrf", 1700000000);
    const QUrlQuery initialQuery(initial.url);
    check(initial.method=="GET" && initial.body.isEmpty() && initialQuery.hasQueryItem("session_id") &&
          initialQuery.queryItemValue("session_id").isEmpty(),
          "initial read serializes the provided empty session_id without inventing a generated cursor");
    check(protocol::videoLinkFriends(QString(513,'x'),"csrf",0).url.isEmpty() &&
          protocol::videoLinkFriends("bad\n", "csrf",0).url.isEmpty(),"invalid cursor is rejected before sending");
    std::puts("PASS: explicit FriendList GET, raw native-shaped JSON, optional metadata, row recovery, stable session paging, safe errors, account/room invalidation");
}
