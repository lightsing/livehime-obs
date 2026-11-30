#pragma once
#include "native-colive.hpp"
#include <obs.h>
#include <atomic>

namespace livehime::nativecolive {
// Native OnDetourFrame boundary, matching bililive 1f4fd9b..1f50286
// and rtc-colive media slot +0x20 / 1e4f0. This is a distinct descriptor
// from obs_source_frame; I420 planes are borrowed for the synchronous call.
struct Plane { const uint8_t *data = nullptr; uint32_t stride = 0; uint32_t reserved = 0; };
struct VideoFrame {
    int64_t timestampMs = -1;
    uint32_t width = 0, height = 0;
    Plane planes[4];
    uint64_t reserved = 0;
    int32_t pixelFormat = 0;
    uint32_t color = 0x01010101;
    uint32_t peak[2]{};
    float chromaticities[8]{.68f, .32f, .265f, .69f, .15f, .06f, .3127f, .329f};
    float maximumLuminance = 0, minimumLuminance = .0001f;
};
static_assert(sizeof(VideoFrame) == 0x90 && offsetof(VideoFrame, planes) == 0x10 &&
    offsetof(VideoFrame, pixelFormat) == 0x58 && offsetof(VideoFrame, chromaticities) == 0x68);
struct BitrateConfig {
    int32_t minimum = 600, initial = 1500, maximum = 2000, audio = 96;
    uint8_t flag = 0;
    uint8_t padding[3]{};
};
static_assert(sizeof(BitrateConfig) == 20);
inline bool configureBitrate(void *media)
{
    if (!media) return false;
    // Exact native defaults: rtc-colive 39316..39324 / data 197100;
    // SDK 5e0b0..5e60c validates these bitrate fields, independent of pixels.
    const BitrateConfig config;
    auto **table = *static_cast<void ***>(media);
    const auto set = reinterpret_cast<bool (*)(void *, const BitrateConfig *)>(table[1]);
    if (!set(media, &config)) return false;
    BitrateConfig actual{};
    const auto get = reinterpret_cast<void (*)(void *, BitrateConfig *)>(table[2]); get(media, &actual);
    return std::memcmp(&config, &actual, sizeof(config)) == 0;
}
inline void dispatchI420(void *media, const video_data *data, uint32_t width, uint32_t height)
{
    if (!media || !data || !data->data[0] || !data->data[1] || !data->data[2]) return;
    auto **table = *static_cast<void ***>(media);
    VideoFrame frame;
    const auto clock = reinterpret_cast<bool (*)(void *, int64_t *)>(table[8]);
    if (!clock(media, &frame.timestampMs)) frame.timestampMs = -1;
    frame.width = width; frame.height = height;
    for (size_t index = 0; index < 3; ++index) frame.planes[index] = {data->data[index], data->linesize[index], 0};
    frame.maximumLuminance = obs_get_video_hdr_nominal_peak_level();
    frame.peak[0] = frame.peak[1] = static_cast<uint32_t>(frame.maximumLuminance);
    const auto push = reinterpret_cast<void (*)(void *, const VideoFrame *)>(table[4]);
    push(media, &frame);
}
inline bool getMedia(HMODULE module, Shared &media)
{
    using GetFactory = Factory *(*)();
    const auto getFactory = reinterpret_cast<GetFactory>(GetProcAddress(module, "GetColiveServiceFactory"));
    if (!getFactory) return false;
    auto *factory = getFactory();
    factory->vtable->media(factory, &media);
    return media.object && media.control;
}
} // namespace livehime::nativecolive
