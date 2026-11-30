#include "native-listener.hpp"
#include <atomic>
#include <mutex>

namespace livehime::nativecolive {
struct ListenerObject {
    ListenerVtable *vtable;
    std::mutex mutex;
    bool active = true;
    std::array<ListenerEvent, 64> events{};
    size_t count = 0;
    std::atomic<bool> overflow = false;
    std::atomic<bool> revoked = true;
    std::atomic<uint64_t> localUid = 0, expectedUid = 0;
    std::atomic<bool> audioPublished = false, audioMuted = true;
    std::atomic<uint64_t> audioGeneration = 0;
    bool handedOff = false;
    bool configured = false;

    void observeUid(uint64_t uid) noexcept
    {
        if (!uid || (uid != localUid.load() && uid != expectedUid.load()))
            revoked = true;
    }

    void post(ListenerEvent event) noexcept
    {
        try {
            std::lock_guard lock(mutex);
            if (!active || overflow.load())
                return;
            if (count == events.size()) {
                revoked = true;
                overflow = true;
                return;
            }
            events[count++] = event;
        } catch (...) {
            revoked = true;
            overflow = true;
        }
    }
};
namespace {
void *destroy(ListenerObject *self, unsigned flags)
{
    if (flags & 1)
        delete self;
    return self;
}
void joined(ListenerObject *s)
{
    s->post({ListenerEventKind::Joined});
}
void userJoined(ListenerObject *s, uint64_t uid)
{
    s->observeUid(uid);
    s->post({ListenerEventKind::UserJoined, uid});
}
void offline(ListenerObject *s, uint64_t uid, bool active)
{
    s->revoked = true;
    s->post({ListenerEventKind::UserOffline, uid, 0, active});
}
void offline2(ListenerObject *s, uint64_t uid, int reason)
{
    s->revoked = true;
    s->post({ListenerEventKind::UserLeft, uid, reason});
}
void left(ListenerObject *s)
{
    s->revoked = true;
    s->post({ListenerEventKind::Left});
}
void firstVideo(ListenerObject *s)
{
    s->post({ListenerEventKind::FirstRemoteVideo});
}
void lost(ListenerObject *s, int reason)
{
    s->revoked = true;
    s->post({ListenerEventKind::ConnectionLost, 0, reason});
}
void error(ListenerObject *s, int code)
{
    s->revoked = true;
    s->post({ListenerEventKind::Error, 0, code});
}
void published(ListenerObject *s, uint64_t uid, const void *publication)
{
    if (!publication) {
        error(s, -1);
        return;
    }
    s->observeUid(uid);
    ListenerEvent event{ListenerEventKind::UserPublished, uid};
    std::memcpy(event.publication.data(), publication, event.publication.size());
    if (uid == s->expectedUid.load()) {
        ++s->audioGeneration;
        s->audioPublished = event.hasAudio();
        s->audioMuted = !event.hasAudio();
    }
    s->post(event);
}
void unpublished(ListenerObject *s, uint64_t uid)
{
    s->observeUid(uid);
    if (uid == s->expectedUid.load()) { ++s->audioGeneration; s->audioPublished = false; }
    s->post({ListenerEventKind::UserUnpublished, uid});
}
void videoMute(ListenerObject *s, uint64_t uid, bool mute, int reason)
{
    s->observeUid(uid);
    s->post({ListenerEventKind::UserVideoMute, uid, reason, mute});
}
void ignore(ListenerObject *) {}
void ignorePayload(ListenerObject *, const void *) {}
void ignoreSctp(ListenerObject *s, uint64_t uid, uint32_t, const char *, const char *)
{
    s->observeUid(uid);
}
void ignoreLevel(ListenerObject *s, uint64_t uid, int)
{
    s->observeUid(uid);
}
void ignoreStats(ListenerObject *, const char *, int) {}
void ignoreTrace(ListenerObject *, const char *, const char *, uint64_t, const char *) {}
void ignoreCallId(ListenerObject *, uint32_t) {}
void audioMute(ListenerObject *s, uint64_t uid, bool mute, int reason)
{
    s->observeUid(uid);
    if (uid == s->expectedUid.load()) { ++s->audioGeneration; s->audioMuted = mute; }
    s->post({ListenerEventKind::UserAudioMute, uid, reason, mute});
}
void ignoreConfig(ListenerObject *, void *) {}
ListenerVtable listenerVtable{
    destroy,   joined,      userJoined,    offline,         offline2,      left,          firstVideo,  lost,
    error,     ignore,      ignorePayload, ignoreSctp,      ignoreLevel,   ignoreStats,   ignoreTrace, ignoreCallId,
    published, unpublished, videoMute,     audioMute, ignorePayload, ignorePayload, ignoreConfig};
struct ListenerControl : Control {
    ListenerObject *object = nullptr;
};
void dispose(Control *base)
{
    auto *control = static_cast<ListenerControl *>(base);
    delete control->object;
    control->object = nullptr;
}
void deallocate(Control *base)
{
    delete static_cast<ListenerControl *>(base);
}
void destroyControl(Control *base, unsigned flags)
{
    if (flags & 1)
        deallocate(base);
}
void *getDeleter(Control *, const void *)
{
    return nullptr;
}
ControlVtable controlVtable{destroyControl, dispose, getDeleter, deallocate};
} // namespace

NativeListener::NativeListener()
{
    auto *control = new ListenerControl;
    control->vtable = &controlVtable;
    control->owners = 0;
    control->padding = 0;
    control->weakOwners = 0;
    try {
        control->object = new ListenerObject{&listenerVtable};
    } catch (...) {
        delete control;
        throw;
    }
    owner_.object = control->object;
    owner_.control = control;
}
NativeListener::~NativeListener()
{
    stop();
}
void NativeListener::cloneForFactory(Shared &temporary) const
{
    if (&temporary == &owner_)
        return;
    auto *object = static_cast<ListenerObject *>(owner_.object);
    {
        std::lock_guard lock(object->mutex);
        object->handedOff = true;
    }
    temporary.reset();
    InterlockedIncrement(&owner_.control->owners);
    temporary.object = owner_.object;
    temporary.control = owner_.control;
}
bool NativeListener::configurePeers(uint64_t localUid, uint64_t expectedUid)
{
    auto *object = static_cast<ListenerObject *>(owner_.object);
    std::lock_guard lock(object->mutex);
    if (object->configured || object->handedOff || !object->active || !localUid || !expectedUid ||
        localUid == expectedUid)
        return false;
    object->configured = true;
    object->localUid = localUid;
    object->expectedUid = expectedUid;
    object->revoked = false;
    return true;
}
bool NativeListener::revoked() const
{
    return static_cast<ListenerObject *>(owner_.object)->revoked.load();
}
bool NativeListener::audioAllowed() const
{
    const auto *object = static_cast<ListenerObject *>(owner_.object);
    return !object->revoked.load() && object->audioPublished.load() && !object->audioMuted.load();
}
uint64_t NativeListener::audioEpoch() const
{
    return static_cast<ListenerObject *>(owner_.object)->audioGeneration.load();
}
std::vector<ListenerEvent> NativeListener::takeEvents()
{
    auto *object = static_cast<ListenerObject *>(owner_.object);
    std::lock_guard lock(object->mutex);
    if (!object->active)
        return {};
    if (object->overflow.load()) {
        object->active = false;
        object->count = 0;
        return {{ListenerEventKind::Overflow}};
    }
    std::vector<ListenerEvent> result(object->events.begin(), object->events.begin() + object->count);
    object->count = 0;
    return result;
}
void NativeListener::stop()
{
    auto *object = static_cast<ListenerObject *>(owner_.object);
    if (!object)
        return;
    object->revoked = true;
    std::lock_guard lock(object->mutex);
    object->active = false;
    object->revoked = true;
    object->count = 0;
    object->overflow = false;
}
} // namespace livehime::nativecolive
