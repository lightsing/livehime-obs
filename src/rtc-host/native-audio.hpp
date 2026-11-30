#pragma once
#include "native-colive.hpp"
#include <obs-module.h>
#include <atomic>

namespace livehime::nativecolive {
static_assert(offsetof(obs_output_info, create) == 0x18 && offsetof(obs_output_info, start) == 0x28 &&
              offsetof(obs_output_info, stop) == 0x30 && offsetof(obs_output_info, raw_audio) == 0x40);
inline bool audioOutputAdapted = false;
inline std::atomic<uint64_t> audioCallbackFrames = 0;
inline void (*officialAudioCallback)(void *, audio_data *) = nullptr;
inline void (*audioCallbackObserver)(const audio_data *) = nullptr;
inline void rawAudio(void *data, audio_data *frames)
{
    officialAudioCallback(data, frames);
    if (frames) audioCallbackFrames += frames->frames;
    if (audioCallbackObserver) audioCallbackObserver(frames);
}
// The pinned 8.15 registration at 24a0 builds a 0xe0-byte output table; the
// additional tail is zero, but OBS 33 rejects it before reading the common
// public OBS ABI prefix (sizeof(obs_output_info) == 0xc0). Register that same
// prefix against the current host ABI. All create/destroy/raw-audio ownership
// remains in the signed native module. 2840 -> 1730 constructs its own int16
// vector then consumes it via the media +30 slot; no host C++ container is
// passed across that boundary. This adapter is allowed only after manifest
// verification, and only when the official ID was not already registered.
inline bool registerAudioOutput(HMODULE module, void (*observer)(const audio_data *) = nullptr)
{
    if (!module) return false;
    const char *id = nullptr;
    for (size_t index = 0; obs_enum_output_types(index, &id); ++index)
        if (std::strcmp(id, "rtc_sp_colive_output") == 0) return true;
    auto *base = reinterpret_cast<uint8_t *>(module);
    obs_output_info info{};
    info.id = "rtc_sp_colive_output"; info.flags = OBS_OUTPUT_AUDIO;
    info.get_name = reinterpret_cast<decltype(info.get_name)>(base + 0x25c0);
    info.create = reinterpret_cast<decltype(info.create)>(base + 0x25d0);
    info.destroy = reinterpret_cast<decltype(info.destroy)>(base + 0x2770);
    info.start = reinterpret_cast<decltype(info.start)>(base + 0x27c0);
    info.stop = reinterpret_cast<decltype(info.stop)>(base + 0x2830);
    officialAudioCallback = reinterpret_cast<decltype(officialAudioCallback)>(base + 0x2840);
    audioCallbackObserver = observer;
    info.raw_audio = rawAudio;
    obs_register_output(&info);
    for (size_t index = 0; obs_enum_output_types(index, &id); ++index)
        if (std::strcmp(id, info.id) == 0) { audioOutputAdapted = true; return true; }
    return false;
}
}
