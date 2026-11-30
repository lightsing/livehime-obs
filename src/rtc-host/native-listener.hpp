#pragma once

#include "native-colive.hpp"
#include <array>
#include <vector>

namespace livehime::nativecolive {
// Only admitted for the hash-pinned 8.15 runtime. These slots are recovered
// from bililive ColiveControllerEventListener's RTTI/vtable (RVA 0x377e888),
// cross-checked against rtc-colive's actual weak-listener calls. Opaque payloads
// are never interpreted as this compiler's std::string or SDK C++ classes.
struct ListenerObject;
struct ListenerVtable {
    void *(*destroy)(ListenerObject *, unsigned int);
    void (*joined)(ListenerObject *);
    void (*userJoined)(ListenerObject *, uint64_t);
    void (*userOffline)(ListenerObject *, uint64_t, bool);
    void (*userOffline2)(ListenerObject *, uint64_t, int);
    void (*left)(ListenerObject *);
    void (*firstRemoteVideo)(ListenerObject *);
    void (*connectionLost)(ListenerObject *, int);
    void (*error)(ListenerObject *, int);
    void (*icePortsNeeded)(ListenerObject *);
    void (*report)(ListenerObject *, const void *);
    void (*sctp)(ListenerObject *, uint64_t, uint32_t, const char *, const char *);
    void (*audioLevel)(ListenerObject *, uint64_t, int);
    void (*realtimeStats)(ListenerObject *, const char *, int);
    void (*eventTrace)(ListenerObject *, const char *, const char *, uint64_t, const char *);
    void (*updateCallId)(ListenerObject *, uint32_t);
    void (*userPublished)(ListenerObject *, uint64_t, const void *);
    void (*userUnpublished)(ListenerObject *, uint64_t);
    void (*userVideoMute)(ListenerObject *, uint64_t, bool, int);
    void (*userAudioMute)(ListenerObject *, uint64_t, bool, int);
    void (*statsScore)(ListenerObject *, const void *);
    void (*codecChanged)(ListenerObject *, const void *);
    void (*configHook)(ListenerObject *, void *);
};
static_assert(sizeof(ListenerVtable) == 0xb8);
static_assert(offsetof(ListenerVtable, userJoined) == 0x10);
static_assert(offsetof(ListenerVtable, userPublished) == 0x80);
static_assert(offsetof(ListenerVtable, configHook) == 0xb0);

enum class ListenerEventKind {
    Joined,
    UserJoined,
    UserOffline,
    UserLeft,
    Left,
    FirstRemoteVideo,
    ConnectionLost,
    Error,
    UserPublished,
    UserUnpublished,
    UserVideoMute,
    UserAudioMute,
    Overflow
};
struct ListenerEvent {
    ListenerEventKind kind = ListenerEventKind::Error;
    uint64_t uid = 0;
    int reason = 0;
    bool flag = false;
    // Exact byte copy of native PubInfo (24 bytes, bililive 0x25c2510).
    // No pointer or transient SDK object escapes a callback.
    std::array<uint8_t, 24> publication{};
    // InteractionCenterController::OnUserPub logs these exact fields:
    // bililive RVA 0x3e0bff..0x3e0c40, video byte 0 and audio byte 1.
    bool hasVideo() const
    {
        return kind == ListenerEventKind::UserPublished && publication[0] != 0;
    }
    bool hasAudio() const
    {
        return kind == ListenerEventKind::UserPublished && publication[1] != 0;
    }
};

// Own on the helper main thread; SDK callbacks only append POD events into a
// bounded queue. Main-thread polling drives admission, libobs and IPC. No SDK
// callback executes those operations, or claims an observed decoded frame is
// from the selected peer. Stop before destroying the native controller.
class NativeListener final {
public:
    NativeListener();
    ~NativeListener();
    NativeListener(const NativeListener &) = delete;
    NativeListener &operator=(const NativeListener &) = delete;
    // Configure once, before handing the listener to the factory. Invalid or
    // unconfigured peers keep the per-frame gate revoked.
    bool configurePeers(uint64_t localUid, uint64_t expectedUid);
    bool revoked() const;
    bool audioAllowed() const;
    uint64_t audioEpoch() const;
    void cloneForFactory(Shared &consumedTemporary) const;
    std::vector<ListenerEvent> takeEvents();
    void stop();
    const Shared &owner() const
    {
        return owner_;
    }

private:
    Shared owner_;
};
} // namespace livehime::nativecolive
