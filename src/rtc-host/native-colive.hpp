#pragma once

#include <windows.h>
#include <array>
#include <cstdint>
#include <cstring>

namespace livehime::nativecolive {
// The 8.15 factory boundary uses Chromium libc++ shared ownership. This is
// deliberately separate from the host compiler's std::shared_ptr ABI. Layout,
// consuming arguments and destruction are verified in this exact rtc-colive:
// factory 3da20, Create 38b10, control 394a0, release 6e120; the matching native
// caller is bililive 1f4b34a..1f4b3db. Only the pinned manifest may use this ABI.
struct Control;
struct ControlVtable {
    void (*destructor)(Control *, unsigned int);
    void (*dispose)(Control *);
    void *(*deleter)(Control *, const void *);
    void (*deallocate)(Control *);
};
struct Control {
    ControlVtable *vtable;
    volatile LONG owners;
    uint32_t padding;
    volatile LONG weakOwners;
};
static_assert(offsetof(Control, owners) == 8 && offsetof(Control, weakOwners) == 16);
struct Shared {
    void *object = nullptr;
    Control *control = nullptr;
    Shared() = default;
    Shared(const Shared &) = delete;
    Shared &operator=(const Shared &) = delete;
    ~Shared() { reset(); }
    void reset()
    {
        auto *owned = control;
        object = nullptr; control = nullptr;
        if (owned && InterlockedExchangeAdd(&owned->owners, -1) == 0) {
            owned->vtable->dispose(owned);
            if (InterlockedExchangeAdd(&owned->weakOwners, -1) == 0) owned->vtable->deallocate(owned);
        }
    }
};
static_assert(sizeof(Shared) == 16);

// Native 8.15 configuration: bililive 147b028..147b19f and
// 147b377..147b433, consumed by rtc-colive 19ef5..19f05 (size 0x1d0).
// The final device-report fields are C strings, not std::string objects.
struct alignas(8) Config {
    std::array<unsigned char, 0x1d0> bytes{};
    template<typename T> void set(size_t offset, T value) { std::memcpy(bytes.data() + offset, &value, sizeof(value)); }
    Config()
    {
        set<uint32_t>(4, 1); set<uint32_t>(0x14, 18); set<uint32_t>(0x18, 4);
        set<const char *>(0x30, "live_streaming");
        for (const size_t offset : {size_t(0x38), size_t(0x4c), size_t(0x4d), size_t(0x4e), size_t(0x4f), size_t(0x50), size_t(0x51),
             size_t(0x5a), size_t(0x5b), size_t(0x5c), size_t(0x5d), size_t(0x5e), size_t(0x5f), size_t(0x60), size_t(0x8a), size_t(0x1c8)}) set<uint8_t>(offset, 1);
        set<uint32_t>(0x6c, 1);
        const uint32_t timing[] = {2000, 5000, 1000, 50, 5};
        std::memcpy(bytes.data() + 0x98, timing, sizeof(timing));
        set<double>(0xb0, .15); set<double>(0xb8, .15);
        set<uint32_t>(0xc0, 800); set<uint32_t>(0xc4, 20); set<double>(0xc8, .2);
        set<uint32_t>(0xd0, 3); set<uint32_t>(0xd4, 30000); set<uint32_t>(0xd8, 1200); set<uint32_t>(0xdc, 20);
        set<double>(0xe0, .2); set<uint32_t>(0xe8, 3); set<uint32_t>(0xec, 30000);
        for (const size_t offset : {size_t(0x138), size_t(0x140), size_t(0x148), size_t(0x150), size_t(0x158),
             size_t(0x178), size_t(0x180), size_t(0x188), size_t(0x190), size_t(0x198), size_t(0x1a0), size_t(0x1a8), size_t(0x1b0), size_t(0x1b8), size_t(0x1c0)})
            set<const char *>(offset, "");
    }
};
static_assert(sizeof(Config) == 0x1d0);
struct Factory;
struct FactoryVtable {
    void (*destructor)(Factory *, unsigned int);
    Shared *(*create)(Factory *, Shared *result, Shared *consumedListener, const char *token, const char *cookie, const Config *config);
    Shared *(*controller)(Factory *, Shared *result);
    Shared *(*media)(Factory *, Shared *result);
};
struct Factory { FactoryVtable *vtable; };
inline bool initialize(HMODULE module, Shared &service, Shared &consumedListener, const char *initializationToken)
{
    if (!initializationToken || !*initializationToken) return false;
    using GetFactory = Factory *(*)();
    const auto getFactory = reinterpret_cast<GetFactory>(GetProcAddress(module, "GetColiveServiceFactory"));
    if (!getFactory) return false;
    auto *factory = getFactory();
    const Config config;
    // Direct server-granted token mode in Connect does not use this legacy
    // HTTP client's credentials (31280, context.useAccessToken == 1). No account
    // cookie or access credential is needed for local SDK construction.
    factory->vtable->create(factory, &service, &consumedListener, initializationToken, "", &config);
    // The actual native by-value argument owns and consumes this strong ref.
    consumedListener.object = nullptr; consumedListener.control = nullptr;
    return service.object && service.control;
}
inline bool initializeOffline(HMODULE module, Shared &service, Shared &listener)
{
    return initialize(module, service, listener, "offline-sdk-initialization");
}
inline bool initializeOffline(HMODULE module, Shared &service)
{
    Shared listener;
    return initializeOffline(module, service, listener);
}
} // namespace livehime::nativecolive
