#pragma once
#include "native-colive.hpp"
#include <obs.h>
#include <util/platform.h>

namespace livehime::nativecolive {
// OFFLINE PROBE ONLY. Native rtc-colive 1370 decodes this borrowed descriptor;
// 3740 checks uid (+20), audio index (+2c) and !video_only (+31) before passing
// the converted PCM to obs_source_output_audio. The source owns the callback
// target (first word of its public obs_obj_get_data shared holder). No native
// allocation crosses this boundary. Admission is restricted to the exact
// hashes in runtime-manifest.hpp and explicit offline IPC probes, never live sessions.
struct AudioProbeFrame {
    int64_t timestampMs;
    int32_t rate, channels;
    const int16_t *begin, *end, *capacity;
};
static_assert(sizeof(AudioProbeFrame) == 40 && offsetof(AudioProbeFrame, begin) == 16);
static_assert(sizeof(obs_source_frame) == 0xe0, "Pinned legacy source placeholder requires the OBS public frame ABI");
inline bool injectAudioProbe(HMODULE module, obs_source_t *source, uint64_t uid, int index, const int16_t *pcm, size_t frames, bool legacy = false)
{
    if (!module || !source || !pcm || !frames || frames > 960) return false;
    auto *holder = static_cast<void **>(obs_obj_get_data(source));
    if (!holder || !*holder) return false;
    const AudioProbeFrame audio{static_cast<int64_t>(os_gettime_ns() / 1000000), 48000, 1, pcm, pcm + frames, pcm + frames};
    // The pinned 5.15 counterpart 109c0 -> 1cb0 uses the same borrowed
    // timestamp/rate/channels/vector descriptor and the same UID/index gates.
    const auto receive = reinterpret_cast<void (*)(void *, uint64_t, const AudioProbeFrame *, int)>(reinterpret_cast<uint8_t *>(module) + (legacy ? 0x109c0 : 0x3740));
    receive(*holder, uid, &audio, index);
    return true;
}
}
