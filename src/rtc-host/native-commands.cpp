#include "native-commands.hpp"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <mutex>

namespace livehime::nativecolive {
namespace {
using namespace commandabi;
struct Pending {
    std::mutex mutex;
    std::condition_variable ready;
    CommandResult result;
    bool done = false;
};
struct CompletionCallback : Callback {
    std::atomic<unsigned> references{2}; // one waiter, one consumed SDK argument
    std::shared_ptr<Pending> pending;
    static void destroy(Callback *base, unsigned int) { delete static_cast<CompletionCallback *>(base); }
    static void retain(Callback *base) { static_cast<CompletionCallback *>(base)->references.fetch_add(1, std::memory_order_relaxed); }
    static void release(Callback *base)
    {
        auto *self = static_cast<CompletionCallback *>(base);
        if (self->references.fetch_sub(1, std::memory_order_acq_rel) == 1) delete self;
    }
    static void complete(Callback *base, const Completion *result)
    {
        if (!result) return;
        const auto pending = static_cast<CompletionCallback *>(base)->pending;
        std::lock_guard lock(pending->mutex);
        if (pending->done) return;
        pending->result.status = result->status;
        pending->result.code = result->code;
        pending->done = true;
        pending->ready.notify_all();
    }
    explicit CompletionCallback(std::shared_ptr<Pending> state) : pending(std::move(state))
    {
        static CallbackVtable table{destroy, retain, release, complete};
        vtable = &table;
    }
};
bool text(const std::string &value) { return !value.empty() && value.find('\0') == std::string::npos; }
template<typename T> void put(Pub &pub, size_t offset, T value) { std::memcpy(pub.bytes.data() + offset, &value, sizeof(value)); }
}
struct NativeCommands::Impl {
    Controller *controller;
    std::chrono::milliseconds timeout;
    std::mutex operation, state;
    std::weak_ptr<Pending> pending;
    bool cancelled = false, connected = false, joined = false, left = false;
    uint64_t uid = 0;
    Impl(void *object, std::chrono::milliseconds limit) : controller(static_cast<Controller *>(object)), timeout(limit) {}
    CommandResult invoke(const std::function<void(Callback **)> &call)
    {
        const auto request = std::make_shared<Pending>();
        auto *callback = new CompletionCallback(request);
        {
            std::lock_guard lock(state);
            if (cancelled || !controller || !controller->vtable || left) {
                CommandResult result; result.cancelled = cancelled;
                CompletionCallback::release(callback); CompletionCallback::release(callback);
                return result;
            }
            pending = request;
            Callback *consumed = callback;
            // These native entries only queue work. Serializing their dispatch
            // with cancellation prevents a new publication after revocation.
            // Each retains queued copies then releases the consumed argument
            // before returning (309e0/33700/33f90/35e40).
            call(&consumed);
        }
        std::unique_lock lock(request->mutex);
        if (!request->ready.wait_for(lock, timeout, [&] { return request->done; })) {
            request->result.timedOut = true;
            request->done = true;
        }
        auto result = request->result;
        lock.unlock();
        CompletionCallback::release(callback);
        {
            std::lock_guard guard(state);
            pending.reset();
            if (result.timedOut) cancelled = true; // native outcome is unknown
            else if (cancelled) { result = {}; result.cancelled = true; }
        }
        return result;
    }
};
NativeCommands::NativeCommands(void *controller, std::chrono::milliseconds timeout)
    : impl_(std::make_unique<Impl>(controller, timeout > std::chrono::milliseconds::zero() ? timeout : std::chrono::milliseconds(1))) {}
NativeCommands::~NativeCommands() { cancel(); }
void NativeCommands::cancel()
{
    std::shared_ptr<Pending> pending;
    { std::lock_guard lock(impl_->state); impl_->cancelled = true; pending = impl_->pending.lock(); }
    if (pending) {
        std::lock_guard lock(pending->mutex);
        // Cancellation wins even if completion arrived just before shutdown.
        pending->result = {}; pending->result.cancelled = true; pending->done = true;
        pending->ready.notify_all();
    }
}
CommandResult NativeCommands::connect(uint64_t uid, const std::string &channel, const std::string &joinToken,
                                      const std::string &trace, uint32_t type, uint32_t reportType)
{
    std::lock_guard serial(impl_->operation);
    if (!uid || !text(channel) || !text(joinToken) || trace.find('\0') != std::string::npos || impl_->connected) return {};
    Context context;
    context.uid = uid; context.type = type; context.reportType = reportType;
    context.channel = channel.data(); context.channelLength = channel.size();
    context.accessToken = joinToken.data(); context.accessTokenLength = joinToken.size();
    const auto result = impl_->invoke([&](Callback **callback) {
        impl_->controller->vtable->connect(impl_->controller, 0, &context, callback, trace.c_str());
    });
    impl_->connected = result.succeeded();
    if (impl_->connected) impl_->uid = uid;
    return result;
}
CommandResult NativeCommands::join(const std::string &trace)
{
    std::lock_guard serial(impl_->operation);
    if (!impl_->connected || impl_->joined || trace.find('\0') != std::string::npos) return {};
    const auto result = impl_->invoke([&](Callback **callback) { impl_->controller->vtable->join(impl_->controller, callback, trace.c_str()); });
    impl_->joined = result.succeeded();
    return result;
}
CommandResult NativeCommands::publishVideo(int width, int height, const std::string &trace, bool audio)
{
    std::lock_guard serial(impl_->operation);
    if (!impl_->joined || width < 64 || height < 64 || width > 1920 || height > 1920 || width % 4 || height % 2 ||
        int64_t(width) * height > 2073600 || trace.find('\0') != std::string::npos) return {};
    // Official single-track PubArg construction: bililive 40c67d..40c722,
    // GetColivePubArg 3e4f80. Resolution belongs to media initialization.
    Pub pub;
    pub.bytes[0] = audio ? 1 : 0; // GetColivePubArg 3e4fc4..3e4fc8, track-mask bit 0.
    pub.bytes[1] = 1; put<uint64_t>(pub, 4, 1);
    pub.bytes[0x10] = pub.bytes[0x11] = 1; // have_video; independent have_audio at byte 0
    for (const size_t base : {size_t(0x20), size_t(0x40), size_t(0x60)}) {
        pub.bytes[base] = 1; put<double>(pub, base + 8, 1.0);
        put<int64_t>(pub, base + 16, 1); put<int64_t>(pub, base + 24, 1);
    }
    return impl_->invoke([&](Callback **callback) { impl_->controller->vtable->publish(impl_->controller, &pub, callback, trace.c_str()); });
}
CommandResult NativeCommands::subscribeVideo(uint64_t expectedUid, const std::string &trace, bool audio, bool video)
{
    std::lock_guard serial(impl_->operation);
    if (!impl_->joined || !expectedUid || expectedUid == impl_->uid || trace.find('\0') != std::string::npos) return {};
    // Official manual SetSub builder/logs: bililive 3e2217..3e234f.
    // The logged muted booleans are inverted by XOR at 3e22af/3e22b3
    // before +10/+11 are stored. Video/audio subscription and enable flags
    // occupy separate bytes; camera mute must preserve the audio pair.
    // Both native layer selectors default to -1.
    Sub sub{expectedUid};
    sub.bytes[0] = video ? 1 : 0; sub.bytes[1] = audio ? 1 : 0;
    sub.bytes[2] = video ? 1 : 0;
    sub.bytes[3] = audio ? 1 : 0;
    const int32_t allLayers = -1;
    std::memcpy(sub.bytes.data() + 4, &allLayers, sizeof(allLayers));
    std::memcpy(sub.bytes.data() + 8, &allLayers, sizeof(allLayers));
    return impl_->invoke([&](Callback **callback) { impl_->controller->vtable->subscribe(impl_->controller, &sub, callback, trace.c_str()); });
}
void NativeCommands::leave(const std::string &trace)
{
    cancel();
    std::lock_guard serial(impl_->operation);
    if (impl_->left || !impl_->controller || !impl_->controller->vtable || trace.find('\0') != std::string::npos) return;
    impl_->left = true;
    impl_->controller->vtable->leave(impl_->controller, trace.c_str());
}
} // namespace livehime::nativecolive
