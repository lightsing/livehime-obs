#pragma once
#include "audio-wire.hpp"
#include <deque>
#include <functional>

namespace livehime::rtcwire {
// A short FIFO survives one pipe video write, but never accumulates delayed
// speech when the helper stalls. Times are monotonic milliseconds.
class AudioQueue {
public:
    void clear() { pending_.clear(); samples_ = 0; }
    void push(const QByteArray &pcm, qint64 now, quint64 revision = 0)
    {
        expire(now);
        if (!validAudioPcm(pcm)) return;
        pending_.push_back({pcm, now, revision});
        samples_ += pcm.size() / 2;
        while (samples_ > AudioRate / 10) pop();
    }
    QByteArray take(qint64 now, qint64 bytesToWrite, const std::function<bool(quint64)> &current = {})
    {
        expire(now);
        while (!pending_.empty() && current && !current(pending_.front().revision)) pop();
        if (bytesToWrite || pending_.empty()) return {};
        const auto pcm = pending_.front().pcm;
        pop();
        return pcm;
    }
    bool hasPending(qint64 now) { expire(now); return !pending_.empty(); }
private:
    struct Entry { QByteArray pcm; qint64 time; quint64 revision; };
    void pop() { samples_ -= pending_.front().pcm.size() / 2; pending_.pop_front(); }
    void expire(qint64 now) { while (!pending_.empty() && now - pending_.front().time > 100) pop(); }
    std::deque<Entry> pending_;
    qsizetype samples_ = 0;
};
}
