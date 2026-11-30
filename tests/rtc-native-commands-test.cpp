#include "rtc-host/native-commands.hpp"
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include <vector>
using namespace livehime::nativecolive;
using namespace livehime::nativecolive::commandabi;
using namespace std::chrono_literals;
namespace {
void check(bool ok, const char *why) { if (!ok) { std::fprintf(stderr, "%s\n", why); std::exit(1); } }
struct Mock : Controller {
    Vtable table{};
    std::vector<int> calls;
    Context context;
    std::string channel, token, trace;
    Pub pub;
    Sub sub{};
    int failure = 0;
    bool defer = false;
    Callback *delayed = nullptr;
    std::mutex mutex;
    std::condition_variable ready;
    Mock()
    {
        vtable = &table;
        table.connect = [](Controller *base, int role, const Context *ctx, Callback **cb, const char *trace) {
            auto &self = *static_cast<Mock *>(base); check(role == 0, "official broadcaster role is zero");
            self.context = *ctx; self.channel.assign(ctx->channel, ctx->channelLength);
            self.token.assign(ctx->accessToken, ctx->accessTokenLength); self.trace = trace;
            self.calls.push_back(0x50); self.complete(cb);
        };
        table.join = [](Controller *base, Callback **cb, const char *) { auto &s = *static_cast<Mock *>(base); s.calls.push_back(0x10); s.complete(cb); };
        table.publish = [](Controller *base, const Pub *pub, Callback **cb, const char *) { auto &s = *static_cast<Mock *>(base); s.pub = *pub; s.calls.push_back(0x58); s.complete(cb); };
        table.subscribe = [](Controller *base, const Sub *sub, Callback **cb, const char *) { auto &s = *static_cast<Mock *>(base); s.sub = *sub; s.calls.push_back(0x78); s.complete(cb); };
        table.leave = [](Controller *base, const char *) { static_cast<Mock *>(base)->calls.push_back(0x20); return true; };
    }
    void complete(Callback **input)
    {
        auto *callback = *input;
        if (defer) {
            callback->vtable->retain(callback);
            { std::lock_guard lock(mutex); delayed = callback; }
            ready.notify_all();
        } else {
            const Completion result{failure ? 1 : 0, failure, "secret ignored", 14};
            callback->vtable->complete(callback, &result);
        }
        callback->vtable->release(callback); // native ABI consumes input
    }
    void waitPending() { std::unique_lock lock(mutex); check(ready.wait_for(lock, 2s, [&] { return delayed; }), "pending SDK callback received"); }
    void finishDelayed()
    {
        Callback *cb; { std::lock_guard lock(mutex); cb = delayed; delayed = nullptr; }
        check(cb, "retained callback survives cancellation and owner destruction");
        const Completion success{0, 0, nullptr, 0};
        cb->vtable->complete(cb, &success); cb->vtable->complete(cb, &success);
        cb->vtable->release(cb);
    }
};
}
int main()
{
    static_assert(VideoConnectType == 2 && VideoReportType == 1);
    Mock sdk;
    NativeCommands command(&sdk, 100ms);
    check(!command.join("").succeeded() && !command.publishVideo(1280,720,"").succeeded(), "no publication before connect and join");
    check(!command.connect(0,"room","token","trace",0,0).succeeded() && sdk.calls.empty(), "invalid identity makes no SDK call");
    check(command.connect(7,"owned-channel","private-join-token","trace-only",3,2).succeeded(), "connect callback acknowledged");
    check(sdk.channel == "owned-channel" && sdk.token == "private-join-token" && sdk.trace == "trace-only" &&
        sdk.context.uid == 7 && sdk.context.useAccessToken == 1 && sdk.context.type == 3 && sdk.context.reportType == 2 &&
        sdk.context.accountContext == 0 && sdk.context.resolutionMode == 0, "exact native context packing and token path");
    check(command.join("trace").succeeded() && command.publishVideo(720,1280,"trace").succeeded(), "connect then native JoinChannel then SetPub");
    Pub expected;
    expected.bytes[1] = expected.bytes[0x10] = expected.bytes[0x11] = 1;
    const uint64_t one = 1; std::memcpy(expected.bytes.data()+4,&one,8);
    for (const size_t base : {size_t(0x20),size_t(0x40),size_t(0x60)}) {
        expected.bytes[base] = 1; const double ratio = 1; std::memcpy(expected.bytes.data()+base+8,&ratio,8);
        std::memcpy(expected.bytes.data()+base+16,&one,8); std::memcpy(expected.bytes.data()+base+24,&one,8);
    }
    check(sdk.pub.bytes == expected.bytes, "official complete single-track Pub vector: no audio, no compiler poison/padding");
    check(command.subscribeVideo(8,"trace").succeeded() && sdk.sub.uid == 8 && sdk.sub.bytes[0] == 1 && sdk.sub.bytes[1] == 0 &&
        sdk.sub.bytes[2] == 1 && sdk.sub.bytes[3] == 0, "only explicitly expected peer unmuted video is subscribed; audio disabled and muted");
    check(!command.publishVideo(1920,1920,"").succeeded() && !command.subscribeVideo(0,"").succeeded() &&
        !command.subscribeVideo(7,"").succeeded(), "invalid media and own UID subscription rejected locally");
    command.leave("end"); command.leave("end");
    check(sdk.calls == std::vector<int>({0x50,0x10,0x58,0x78,0x20}), "native sequence and idempotent leave");
    Mock denied; denied.failure = -104;
    NativeCommands rejected(&denied,100ms);
    const auto denial = rejected.connect(7,"room","token","trace",0,0);
    check(!denial.succeeded() && denial.code == -104 && !rejected.join("").succeeded() && denied.calls.size() == 1, "rejected Connect cannot join or publish");
    Mock late; late.defer = true;
    {
        NativeCommands timeout(&late,5ms);
        const auto result = timeout.connect(7,"room","token","trace",0,0);
        check(result.timedOut && !result.succeeded(), "SDK silence is bounded");
        check(!timeout.connect(7,"room","token","retry",0,0).succeeded() && late.calls.size() == 1,
            "unknown Connect timeout requires controller cleanup, not another join");
    }
    late.finishDelayed();
    Mock cancellation; cancellation.defer = true;
    NativeCommands cancelled(&cancellation,10s);
    auto worker = std::async(std::launch::async,[&] { return cancelled.connect(7,"room","token","trace",0,0); });
    cancellation.waitPending(); cancelled.cancel();
    check(worker.wait_for(200ms) == std::future_status::ready && worker.get().cancelled, "concurrent exit wakes pending callback wait");
    cancelled.leave("shutdown");
    cancellation.finishDelayed();
    check(!cancelled.join("").succeeded() && cancellation.calls.size() == 2, "late duplicate callback cannot revive cancelled controller");
    std::puts("native RTC command ABI and lifecycle passed");
}
