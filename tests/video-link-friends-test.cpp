#include "video-link-friends.hpp"
#include <QCoreApplication>
#include <QJsonArray>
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
    check(reads.size()==1 && reads.first().cursor.isEmpty() && friends.pending(),"one explicit initial read with empty native cursor");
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
    check(!friends.pending() && friends.message().contains(QStringLiteral("失败")),"non-progressing cursor cannot loop");
    friends.refresh(); reads.takeFirst().done(QJsonObject{{"users","invalid"},{"end",true}});
    check(friends.entries().isEmpty() && !friends.fresh(),"malformed response never presents selectable stale users");
    const auto request = protocol::videoLinkFriends("cursor +/", "test-csrf",1700000000);
    const QUrlQuery query(request.url);
    check(request.method=="GET" && !request.changesState && request.body.isEmpty() &&
          request.url.path()=="/xlive/app-blink/v1/universalInteract/FriendList" &&
          query.queryItemValue("session_id", QUrl::FullyDecoded)=="cursor +/" && !query.hasQueryItem("page") && !query.hasQueryItem("room_id"),
          "normal native FriendList request is read-only and uses cursor without invented pagination fields");
    check(query.hasQueryItem("sign") && query.queryItemValue("csrf")=="test-csrf" && !request.signedBytes.contains("csrf"),
          "friend read reuses existing authenticated request signing and CSRF ordering");
    check(protocol::videoLinkFriends(QString(513,'x'),"csrf",0).url.isEmpty() &&
          protocol::videoLinkFriends("bad\n", "csrf",0).url.isEmpty(),"invalid cursor is rejected before sending");
    std::puts("PASS: explicit FriendList reads, account/room invalidation, native cursor, reason-only selection, empty/error/malformed responses");
}
