#include "native-listener.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

using namespace livehime::nativecolive;
namespace {
void check(bool ok, const char *reason)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", reason);
        std::exit(1);
    }
}
ListenerObject *object(const NativeListener &listener)
{
    return static_cast<ListenerObject *>(listener.owner().object);
}
ListenerVtable *table(const NativeListener &listener)
{
    return *reinterpret_cast<ListenerVtable **>(object(listener));
}
template <typename Function> void revocation(Function event)
{
    NativeListener listener;
    check(listener.configurePeers(7, 8), "configure isolated expected peer");
    event(table(listener), object(listener));
    check(listener.revoked(), "callback synchronously revokes before main thread drains events");
}
} // namespace
int main()
{
    NativeListener listener;
    check(listener.revoked() && !listener.configurePeers(0, 8) && !listener.configurePeers(7, 7),
          "default and invalid peer bindings stay revoked");
    check(listener.configurePeers(7, 8) && !listener.revoked(), "valid selected pair allows main admission gate");
    Shared factoryArgument;
    listener.cloneForFactory(factoryArgument);
    check(factoryArgument.object == listener.owner().object && factoryArgument.control->owners == 1,
          "factory receives separate consumed strong reference");
    check(!listener.configurePeers(7, 9), "factory handoff freezes expected pair");
    factoryArgument.reset();
    check(listener.owner().control->owners == 0, "factory consumption preserves local owner");
    auto *v = table(listener);
    auto *o = object(listener);
    std::array<uint8_t, 24> publication{};
    publication[0] = 1;
    publication[1] = 1;
    publication[23] = 0xa5;
    std::thread callback([&] {
        v->joined(o);
        v->userJoined(o, 8);
        v->userPublished(o, 8, publication.data());
        v->firstRemoteVideo(o);
        for (int i = 0; i < 10000; ++i)
            v->audioLevel(o, 8, 10);
    });
    callback.join();
    publication.fill(0);
    const auto events = listener.takeEvents();
    check(!listener.revoked() && events.size() == 4, "SDK thread queues only meaningful bounded POD events");
    check(events[0].kind == ListenerEventKind::Joined && events[1].uid == 8 &&
              events[2].kind == ListenerEventKind::UserPublished && events[2].publication[0] == 1 &&
              events[2].publication[23] == 0xa5 && events[2].hasVideo() && events[2].hasAudio(),
          "ordered publication owns copied callback data");
    check(events[3].kind == ListenerEventKind::FirstRemoteVideo && events[3].uid == 0,
          "UID-free decode callback never claims a verified peer frame");
    check(listener.takeEvents().empty(), "main thread drains once");
    check(listener.audioAllowed(), "published expected peer audio admitted independently of video");
    const auto audioEpoch = listener.audioEpoch();
    v->userVideoMute(o, 8, true, 1);
    check(listener.audioAllowed() && listener.audioEpoch() == audioEpoch, "camera mute does not mute peer audio");
    v->userAudioMute(o, 8, true, 2);
    check(!listener.audioAllowed() && listener.audioEpoch() != audioEpoch, "audio mute synchronously revokes copied PCM before worker polling");
    const auto mutedEpoch = listener.audioEpoch();
    v->userAudioMute(o, 8, false, 0);
    check(listener.audioAllowed() && listener.audioEpoch() != mutedEpoch, "unmute changes epoch so pre-mute queued PCM cannot return");
    const auto mutedEvents = listener.takeEvents();
    check(mutedEvents.size() == 3 && mutedEvents[1].kind == ListenerEventKind::UserAudioMute && mutedEvents[1].flag,
          "audio and video mute remain separate ordered copied events");
    listener.stop();
    v->userJoined(o, 8);
    check(listener.revoked() && listener.takeEvents().empty(), "stop flushes and disables queued callbacks");

    revocation([](auto *vt, auto *obj) { vt->userJoined(obj, 9); });
    revocation([](auto *vt, auto *obj) { vt->userOffline(obj, 8, true); });
    revocation([](auto *vt, auto *obj) { vt->userOffline2(obj, 8, 2); });
    revocation([](auto *vt, auto *obj) { vt->connectionLost(obj, -1); });
    revocation([](auto *vt, auto *obj) { vt->error(obj, -107); });
    revocation([](auto *vt, auto *obj) { vt->userUnpublished(obj, 9); });
    revocation([](auto *vt, auto *obj) { vt->userVideoMute(obj, 9, true, 1); });
    revocation([](auto *vt, auto *obj) { vt->userAudioMute(obj, 9, false, 0); });
    revocation([](auto *vt, auto *obj) { vt->left(obj); });
    revocation([](auto *vt, auto *obj) { vt->userPublished(obj, 8, nullptr); });
    NativeListener mediaChanges;
    check(mediaChanges.configurePeers(7, 8), "configure expected peer camera changes");
    std::array<uint8_t, 24> audioOnly{};
    audioOnly[1] = 1;
    table(mediaChanges)->userPublished(object(mediaChanges), 8, audioOnly.data());
    table(mediaChanges)->userUnpublished(object(mediaChanges), 8);
    check(!mediaChanges.audioAllowed(), "unpublish synchronously stops audio");
    table(mediaChanges)->userVideoMute(object(mediaChanges), 8, true, 1);
    audioOnly[0] = 1;
    table(mediaChanges)->userPublished(object(mediaChanges), 8, audioOnly.data());
    auto changes = mediaChanges.takeEvents();
    check(!mediaChanges.revoked() && changes.size() == 4 && !changes[0].hasVideo() && changes[3].hasVideo(),
          "expected peer audio-only and camera toggles remain recoverable without mutual publish waiting");
    revocation([](auto *vt, auto *obj) {
        std::array<uint8_t, 24> other{};
        other[0] = 1;
        vt->userPublished(obj, 9, other.data());
    });
    NativeListener overflow;
    check(overflow.configurePeers(7, 8), "configure overflow fixture");
    for (int i = 0; i != 65; ++i)
        table(overflow)->userJoined(object(overflow), 8);
    const auto failed = overflow.takeEvents();
    check(overflow.revoked() && failed.size() == 1 && failed[0].kind == ListenerEventKind::Overflow,
          "overflow revokes synchronously and drops all stale positive admission events");

    // Model the actual __Cr weak owner the SDK stores; a disposed listener
    // must not be resurrected, and its control stays until the SDK drops weak.
    Control *weak = nullptr;
    {
        auto owned = std::make_unique<NativeListener>();
        weak = owned->owner().control;
        InterlockedIncrement(&weak->weakOwners);
        check(weak->owners == 0 && weak->weakOwners == 1, "SDK weak ownership uses verified +16 counter");
    }
    check(weak->owners == -1 && weak->weakOwners == 0,
          "destroying owner disposes callback object while preserving external weak control");
    check(InterlockedCompareExchange(&weak->owners, 0, 0) == -1, "disposed listener cannot lock weak ownership");
    if (InterlockedExchangeAdd(&weak->weakOwners, -1) == 0)
        weak->vtable->deallocate(weak);
    std::puts("PASS: native listener ABI slots, worker-to-main queue, immediate UID revocation, owned PubInfo, __Cr "
              "weak cleanup (synthetic callbacks only)");
}
