#include "video-link-friends.hpp"
#include <QJsonArray>
#include <QPointer>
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
}
VideoLinkFriends::VideoLinkFriends(Read read, QObject *parent)
    : QObject(parent), read_(std::move(read)) {}
void VideoLinkFriends::setContext(quint64 account, qint64 uid, qint64 room, bool allowed)
{
    allowed = allowed && uid > 0 && room > 0;
    if (account == account_ && uid == uid_ && room == room_ && allowed == allowed_) return;
    account_ = account; uid_ = uid; room_ = room; allowed_ = allowed;
    ++generation_; pending_ = loaded_ = false; end_ = true;
    entries_.clear(); cursors_.clear(); cursor_.clear(); error_.clear(); emit changed();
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
    if (!allowed_) return QStringLiteral("请在当前账号的直播间开播后选择好友主播。");
    if (pending_) return QStringLiteral("正在读取好友主播…");
    if (!error_.isEmpty()) return error_;
    if (!loaded_) return QStringLiteral("点击刷新读取好友主播。");
    if (entries_.isEmpty()) return QStringLiteral("暂无好友主播。");
    return QStringLiteral("选用主播仅填入 UID；请确认选区后点击“邀请主播连线”。");
}
void VideoLinkFriends::refresh() { request(true); }
void VideoLinkFriends::more() { if (hasMore()) request(false); }
void VideoLinkFriends::request(bool first)
{
    if (!allowed_ || pending_ || !read_) return;
    if (!first && (!fresh() || cursor_.isEmpty())) return;
    if (first) { entries_.clear(); cursors_.clear(); cursor_.clear(); loaded_ = false; end_ = true; }
    pending_ = true; error_.clear(); const auto generation = ++generation_;
    const QString requestedCursor = cursor_;
    emit changed();
    const QPointer<VideoLinkFriends> self(this);
    read_(requestedCursor, [self, generation, requestedCursor](Result<QJsonObject> result) {
        if (!self || generation != self->generation_ || !self->allowed_) return;
        self->pending_ = false;
        auto fail = [&] { self->error_ = QStringLiteral("好友列表读取失败，请刷新重试。"); emit self->changed(); };
        if (std::holds_alternative<ApiError>(result)) { fail(); return; }
        const auto data = std::get<QJsonObject>(result);
        const auto users = data.value("users"); const auto endValue = data.value("end");
        const auto cursorValue = data.value("session_id");
        if (!users.isArray() || users.toArray().size() > 2000 ||
            !(endValue.isBool() || (endValue.isDouble() && (endValue.toDouble() == 0 || endValue.toDouble() == 1))) ||
            (!cursorValue.isUndefined() && !cursorValue.isString())) { fail(); return; }
        const bool end = endValue.isBool() ? endValue.toBool() : endValue.toInt() == 1;
        const auto next = cursorValue.toString();
        if (!cursorValid(next) || (!end && (next.isEmpty() || next == requestedCursor || self->cursors_.contains(next)))) { fail(); return; }
        QList<Entry> incoming;
        for (const auto &value : users.toArray()) {
            if (!value.isObject()) { fail(); return; }
            const auto user = value.toObject(); Entry entry;
            entry.uid = userId(user.value("uid"));
            if (!entry.uid) { fail(); return; }
            if (entry.uid == self->uid_) continue;
            entry.name = user.value("uname").toString().left(100);
            entry.reason = user.value("reason").toString().trimmed().left(200);
            if (entry.name.isEmpty()) entry.name = QString::number(entry.uid);
            incoming.append(std::move(entry));
        }
        for (const auto &entry : incoming) {
            auto existing = std::find_if(self->entries_.begin(), self->entries_.end(), [&](const Entry &old) { return old.uid == entry.uid; });
            if (existing != self->entries_.end()) *existing = entry;
            else self->entries_.append(entry);
        }
        self->end_ = end; self->cursor_ = next; self->cursors_.insert(next);
        self->loaded_ = true; emit self->changed();
    });
}
} // namespace livehime
