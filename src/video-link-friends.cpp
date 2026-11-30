#include "video-link-friends.hpp"
#include <QJsonArray>
#include <QPointer>
#include <QStringList>
#include <cmath>
#include <algorithm>

namespace livehime {
namespace {
qint64 userId(const QJsonValue &value)
{
    if (value.isString()) {
        bool ok = false; auto id = value.toString().toLongLong(&ok); return ok && id > 0 ? id : 0;
    }
    const double id = value.toDouble(-1);
    return std::isfinite(id) && id > 0 && id <= 9007199254740991.0 && std::floor(id) == id ? qint64(id) : 0;
}
bool cursorValid(const QString &cursor)
{
    if (cursor.toUtf8().size() > 512) return false;
    for (auto ch : cursor) if (ch.unicode() < 32 || ch.unicode() == 127) return false;
    return true;
}
QString readError(const ApiError &error)
{
    // Only controlled descriptions and numeric diagnostics reach this panel.
    // Server text, URLs, cookies and cursor values are deliberately excluded.
    QString detail;
    switch (error.kind) {
    case ApiError::Kind::Authentication: detail = QStringLiteral("登录状态已失效，请重新登录后刷新。"); break;
    case ApiError::Kind::Verification: detail = QStringLiteral("账号需要核验，请在官方客户端完成后刷新。"); break;
    case ApiError::Kind::Timeout: detail = QStringLiteral("请求超时，请检查网络或代理后刷新。"); break;
    case ApiError::Kind::Network: detail = QStringLiteral("网络连接失败，请检查网络、代理和 TLS 组件后刷新。"); break;
    case ApiError::Kind::Http: detail = error.httpStatus == 412
        ? QStringLiteral("服务器暂时拒绝请求，请稍后重试或在官方客户端确认账号状态。")
        : QStringLiteral("HTTP 请求失败，请检查网络后刷新。"); break;
    case ApiError::Kind::Api: detail = QStringLiteral("服务器拒绝请求，请稍后刷新或在官方客户端确认账号状态。"); break;
    case ApiError::Kind::InvalidInput: detail = QStringLiteral("账号、直播间或分页参数已失效，请重新确认后刷新。"); break;
    case ApiError::Kind::Redirect: detail = QStringLiteral("服务器要求跳转，请重新登录后刷新。"); break;
    default: detail = QStringLiteral("服务器响应格式无效，请刷新重试；持续失败时请反馈诊断信息。"); break;
    }
    QStringList codes;
    if (error.code) codes.append(QStringLiteral("业务码 %1").arg(error.code));
    if (error.httpStatus) codes.append(QStringLiteral("HTTP %1").arg(error.httpStatus));
    if (error.networkCode) codes.append(QStringLiteral("Qt 网络 %1").arg(error.networkCode));
    return QStringLiteral("好友列表读取失败：") + detail +
        (codes.isEmpty() ? QString() : QStringLiteral("（%1）").arg(codes.join(QStringLiteral("；"))));
}
}
VideoLinkFriends::VideoLinkFriends(Read read, QObject *parent)
    : QObject(parent), read_(std::move(read)) {}
void VideoLinkFriends::setContext(quint64 account, qint64 uid, qint64 room, bool allowed)
{
    allowed = allowed && uid > 0 && room > 0;
    if (account == account_ && uid == uid_ && room == room_ && allowed == allowed_) return;
    account_ = account; uid_ = uid; room_ = room; allowed_ = allowed;
    ++generation_; pending_ = loaded_ = false; end_ = true;
    entries_.clear(); cursors_.clear(); cursor_.clear(); error_.clear(); paginationWarning_.clear(); skippedRows_ = 0; emit changed();
}
bool VideoLinkFriends::fresh() const { return loaded_ && allowed_; }
bool VideoLinkFriends::canSelect(qint64 uid) const
{
    if (!fresh() || pending_) return false;
    for (const auto &entry : entries_) if (entry.uid == uid) return entry.reason.trimmed().isEmpty();
    return false;
}
QString VideoLinkFriends::message() const
{
    if (!allowed_) return QStringLiteral("请登录并确认当前账号的直播间，解锁连线功能后读取好友主播。");
    if (pending_) return QStringLiteral("正在读取好友主播…");
    if (!error_.isEmpty()) return error_;
    if (!loaded_) return QStringLiteral("点击刷新读取好友主播。");
    QStringList messages;
    if (skippedRows_) messages.append(QStringLiteral("已跳过 %1 条无效好友记录，可刷新重试。").arg(skippedRows_));
    if (!paginationWarning_.isEmpty()) messages.append(paginationWarning_);
    if (entries_.isEmpty()) messages.append(skippedRows_ ? QStringLiteral("未读取到有效好友记录。") : QStringLiteral("暂无好友主播。"));
    else if (std::none_of(entries_.begin(), entries_.end(), [](const Entry &entry) { return entry.reason.isEmpty(); }))
        messages.append(QStringLiteral("已读取 %1 位好友主播，当前均不可选；原因见各条记录。").arg(entries_.size()));
    else messages.append(QStringLiteral("选用主播仅填入 UID；请确认选区后点击“邀请主播连线”。"));
    return messages.join('\n');
}
void VideoLinkFriends::refresh() { request(true); }
void VideoLinkFriends::more() { if (hasMore()) request(false); }
void VideoLinkFriends::request(bool first)
{
    if (!allowed_ || pending_ || !read_) return;
    if (!first && (!fresh() || cursor_.isEmpty())) return;
    if (first) { entries_.clear(); cursors_.clear(); cursor_.clear(); paginationWarning_.clear(); skippedRows_ = 0; loaded_ = false; end_ = true; }
    pending_ = true; error_.clear(); const auto generation = ++generation_;
    const QString requestedCursor = cursor_;
    emit changed();
    const QPointer<VideoLinkFriends> self(this);
    read_(requestedCursor, [self, generation, requestedCursor](Result<QJsonObject> result) {
        if (!self || generation != self->generation_ || !self->allowed_) return;
        self->pending_ = false;
        auto fail = [&](const QString &detail) {
            self->error_ = QStringLiteral("好友列表读取失败：") + detail + QStringLiteral("请刷新重试。"); emit self->changed();
        };
        if (const auto *error = std::get_if<ApiError>(&result)) {
            self->error_ = readError(*error); emit self->changed(); return;
        }
        const auto data = std::get<QJsonObject>(result);
        const auto users = data.value("users"); const auto endValue = data.value("end");
        const auto cursorValue = data.value("session_id");
        // 8.15 secret.dll 0x3ea919 defaults end=true; optional getters at
        // 0x3eaad3..0x3eab85 leave missing metadata/users at their defaults.
        // Do not require a continuation token for terminal or empty responses.
        if ((!users.isUndefined() && !users.isNull() && !users.isArray()) || users.toArray().size() > 2000) {
            fail(QStringLiteral("好友记录字段无效。")); return;
        }
        const bool validEnd = endValue.isUndefined() || endValue.isNull() || endValue.isBool() ||
            (endValue.isDouble() && (endValue.toDouble() == 0 || endValue.toDouble() == 1));
        bool end = endValue.isBool() ? endValue.toBool() : endValue.isDouble() ? endValue.toInt() == 1 : true;
        const auto next = cursorValue.toString();
        self->paginationWarning_.clear();
        if (!validEnd || (!end && (!cursorValue.isString() || !cursorValid(next) || next.isEmpty()))) {
            // Keep valid rows usable even when pagination cannot safely advance.
            end = true;
            self->paginationWarning_ = QStringLiteral("后续分页信息无效，已停止加载更多；请刷新重试。");
        }
        if ((endValue.isUndefined() || endValue.isNull()) && !users.toArray().isEmpty())
            self->paginationWarning_ = QStringLiteral("响应未提供分页状态，当前仅显示已读取记录；可刷新重试。");
        QList<Entry> incoming;
        for (const auto &value : users.toArray()) {
            // Native row conversion 0x40a82d skips non-object rows as well.
            if (!value.isObject()) { ++self->skippedRows_; continue; }
            const auto user = value.toObject(); Entry entry;
            entry.uid = userId(user.value("uid"));
            if (!entry.uid) { ++self->skippedRows_; continue; }
            if (entry.uid == self->uid_) continue;
            entry.name = user.value("uname").toString().left(100);
            entry.reason = user.value("reason").toString().trimmed().left(200);
            if (entry.name.isEmpty()) entry.name = QString::number(entry.uid);
            incoming.append(std::move(entry));
        }
        bool newUser = false;
        for (const auto &entry : incoming) {
            auto existing = std::find_if(self->entries_.begin(), self->entries_.end(), [&](const Entry &old) { return old.uid == entry.uid; });
            if (existing != self->entries_.end()) *existing = entry;
            else { self->entries_.append(entry); newUser = true; }
        }
        // session_id is server-owned: it may identify a paging session rather
        // than a strictly increasing cursor. Permit a repeated token when the
        // page adds users; stop an unchanged page without discarding its rows.
        if (!end && (next == requestedCursor || self->cursors_.contains(next)) && !newUser) {
            end = true;
            self->paginationWarning_ = QStringLiteral("后续分页未返回新好友，已停止加载更多；请刷新重试。");
        }
        self->end_ = end; self->cursor_ = end ? QString() : next;
        if (!end) self->cursors_.insert(next);
        self->loaded_ = true; emit self->changed();
    });
}
} // namespace livehime
