#pragma once

#include <chrono>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace livehime::nativecolive {
// Native 3d39b0..3d3a24 maps track mask 2 (video only) to context
// type 2 and report type table323da64[1] == 1; GetPubArg 3e4fbc
// independently confirms bit 1 is video and bit 0 is audio.
inline constexpr uint32_t VideoConnectType = 2;
inline constexpr uint32_t VideoReportType = 1;
namespace commandabi {
// bililive 1aed3e0 -> rtc-colive 43e00. Strings are pointer/length
// pairs, never the host standard library's string layout.
struct Context {
    uint64_t uid = 0;
    uint32_t type = 0, reportType = 0;
    uint64_t accountContext = 0;
    const char *channel = nullptr; uint64_t channelLength = 0;
    const char *accessToken = nullptr; uint64_t accessTokenLength = 0;
    uint8_t useAccessToken = 1;
    uint8_t padding[3]{};
    // bililive-only output resize hints (147fa5f..147facd), zero by
    // default in 1aed1f0. rtc-colive Connect31280 does not read these;
    // the helper configures actual dimensions through the media interface.
    uint32_t width = 0, height = 0, resolutionMode = 0;
    uint8_t engineFlag = 0;
    uint8_t tail[7]{};
};
static_assert(sizeof(Context) == 0x50 && offsetof(Context, accessToken) == 0x28 && offsetof(Context, useAccessToken) == 0x38);
// First word is native status (zero succeeds); the SDK message may contain
// credentials, so the adapter copies only these two numeric fields.
struct Completion { int32_t status, code; const char *message; uint64_t length; };
static_assert(sizeof(Completion) == 24);
struct Callback;
struct CallbackVtable {
    void (*destroy)(Callback *, unsigned int);
    void (*retain)(Callback *);
    void (*release)(Callback *);
    void (*complete)(Callback *, const Completion *);
};
struct Callback { CallbackVtable *vtable; };
struct Pub { std::array<uint8_t, 0xa8> bytes{}; };
struct Sub { uint64_t uid; std::array<uint8_t, 16> bytes{}; };
static_assert(sizeof(Pub) == 0xa8 && sizeof(Sub) == 24);
struct Controller;
struct Vtable {
    void *unused00[2];
    void (*join)(Controller *, Callback **consumed, const char *trace);
    void *unused18;
    bool (*leave)(Controller *, const char *trace);
    void *unused28[5];
    void (*connect)(Controller *, int role, const Context *, Callback **consumed, const char *trace);
    void (*publish)(Controller *, const Pub *, Callback **consumed, const char *trace);
    void *unused60[3];
    void (*subscribe)(Controller *, const Sub *, Callback **consumed, const char *trace);
};
struct Controller { Vtable *vtable; };
static_assert(offsetof(Vtable, connect) == 0x50 && offsetof(Vtable, publish) == 0x58 && offsetof(Vtable, subscribe) == 0x78);
} // namespace commandabi
// Only the exact, pinned 8.15 controller ABI may call this adapter. The owning
// worker keeps the factory Shared alive until all commands have returned.
struct CommandResult {
    int32_t status = 1;
    int32_t code = 0;
    bool timedOut = false;
    bool cancelled = false;
    bool succeeded() const { return status == 0 && !timedOut && !cancelled; }
};
class NativeCommands {
public:
    explicit NativeCommands(void *controller, std::chrono::milliseconds timeout = std::chrono::seconds(10));
    ~NativeCommands();
    NativeCommands(const NativeCommands &) = delete;
    NativeCommands &operator=(const NativeCommands &) = delete;
    CommandResult connect(uint64_t uid, const std::string &channel, const std::string &joinToken,
                          const std::string &trace, uint32_t type, uint32_t reportType);
    CommandResult join(const std::string &trace);
    CommandResult publishVideo(int width, int height, const std::string &trace, bool audio = false);
    CommandResult subscribeVideo(uint64_t expectedUid, const std::string &trace, bool audio = false, bool video = true);
    // Native LeaveChannel queues a request and has no completion callback.
    // It is valid during cancellation, before releasing the controller owner.
    void leave(const std::string &trace);
    // Thread safe. Wakes any bounded wait; callbacks arriving later are inert.
    void cancel();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace livehime::nativecolive
