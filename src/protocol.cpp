#include "protocol.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMetaEnum>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSet>
#include <QStringList>
#include <QSysInfo>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace livehime::protocol {
namespace {
constexpr auto LiveApi = "https://api.live.bilibili.com";
constexpr auto TitlePath = "/xlive/app-blink/v1/preLive/UpdatePreLiveInfo";
ApiError invalid(const QString &message) { return {ApiError::Kind::InvalidResponse, message}; }
Params signedParams(Params p)
{
    const auto digest = signature(p);
    p.emplace("sign", digest);
    return p;
}
void addCsrf(Params &p, const QByteArray &csrf)
{
    p["csrf"] = csrf;
    p["csrf_token"] = csrf;
}
QUrl withQuery(const QString &path, const Params &p)
{
    // The serializer already performed escaping. Do not encode it a second time.
    return QUrl::fromEncoded(path.toUtf8() + '?' + serialize(p), QUrl::StrictMode);
}
qint64 integer(const QJsonValue &value, qint64 fallback = 0)
{
    if (value.isString()) {
        bool ok = false;
        const auto result = value.toString().toLongLong(&ok);
        return ok ? result : fallback;
    }
    if (!value.isDouble()) return fallback;
    const double d = value.toDouble();
    // JSON double integers above 2^53 cannot identify a room/account safely.
    return std::isfinite(d) && std::floor(d) == d && std::abs(d) <= 9007199254740991.0
               ? static_cast<qint64>(d) : fallback;
}
bool truth(const QJsonValue &value) { return value.isBool() ? value.toBool() : integer(value) != 0; }
QString displayText(const QJsonValue &value, const QString &fallback)
{
    QString text = value.toString().left(300);
    text.remove(QRegularExpression(QStringLiteral("[\\x00-\\x1f\\x7f]")));
    // Arbitrary server messages can contain credential-bearing URLs. The validated
    // user-action URL travels separately and is never formatted into an error log.
    text.replace(QRegularExpression(QStringLiteral("https?://\\S+")), QStringLiteral("[链接]"));
    return text.isEmpty() ? fallback : text;
}
bool unsafeBytes(const QByteArray &value)
{
    return std::any_of(value.begin(), value.end(), [](char c) {
        const auto b = static_cast<unsigned char>(c);
        return b < 0x20 || b == 0x7f;
    });
}
Result<LiveSession> rtmp(qint64 roomId, const QJsonObject &item)
{
    const QString address = item.value(QStringLiteral("addr")).toString();
    const QString key = item.value(QStringLiteral("code")).toString();
    const QUrl url(address, QUrl::StrictMode);
    if (address.isEmpty() || key.isEmpty() || unsafeBytes(address.toUtf8()) ||
        unsafeBytes(key.toUtf8()) || !url.isValid() || url.host().isEmpty() ||
        !url.userInfo().isEmpty() || url.hasFragment() || url.hasQuery() ||
        (url.scheme() != QStringLiteral("rtmp") && url.scheme() != QStringLiteral("rtmps"))) {
        return invalid(QStringLiteral("开播响应没有完整、有效的普通 RTMP 地址和流密钥。"));
    }
    return LiveSession{roomId, address, key};
}
} // namespace

bool ByteLess::operator()(const QByteArray &a, const QByteArray &b) const
{
    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
        return static_cast<unsigned char>(x) < static_cast<unsigned char>(y);
    });
}
QByteArray escape(const QByteArray &bytes)
{
    constexpr char Hex[] = "0123456789ABCDEF";
    constexpr auto Safe = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!'()*-._~";
    const QByteArray safe(Safe);
    QByteArray result;
    result.reserve(bytes.size() * 3);
    for (const char c : bytes) {
        const auto b = static_cast<unsigned char>(c);
        if (safe.contains(c)) result += c;
        else { result += '%'; result += Hex[b >> 4]; result += Hex[b & 15]; }
    }
    return result;
}
QByteArray serialize(const Params &params)
{
    QByteArray result;
    bool first = true;
    for (const auto &[key, value] : params) {
        if (!first) result += '&';
        first = false;
        if (!key.isEmpty()) result += escape(key) + '=';
        result += escape(value);
    }
    return result;
}
QByteArray signature(const Params &params)
{
    if (params.contains("sign")) throw std::invalid_argument("signature requires unsigned parameters");
    return QCryptographicHash::hash(serialize(params) + "af125a0d5279fd576c1b4418a3e8276d",
                                    QCryptographicHash::Md5).toHex();
}
Params common(qint64 timestampSeconds)
{
    return {{"access_key", ""}, {"appkey", "aae92bc66f3edfab"}, {"build", QByteArray::number(ClientBuild)},
            {"platform", "pc_link"}, {"ts", QByteArray::number(timestampSeconds)},
            {"version", ClientVersion}};
}
Request nav(qint64 timestampSeconds)
{
    // AccountRequestCommonParams (0x2021b00) differs from live-room common().
    const Params p{{"appkey", "aae92bc66f3edfab"}, {"platform", "pc_link"},
                   {"ts", QByteArray::number(timestampSeconds)}};
    return {"GET", withQuery(QStringLiteral("https://api.bilibili.com/x/web-interface/nav"), signedParams(p)),
            {}, serialize(p)};
}
Request title(const QString &value, const QByteArray &csrf, qint64 now)
{
    const auto unsignedParams = common(now);
    auto body = signedParams(unsignedParams);
    auto url = withQuery(QString::fromLatin1(LiveApi) + QString::fromLatin1(TitlePath), body);
    body["mobi_app"] = "pc_link";
    if (!value.isEmpty()) body["title"] = value.toUtf8();
    addCsrf(body, csrf);
    return {"POST", url, serialize(body), serialize(unsignedParams)};
}
Request start(qint64 roomId, int areaId, const QByteArray &csrf, const QDateTime &startedAt)
{
    auto p = common(startedAt.toSecsSinceEpoch());
    p["room_id"] = QByteArray::number(roomId);
    p["area_v2"] = QByteArray::number(areaId);
    p["type"] = "2";
    addCsrf(p, csrf);
    const QByteArray traceId = "PC_LINK:" + QUuid::createUuid().toByteArray(QUuid::WithoutBraces) +
                               ':' + QByteArray::number(startedAt.toMSecsSinceEpoch());
    return {"POST", QUrl(QString::fromLatin1(LiveApi) + "/room/v1/Room/startLive"),
            serialize(signedParams(p)), serialize(p), traceId};
}
Request stop(qint64 roomId, const QByteArray &csrf, qint64 now)
{
    auto p = common(now);
    p["room_id"] = QByteArray::number(roomId);
    auto body = signedParams(p);
    addCsrf(body, csrf);
    return {"POST", QUrl(QString::fromLatin1(LiveApi) + "/room/v1/Room/stopLive"),
            serialize(body), serialize(p)};
}
Request room(qint64 uid, qint64 now)
{
    auto p = common(now);
    p["uId"] = QByteArray::number(uid);
    return {"GET", withQuery(QString::fromLatin1(LiveApi) + "/xlive/app-blink/v1/room/GetInfo",
                              signedParams(p)), {}, serialize(p)};
}
Request preLive(qint64 now)
{
    const auto p = common(now);
    auto query = signedParams(p);
    query["mobi_app"] = "pc_link";
    for (auto field : {"cover", "area", "title", "schedule", "coverVertical"}) query[field] = "true";
    query["liveDirectionType"] = "0";
    return {"GET", withQuery(QString::fromLatin1(LiveApi) + "/xlive/app-blink/v1/preLive/PreLive", query),
            {}, serialize(p)};
}
Request classicPk(ClassicPkOp op, qint64 uid, qint64 roomId, qint64 pkId, bool continuous,
                  const QByteArray &csrf, qint64 now)
{
    if (uid <= 0 || roomId <= 0 || pkId < 0) return {};
    auto p = common(now);
    QString path;
    bool sign = true;
    bool changesState = false;
    switch (op) {
    case ClassicPkOp::Precheck:
        path = QStringLiteral("v1/battle/pkPreCheck");
        p["room_id"] = QByteArray::number(roomId);
        p["pk_version"] = "1";
        p["mobi_app"] = "pc_link";
        p["uid"] = QByteArray::number(uid);
        break;
    case ClassicPkOp::Join:
    case ClassicPkOp::Cancel:
        path = op == ClassicPkOp::Join ? QStringLiteral("v1/battle/join") : QStringLiteral("v1/battle/cancel");
        p["room_id"] = QByteArray::number(roomId);
        p["battle_type"] = "1";
        if (op == ClassicPkOp::Cancel) {
            p["sub_type"] = "0";
            p["need_warn"] = "0";
        }
        changesState = true;
        break;
    case ClassicPkOp::Info:
        path = QStringLiteral("v1/battle/getInfoById");
        p["room_id"] = QByteArray::number(roomId);
        p["pk_id"] = QByteArray::number(pkId);
        p["is_anchor"] = "1";
        break;
    case ClassicPkOp::Exit:
        if (csrf.isEmpty() || !pkId) return {};
        path = QStringLiteral("v2/pk/exit");
        p["stop_pk"] = "1";
        break;
    case ClassicPkOp::ReadContinuous:
        path = QStringLiteral("v1/battle/autoMatchSwitchStatus");
        sign = false;
        break;
    case ClassicPkOp::SetContinuous:
        path = QStringLiteral("v1/battle/updateAutoMatchSwitch");
        p["ruid"] = QByteArray::number(uid);
        p["pk_version"] = "1";
        p["status"] = continuous ? "1" : "0";
        changesState = true;
        sign = false;
        break;
    }
    const auto url = QString::fromLatin1(LiveApi) + QStringLiteral("/xlive/general-interface/") + path;
    auto params = sign ? signedParams(p) : p;
    if (op == ClassicPkOp::Exit) {
        addCsrf(params, csrf);
        return {"POST", QUrl(url), serialize(params), serialize(p), {}, true};
    }
    return {"GET", withQuery(url, params), {}, sign ? serialize(p) : QByteArray{}, {}, changesState};
}
Request videoLink(const VideoLinkCommand &command, const QByteArray &csrf, qint64 now)
{
    switch (command.operation) {
    case VideoLinkOp::Invite: case VideoLinkOp::Accept: case VideoLinkOp::Reject: case VideoLinkOp::Cancel: case VideoLinkOp::Leave: case VideoLinkOp::Info: break;
    default: return {};
    }
    if (command.uid <= 0 || command.roomId <= 0 || csrf.isEmpty() || command.source < 0 ||
        command.bizSessionId.toUtf8().size() > 512 || unsafeBytes(command.bizSessionId.toUtf8())) return {};
    auto p = common(now);
    QString path;
    if (command.operation == VideoLinkOp::Invite) {
        if (command.peerUid <= 0 || command.peerUid == command.uid) return {};
        path = QStringLiteral("/xlive/app-blink/v2/universalInteract/Connect");
        p["peer_uid"] = QByteArray::number(command.peerUid);
        p["business_label"] = "universal_multi_conn";
        p["cancel_current"] = "0";
        // Native default source (no recommendation/friend/history attribution).
        p["invited_type"] = "";
        p["invited_type_label"] = "";
    } else if (command.operation == VideoLinkOp::Info) {
        if (command.bizSessionId.isEmpty()) return {};
        path = QStringLiteral("/xlive/app-blink/v2/universalInteract/UniversalInfo");
        p["biz_session_id"] = command.bizSessionId.toUtf8();
        p["room_id"] = QByteArray::number(command.roomId);
    } else if (command.operation == VideoLinkOp::Leave) {
        if (command.bizSessionId.isEmpty()) return {};
        path = QStringLiteral("/xlive/app-blink/v1/universalInteract/Quit");
        p["biz_session_id"] = command.bizSessionId.toUtf8();
    } else {
        if (command.peerUid <= 0 || command.peerUid == command.uid ||
            (command.operation != VideoLinkOp::Cancel && command.bizSessionId.isEmpty())) return {};
        path = QStringLiteral("/xlive/app-blink/v1/universalInteract/Handle");
        p["peer_uid"] = QByteArray::number(command.peerUid);
        p["biz_session_id"] = command.bizSessionId.toUtf8();
        p["action"] = command.operation == VideoLinkOp::Accept ? "1" :
                        command.operation == VideoLinkOp::Reject ? "2" : "3";
        p["action_type"] = command.operation == VideoLinkOp::Cancel ? "0" : "1";
        p["source"] = QByteArray::number(command.source);
    }
    // secret.dll RVAs 3fb1a0/3e48b0/3e6c10: sign, then CSRF, POST.
    auto params = signedParams(p);
    addCsrf(params, csrf);
    if (command.operation == VideoLinkOp::Info)
        return {"GET", withQuery(QString::fromLatin1(LiveApi) + path, params), {}, serialize(p)};
    return {"POST", QUrl(QString::fromLatin1(LiveApi) + path), serialize(params), serialize(p), {}, true};
}
Request videoLinkFriends(const QString &cursor, const QByteArray &csrf, qint64 now)
{
    if (csrf.isEmpty() || cursor.toUtf8().size() > 512 || unsafeBytes(cursor.toUtf8())) return {};
    // 8.15 secret 0x3eadb0: common parameters, session_id cursor, existing
    // signature routine, CSRF, then the normal authenticated read-only GET.
    // Transport: 3eb00f method=0 -> 3e9db0/413660 -> +98 in 413930 ->
    // 41439f/5a6040 -> 5a634f table 113df18[0] -> literal GET at 5a6376.
    auto p = common(now);
    p["session_id"] = cursor.toUtf8();
    auto params = signedParams(p);
    addCsrf(params, csrf);
    return {"GET", withQuery(QString::fromLatin1(LiveApi) +
        "/xlive/app-blink/v1/universalInteract/FriendList", params), {}, serialize(p)};
}
Request danmuInfo(qint64 roomId, qint64 now)
{
    auto p = common(now);
    p.erase("build"); // DanmuCommonRequestParams differs from room common.
    p["room_id"] = QByteArray::number(roomId);
    p["user_type"] = "0";
    p["is_anchor"] = "true";
    return {"GET", withQuery(QString::fromLatin1(LiveApi) + "/xlive/app-room/v1/index/getDanmuInfo", signedParams(p)), {}, serialize(p)};
}
bool validDanmakuText(const QString &text)
{
    return !text.trimmed().isEmpty() && text.isValidUtf16() &&
           std::none_of(text.cbegin(), text.cend(), [](QChar c) {
               return c.category() == QChar::Other_Control || c == QChar::LineSeparator ||
                      c == QChar::ParagraphSeparator;
           });
}
Request sendDanmaku(qint64 roomId, const QString &text, const QByteArray &csrf, const QDateTime &sentAt)
{
    auto p = common(sentAt.toSecsSinceEpoch());
    p.erase("build"); // Danmaku HTTP wrappers use their own common parameter set.
    p["cid"] = QByteArray::number(roomId);
    p["msg"] = text.toUtf8();
    p["rnd"] = QByteArray::number(sentAt.toMSecsSinceEpoch());
    p["fontsize"] = "25";
    p["color"] = "1";
    p["mode"] = "1";
    auto body = signedParams(p);
    addCsrf(body, csrf);
    return {"POST", QUrl(QString::fromLatin1(LiveApi) + "/xlive/app-room/v1/dM/sendmsg"),
            serialize(body), serialize(p)};
}
Request moderateUser(UserModeration action, qint64 anchorId, qint64 roomId, qint64 targetUid,
                     const QString &message, const QByteArray &csrf, qint64 now, int durationHours)
{
    if (anchorId <= 0 || roomId <= 0 || targetUid <= 0 || targetUid == anchorId || csrf.isEmpty())
        return {};
    auto p = common(now);
    const auto target = QByteArray::number(targetUid);
    QString path;
    switch (action) {
    case UserModeration::Block:
        path = QStringLiteral("/xlive/app-ucenter/v2/xbanned/banned/AddBlack");
        p["anchor_id"] = QByteArray::number(anchorId);
        p["tuid"] = target;
        break;
    case UserModeration::Mute:
        if (!validMuteDuration(durationHours)) return {};
        path = QStringLiteral("/xlive/web-ucenter/v1/banned/AddSilentUser");
        p["room_id"] = QByteArray::number(roomId);
        p["tuid"] = target;
        p["msg"] = message.toUtf8();
        p["hour"] = QByteArray::number(durationHours);
        p["type"] = "1";
        break;
    case UserModeration::AppointAdmin:
        path = QStringLiteral("/xlive/app-ucenter/v1/roomAdmin/appoint");
        p["mobi_app"] = "pc_link";
        p["uid"] = target;
        p["admin_level"] = "1"; // Standard moderator.
        break;
    default:
        return {};
    }
    auto body = signedParams(p);
    addCsrf(body, csrf);
    return {"POST", QUrl(QString::fromLatin1(LiveApi) + path), serialize(body), serialize(p)};
}
Request contributionRank(qint64 uid, qint64 roomId, const QString &type, const QString &sort, qint64 now)
{
    auto p = common(now);
    p["ruid"] = QByteArray::number(uid); p["room_id"] = QByteArray::number(roomId);
    p["type"] = type.toUtf8(); p["switch"] = sort.toUtf8(); p["page"] = "1"; p["page_size"] = "100";
    return {"GET", withQuery(QString::fromLatin1(LiveApi) + "/xlive/general-interface/v1/rank/queryContributionRank", signedParams(p)), {}, serialize(p)};
}
Request guardRank(qint64 uid, qint64 roomId, int typ, int page, qint64 now)
{
    auto p = common(now);
    p["ruid"] = QByteArray::number(uid); p["roomid"] = QByteArray::number(roomId);
    p["typ"] = QByteArray::number(typ); p["page"] = QByteArray::number(page); p["page_size"] = "30";
    return {"GET", withQuery(QString::fromLatin1(LiveApi) + "/xlive/app-room/v2/guardTab/topListNew", signedParams(p)), {}, serialize(p)};
}
Request cover(const QUrl &location, const QByteArray &csrf, const QByteArray &visitId)
{
    // Standalone web context: no native sign. This is the main 4:3 cover contract.
    Params p{{"platform", "web"}, {"mobi_app", "web"}, {"build", "1"},
             {"cover", location.toEncoded()}, {"coverVertical", ""},
             {"liveDirectionType", "1"}, {"aiCoverTaskId", ""}, {"visit_id", visitId}};
    addCsrf(p, csrf);
    return {"POST", QUrl(QString::fromLatin1(LiveApi) + QString::fromLatin1(TitlePath)), serialize(p), {}};
}
QByteArray userAgent()
{
    return QByteArray("LiveHime/") + ClientVersion + " os/Windows pc_app/livehime build/" +
           QByteArray::number(ClientBuild) + " osVer/" + QSysInfo::kernelVersion().toLatin1() + '_' +
           QSysInfo::currentCpuArchitecture().toLatin1() + " arch/x64";
}
bool isBilibiliHost(const QString &host)
{
    const auto h = host.toLower();
    return h == QStringLiteral("bilibili.com") || h.endsWith(QStringLiteral(".bilibili.com"));
}
bool isApiUrl(const QUrl &url)
{
    return url.isValid() && url.scheme() == QStringLiteral("https") && url.userInfo().isEmpty() &&
           !url.hasFragment() && (url.port(-1) == -1 || url.port(-1) == 443) &&
           (url.host() == QStringLiteral("api.bilibili.com") ||
            url.host() == QStringLiteral("api.live.bilibili.com"));
}
QUrl coverUrl(const QString &value)
{
    if (unsafeBytes(value.toUtf8())) return {};
    QUrl url(value.startsWith(QStringLiteral("//")) ? QStringLiteral("https:") + value : value,
             QUrl::StrictMode);
    const auto host = url.host().toLower();
    const bool ownedCdn = host == QStringLiteral("hdslb.com") || host.endsWith(QStringLiteral(".hdslb.com"));
    if (!url.isValid() || !ownedCdn || !url.userInfo().isEmpty() || url.hasFragment() || url.path().isEmpty()) return {};
    if (url.scheme() == QStringLiteral("http")) {
        if (url.port(-1) != -1 && url.port(-1) != 80) return {};
        url.setScheme(QStringLiteral("https"));
        url.setPort(-1);
    } else if (url.scheme() != QStringLiteral("https") || (url.port(-1) != -1 && url.port(-1) != 443)) return {};
    return url;
}
bool isCoverUrl(const QUrl &url)
{
    return url.scheme() == QStringLiteral("https") && !coverUrl(url.toString(QUrl::FullyEncoded)).isEmpty();
}
bool isCoverContentType(const QString &contentType)
{
    const auto mime = contentType.section(';', 0, 0).trimmed().toLower();
    const QStringList allowed{QStringLiteral("image/jpeg"), QStringLiteral("image/png"),
        QStringLiteral("image/webp"), QStringLiteral("image/gif"), QStringLiteral("image/avif"), QStringLiteral("image/bmp")};
    return allowed.contains(mime);
}
bool cookieAllowed(const QNetworkCookie &cookie)
{
    QString domain = cookie.domain().toLower();
    if (domain.startsWith('.')) domain.remove(0, 1);
    if (!isBilibiliHost(domain) || domain.contains('/') || domain.contains(':') ||
        cookie.name().isEmpty() || unsafeBytes(cookie.name()) || unsafeBytes(cookie.value()) ||
        cookie.name().contains('=') || cookie.name().contains(';') || cookie.name().contains(' ') ||
        cookie.value().contains(';') || !cookie.path().startsWith('/')) return false;
    if (cookie.name().startsWith("__Secure-") && !cookie.isSecure()) return false;
    if (cookie.name().startsWith("__Host-") &&
        (!cookie.isSecure() || cookie.path() != QStringLiteral("/") || cookie.domain().startsWith('.'))) return false;
    return cookie.isSessionCookie() || cookie.expirationDate() > QDateTime::currentDateTimeUtc();
}
bool cookieMatches(const QNetworkCookie &cookie, const QUrl &url)
{
    if (!cookieAllowed(cookie) || url.scheme() != QStringLiteral("https") || !isBilibiliHost(url.host()))
        return false;
    QString domain = cookie.domain().toLower();
    const bool domainCookie = domain.startsWith('.');
    if (domainCookie) domain.remove(0, 1);
    const auto host = url.host().toLower();
    if (host != domain && !(domainCookie && host.endsWith('.' + domain))) return false;
    const auto requestPath = url.path().isEmpty() ? QStringLiteral("/") : url.path();
    const auto path = cookie.path();
    return requestPath == path || (requestPath.startsWith(path) &&
           (path.endsWith('/') || requestPath.at(path.size()) == '/'));
}
QUrl safeUserUrl(const QString &value)
{
    const QUrl url(value, QUrl::StrictMode);
    return url.isValid() && url.scheme() == QStringLiteral("https") && isBilibiliHost(url.host()) &&
                   url.userInfo().isEmpty() && (url.port(-1) == -1 || url.port(-1) == 443)
               ? url : QUrl{};
}
ApiError transportFailure(int networkCode, int httpStatus, bool timedOut, bool tlsAvailable,
                          bool mutation)
{
    ApiError error;
    error.networkCode = networkCode;
    error.httpStatus = httpStatus;
    error.outcomeUnknown = mutation;
    if (!tlsAvailable) {
        error.kind = ApiError::Kind::Network;
        error.message = QStringLiteral("HTTPS 初始化失败：未找到可用的 TLS 后端。请重新安装插件附带的 TLS 组件后重启 OBS。");
        if (networkCode == QNetworkReply::NoError && httpStatus == 0 && !mutation) {
            error.message += QStringLiteral("（TLS 预检失败，尚未发送 HTTP 请求）");
            return error;
        }
    } else if (timedOut || networkCode == QNetworkReply::TimeoutError) {
        error.kind = ApiError::Kind::Timeout;
        error.message = QStringLiteral("请求超时。请检查网络或代理；修改操作不会自动重试。");
    } else if (httpStatus != 0 && (httpStatus < 200 || httpStatus >= 300)) {
        error.kind = ApiError::Kind::Http;
        error.message = httpStatus == 412 ? QStringLiteral("服务器拒绝了当前请求（HTTP 412）。请稍后重试，或在官方网页确认账号状态。")
                                         : QStringLiteral("服务器返回 HTTP %1。请检查会话后重试。").arg(httpStatus);
    } else {
        error.kind = ApiError::Kind::Network;
        if (networkCode == QNetworkReply::SslHandshakeFailedError)
            error.message = QStringLiteral("TLS 握手失败。请检查系统时间、证书和网络代理。");
        else if (networkCode == QNetworkReply::HostNotFoundError)
            error.message = QStringLiteral("无法解析 API 主机。请检查 DNS 和网络连接。");
        else if (networkCode >= 101 && networkCode <= 199)
            error.message = QStringLiteral("网络代理连接失败。请检查系统代理设置。");
        else error.message = QStringLiteral("网络请求失败。请检查连接后重试；修改操作不会自动重试。");
    }
    const auto meta = QMetaEnum::fromType<QNetworkReply::NetworkError>();
    const auto *name = meta.valueToKey(networkCode);
    error.message += QStringLiteral("（Qt 网络 %1/%2；HTTP %3）")
                         .arg(networkCode).arg(QString::fromLatin1(name ? name : "UnknownEnum")).arg(httpStatus);
    return error;
}
Result<QJsonObject> envelope(const QByteArray &json, bool requireMessage, bool classicInfo)
{
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return invalid(QStringLiteral("服务器返回了无效 JSON。"));
    const auto object = document.object();
    const auto codeValue = object.value(QStringLiteral("code"));
    const auto code = integer(codeValue, std::numeric_limits<qint64>::min());
    if (!codeValue.isDouble() || code < std::numeric_limits<int>::min() || code > std::numeric_limits<int>::max())
        return invalid(QStringLiteral("服务器响应缺少有效的业务状态码。"));
    const auto data = object.value(QStringLiteral("data")).toObject();
    if (truth(data.value(QStringLiteral("need_face_auth")))) {
        ApiError error{ApiError::Kind::Verification, QStringLiteral("需要在哔哩哔哩完成身份核验后再开播。"), static_cast<int>(code)};
        error.verificationUrl = safeUserUrl(data.value(QStringLiteral("qr")).toString());
        return error;
    }
    if (classicInfo && code == 6204) {
        // This endpoint uses 6204 both for an empty queue and for server-side requeue.
        return QJsonObject{{"status", 0}, {"match_status", integer(data.value("auto_match_status")) == 2 ? 1 : 0},
                           {"timestamp", data.value("timestamp")}};
    }
    if (code != 0) {
        ApiError error{code == -101 || code == -111 ? ApiError::Kind::Authentication : ApiError::Kind::Api,
                       displayText(object.value(QStringLiteral("message")),
                           displayText(object.value(QStringLiteral("msg")), QStringLiteral("服务器拒绝了请求。"))),
                       static_cast<int>(code)};
        error.verificationUrl = safeUserUrl(data.value(QStringLiteral("url")).toString());
        return error;
    }
    if (requireMessage && !object.value(QStringLiteral("message")).isString())
        return invalid(QStringLiteral("弹幕响应缺少有效的消息字段。"));
    // Successful writes may have null data; typed read parsers require their fields.
    return data;
}
Result<UserInfo> parseUser(const QJsonObject &data)
{
    const auto uid = integer(data.value(QStringLiteral("mid")));
    const auto login = data.value(QStringLiteral("isLogin"));
    // The native signed nav parser accepts code=0 with identity fields, without
    // requiring the web-only isLogin member. An explicit false is never ignored.
    if ((!login.isUndefined() && (!login.isBool() || !login.toBool())) || uid <= 0 ||
        !data.value(QStringLiteral("uname")).isString() || data.value(QStringLiteral("uname")).toString().isEmpty())
        return ApiError{ApiError::Kind::Authentication, QStringLiteral("扫码会话尚未通过身份验证，请重新登录。")};
    return UserInfo{uid, data.value(QStringLiteral("uname")).toString()};
}
Result<QList<AreaInfo>> parseAreas(const QByteArray &json)
{
    // Reuse the exact code/verification/error checks, then parse this endpoint's
    // array-valued data (ordinary account endpoints have object-valued data).
    const auto checked = envelope(json);
    if (const auto *error = std::get_if<ApiError>(&checked)) return *error;
    const auto data = QJsonDocument::fromJson(json).object().value(QStringLiteral("data"));
    if (!data.isArray() || data.toArray().isEmpty() || data.toArray().size() > 128)
        return invalid(QStringLiteral("分区列表格式无效。"));
    QList<AreaInfo> areas;
    QSet<int> ids;
    for (const auto &parentValue : data.toArray()) {
        if (!parentValue.isObject()) return invalid(QStringLiteral("分区父分类格式无效。"));
        const auto parent = parentValue.toObject();
        const auto parentId = integer(parent.value(QStringLiteral("id")));
        const auto parentName = parent.value(QStringLiteral("name")).toString().trimmed();
        const auto children = parent.value(QStringLiteral("list"));
        if (parentId <= 0 || parentId > std::numeric_limits<int>::max() || parentName.isEmpty() || !children.isArray())
            return invalid(QStringLiteral("分区父分类缺少名称或有效 ID。"));
        for (const auto &childValue : children.toArray()) {
            if (!childValue.isObject()) return invalid(QStringLiteral("分区条目格式无效。"));
            const auto child = childValue.toObject();
            const auto id = integer(child.value(QStringLiteral("id")));
            const auto childParentId = integer(child.value(QStringLiteral("parent_id")), parentId);
            const auto name = child.value(QStringLiteral("name")).toString().trimmed();
            if (id <= 0 || id > std::numeric_limits<int>::max() || childParentId != parentId ||
                name.isEmpty() || ids.contains(static_cast<int>(id)) || areas.size() >= 20000)
                return invalid(QStringLiteral("分区条目缺少名称、ID 重复或父分类不一致。"));
            ids.insert(static_cast<int>(id));
            areas.append({static_cast<int>(id), static_cast<int>(parentId), name, parentName});
        }
    }
    if (areas.isEmpty()) return invalid(QStringLiteral("服务器返回的分区列表为空。"));
    return areas;
}
Result<RoomInfo> parseRoom(const QJsonObject &data)
{
    RoomInfo room;
    room.rankInfo = data.value(QStringLiteral("room_rank_info")).toObject();
    room.roomId = integer(data.value(QStringLiteral("room_id")));
    if (room.roomId <= 0) return invalid(QStringLiteral("账号没有有效直播间，请先在哔哩哔哩开通直播。"));
    room.areaId = static_cast<int>(integer(data.value(QStringLiteral("area_v2_id"))));
    room.parentAreaId = static_cast<int>(integer(data.value(QStringLiteral("parent_id"))));
    room.areaName = data.value(QStringLiteral("area_v2_name")).toString();
    // Optional forward-compatible name; the examined native parser guarantees
    // only parent_id, so the public area list remains the parent-name fallback.
    room.parentAreaName = data.value(QStringLiteral("parent_name")).toString();
    room.title = data.value(QStringLiteral("title")).toString();
    room.liveStatus = static_cast<int>(integer(data.value(QStringLiteral("live_status")), -1));
    if (integer(data.value(QStringLiteral("lock_status_v2"))) != 0) {
        room.canLive = false;
        room.blockMessage = displayText(data.value(QStringLiteral("lock_reason")), QStringLiteral("直播间当前被限制开播。"));
    }
    return room;
}
Result<RoomInfo> mergePreLive(RoomInfo room, const QJsonObject &data)
{
    if (data.isEmpty()) return invalid(QStringLiteral("开播准备信息为空，无法确认标题与封面状态。"));
    if (data.value(QStringLiteral("title")).isString()) room.title = data.value(QStringLiteral("title")).toString();
    const auto cover = data.value(QStringLiteral("cover")).toObject();
    room.coverUrl = coverUrl(cover.value(QStringLiteral("url")).toString());
    room.coverStatus = static_cast<int>(integer(cover.value(QStringLiteral("auditStatus")), -99));
    const auto audit = data.value(QStringLiteral("audit_info")).toObject();
    room.titleStatus = static_cast<int>(integer(audit.value(QStringLiteral("audit_title_status")), -99));
    const auto addBlock = [&room](const QJsonObject &intercept, const QString &fallback) {
        if (!truth(intercept.value(QStringLiteral("need_intercept")))) return;
        room.canLive = false;
        const auto message = displayText(intercept.value(QStringLiteral("intercept_toast")), fallback);
        room.blockMessage = room.blockMessage.isEmpty() ? message : room.blockMessage + QStringLiteral("；") + message;
    };
    addBlock(data.value(QStringLiteral("cover_title_start_live_intercept")).toObject(),
             QStringLiteral("标题或封面状态不允许开播，请在哔哩哔哩处理。"));
    const auto multi = data.value(QStringLiteral("multi_cover_start_live_intercept")).toObject();
    addBlock(multi, displayText(multi.value(QStringLiteral("intercept_title")),
                                QStringLiteral("请先在哔哩哔哩处理多封面要求，再尝试开播。")));
    return room;
}
Result<RoomInfo> preLiveFailure(RoomInfo room, const ApiError &error)
{
    if (error.kind == ApiError::Kind::Authentication) return error;
    room.canLive = false;
    const auto message = QStringLiteral("标题与封面状态读取失败，暂不能开播：") + error.message;
    room.blockMessage = room.blockMessage.isEmpty() ? message : room.blockMessage + QStringLiteral("；") + message;
    return room;
}
Result<LiveSession> parseStart(qint64 roomId, const QJsonObject &data)
{
    if (truth(data.value(QStringLiteral("need_face_auth")))) {
        ApiError error{ApiError::Kind::Verification, QStringLiteral("需要在哔哩哔哩完成身份核验后再开播。")};
        error.verificationUrl = safeUserUrl(data.value(QStringLiteral("qr")).toString());
        return error;
    }
    const auto notice = data.value(QStringLiteral("notice")).toObject();
    if (integer(notice.value(QStringLiteral("status"))) != 0) {
        ApiError error{ApiError::Kind::Verification, displayText(notice.value(QStringLiteral("msg")),
                         QStringLiteral("服务器要求先处理开播提示。"))};
        error.verificationUrl = safeUserUrl(notice.value(QStringLiteral("button_url")).toString());
        error.outcomeUnknown = true;
        return error;
    }
    // Do not reinterpret live_key/sub_session_key as an RTMP stream key.
    const auto protocols = data.value(QStringLiteral("protocols")).toArray();
    for (const auto &entry : protocols) {
        const auto item = entry.toObject();
        if (item.value(QStringLiteral("protocol")).toString() != QStringLiteral("rtmp")) continue;
        auto result = rtmp(roomId, item);
        if (std::holds_alternative<LiveSession>(result)) return result;
    }
    if (data.value(QStringLiteral("rtmp")).isObject()) {
        auto result = rtmp(roomId, data.value(QStringLiteral("rtmp")).toObject());
        if (std::holds_alternative<LiveSession>(result)) return result;
    }
    ApiError error{ApiError::Kind::UnsupportedProtocol,
        QStringLiteral("服务器未返回可用的普通 RTMP 地址；不支持将 rtmpsrt 转换为 OBS SRT。")};
    // startLive may already have opened the room even when media selection fails.
    error.outcomeUnknown = true;
    return error;
}
} // namespace livehime::protocol
