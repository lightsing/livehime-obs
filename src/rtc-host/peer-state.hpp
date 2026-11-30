#pragma once
namespace livehime {
struct RtcPeerState {
    bool joined = false;
    bool present = false;
    bool hasVideo = false;
    bool published = false;
    bool subscribed = false;
    bool needsPublish() const { return joined && present && !published; }
    bool needsSubscribe() const { return joined && hasVideo && !subscribed; }
};
}
