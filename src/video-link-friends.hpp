#pragma once
#include "protocol.hpp"
#include <QObject>
#include <QSet>

namespace livehime {
// Normal authenticated FriendList pagination, initiated only by user actions.
class VideoLinkFriends final : public QObject {
    Q_OBJECT
public:
    struct Entry { qint64 uid = 0; QString name, reason; };
    using Read = std::function<void(const QString &, Callback<QJsonObject>)>;
    explicit VideoLinkFriends(Read read, QObject *parent = nullptr);
    void setContext(quint64 accountEpoch, qint64 uid, qint64 room, bool allowed);
    void refresh();
    void more();
    bool allowed() const { return allowed_; }
    bool pending() const { return pending_; }
    bool hasMore() const { return allowed_ && !pending_ && !end_; }
    bool fresh() const;
    bool canSelect(qint64 uid) const;
    const QList<Entry> &entries() const { return entries_; }
    QString message() const;
signals:
    void changed();
private:
    void request(bool first);
    Read read_;
    QList<Entry> entries_;
    QSet<QString> cursors_;
    QString cursor_, error_, paginationWarning_;
    int skippedRows_ = 0;
    quint64 account_ = 0, generation_ = 0;
    qint64 uid_ = 0, room_ = 0;
    bool allowed_ = false, pending_ = false, end_ = true, loaded_ = false;
};
} // namespace livehime
