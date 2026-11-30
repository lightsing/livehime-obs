#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QNetworkCookie>
#include <QString>
#include <QUrl>
#include <functional>
#include <map>
#include <variant>

namespace livehime {

struct ApiError {
    enum class Kind { Network, Timeout, Http, Api, InvalidResponse, InvalidInput,
                      Authentication, Verification, UnsupportedProtocol, Redirect };
    Kind kind = Kind::Api;
    QString message;
    int code = 0;
    int httpStatus = 0;
    QUrl verificationUrl;
    // A state-changing request may have committed when its response was lost.
    bool outcomeUnknown = false;
    int networkCode = 0; // QNetworkReply enum only; never a raw errorString/URL.
};
template<class T> using Result = std::variant<T, ApiError>;
template<class T> using Callback = std::function<void(Result<T>)>;
using Done = std::monostate;

struct UserInfo { qint64 uid = 0; QString name; };
enum class UserModeration { Block, Mute, AppointAdmin };
enum class ClassicPkOp { Precheck, Join, Cancel, Info, Exit, ReadContinuous, SetContinuous };
// 8.15 native universalInteract, deliberately separate from legacy VideoConnection/*.
enum class VideoLinkOp { Invite, Accept, Reject, Cancel, Leave, Info };
struct VideoLinkCommand {
    VideoLinkOp operation = VideoLinkOp::Invite;
    qint64 uid = 0, roomId = 0, peerUid = 0;
    QString bizSessionId;
    int source = 0;
};
struct AreaInfo { int id = 0; int parentId = 0; QString name; QString parentName; };
struct RoomInfo {
    qint64 roomId = 0;
    int areaId = 0;
    int parentAreaId = 0;
    QString title;
    QUrl coverUrl;
    int liveStatus = -1; // Unknown is never treated as an offline room.
    bool canLive = true;
    QString blockMessage;
    int titleStatus = -99;
    int coverStatus = -99;
    QString areaName;
    QString parentAreaName;
    QJsonObject rankInfo;
};
struct LiveSession { qint64 roomId = 0; QString server; QString key; };

namespace protocol {
inline constexpr char ClientVersion[] = "8.15.0.11311";
inline constexpr int ClientBuild = 11311;

// Byte ordering is unsigned and takes place BEFORE percent encoding.
struct ByteLess { bool operator()(const QByteArray &, const QByteArray &) const; };
using Params = std::map<QByteArray, QByteArray, ByteLess>;
struct Request {
    QByteArray method = "GET";
    QUrl url;
    QByteArray body;
    QByteArray signedBytes;
    QByteArray clientTraceId = {};
    bool changesState = false;
};
QByteArray escape(const QByteArray &bytes);
QByteArray serialize(const Params &params);
QByteArray signature(const Params &unsignedParams);
Params common(qint64 timestampSeconds);
Request nav(qint64 timestampSeconds);
Request title(const QString &title, const QByteArray &csrf, qint64 timestampSeconds);
Request start(qint64 roomId, int areaId, const QByteArray &csrf, const QDateTime &startedAt);
Request stop(qint64 roomId, const QByteArray &csrf, qint64 timestampSeconds);
Request room(qint64 uid, qint64 timestampSeconds);
Request preLive(qint64 timestampSeconds);
Request classicPk(ClassicPkOp operation, qint64 uid, qint64 roomId, qint64 pkId, bool continuous,
                  const QByteArray &csrf, qint64 timestampSeconds);
Request videoLink(const VideoLinkCommand &, const QByteArray &csrf, qint64 timestampSeconds);
Request videoLinkFriends(const QString &cursor, const QByteArray &csrf, qint64 timestampSeconds);
Request danmuInfo(qint64 roomId, qint64 timestampSeconds);
bool validDanmakuText(const QString &text);
Request sendDanmaku(qint64 roomId, const QString &text, const QByteArray &csrf, const QDateTime &sentAt);
Request moderateUser(UserModeration action, qint64 anchorId, qint64 roomId, qint64 targetUid,
                     const QString &message, const QByteArray &csrf, qint64 timestampSeconds, int durationHours = 2);
inline bool validMuteDuration(int hours) { return hours == 2 || hours == 4 || hours == 24; }
Request contributionRank(qint64 uid, qint64 roomId, const QString &type, const QString &sort, qint64 timestampSeconds);
Request guardRank(qint64 uid, qint64 roomId, int typ, int page, qint64 timestampSeconds);
Request cover(const QUrl &location, const QByteArray &csrf, const QByteArray &visitId);
QByteArray userAgent();

bool isBilibiliHost(const QString &host);
bool isApiUrl(const QUrl &url);
QUrl coverUrl(const QString &value);
bool isCoverUrl(const QUrl &url);
bool isCoverContentType(const QString &contentType);
bool cookieAllowed(const QNetworkCookie &cookie);
bool cookieMatches(const QNetworkCookie &cookie, const QUrl &url);
QUrl safeUserUrl(const QString &value);
ApiError transportFailure(int networkCode, int httpStatus, bool timedOut, bool tlsAvailable,
                          bool mutation);
Result<QJsonObject> envelope(const QByteArray &json, bool requireMessage = false, bool classicInfo = false);
Result<UserInfo> parseUser(const QJsonObject &data);
Result<QList<AreaInfo>> parseAreas(const QByteArray &json);
Result<RoomInfo> parseRoom(const QJsonObject &data);
Result<RoomInfo> mergePreLive(RoomInfo room, const QJsonObject &data);
Result<RoomInfo> preLiveFailure(RoomInfo room, const ApiError &error);
Result<LiveSession> parseStart(qint64 roomId, const QJsonObject &data);
} // namespace protocol
} // namespace livehime
