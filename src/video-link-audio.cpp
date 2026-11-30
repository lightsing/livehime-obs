#include "video-link-audio.hpp"

#include <obs.h>
#include <media-io/audio-resampler.h>
#include <util/platform.h>
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <cmath>
#include <deque>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace livehime {
namespace {
constexpr const char *PeerId = "livehime_video_link_peer_audio";
constexpr int PacketBytes = 960 * 2;
constexpr size_t MaxPendingPackets = 5;
std::mutex ownedMutex;
std::set<std::string> ownedSources;
const char *peerName(void *) { return "哔哩哔哩连麦 · 对方声音"; }
void *createPeer(obs_data_t *, obs_source_t *source) { return source; }
void destroyPeer(void *) {}
bool isMicrophone(obs_source_t *source)
{
    return source && !obs_source_removed(source) &&
           std::strcmp(obs_source_get_unversioned_id(source), "wasapi_input_capture") == 0 &&
           (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) != 0;
}
bool canCapture(obs_source_t *source)
{
    return isMicrophone(source) && obs_source_enabled(source) && !obs_source_muted(source);
}
}

struct VideoLinkAudio::Impl {
    mutable std::mutex mutex;
    // Switching waits for an in-flight send, then invalidates queued packets.
    std::mutex dispatch;
    std::condition_variable wake;
    std::thread worker;
    std::deque<Packet> pending;
    QByteArray partial;
    std::function<void(Packet)> sink;
    obs_source_t *microphone = nullptr;
    obs_source_t *peer = nullptr;
    audio_resampler_t *resampler = nullptr;
    uint32_t captureRate = 0;
    speaker_layout captureSpeakers = SPEAKERS_UNKNOWN;
    quint64 revision = 0;
    bool running = false;
    bool sceneCallback = false;
    bool microphoneMuted = false;
    float microphoneGain = 1.0f;
    QString error;
    uint64_t nextRemoteTimestamp = 0;

    void resetCapture()
    {
        pending.clear();
        partial.clear();
        audio_resampler_destroy(resampler);
        resampler = nullptr;
        captureRate = 0;
        captureSpeakers = SPEAKERS_UNKNOWN;
    }

    static void microphoneChanged(void *context, calldata_t *)
    {
        auto *self = static_cast<Impl *>(context);
        std::lock_guard lock(self->mutex);
        ++self->revision;
        self->resetCapture();
        if (!isMicrophone(self->microphone))
            self->error = QStringLiteral("所选 OBS 麦克风已被移除，请重新选择音频输入采集源。");
    }

    static void microphoneVolume(void *context, calldata_t *data)
    {
        auto *self = static_cast<Impl *>(context);
        std::lock_guard lock(self->mutex);
        self->microphoneGain = float(calldata_float(data, "volume"));
        ++self->revision;
        self->resetCapture();
    }

    static void capture(void *context, obs_source_t *source, const audio_data *audio, bool muted)
    {
        auto *self = static_cast<Impl *>(context);
        std::lock_guard lock(self->mutex);
        if (!self->running || source != self->microphone) return;
        if (muted || !canCapture(source) || !(self->microphoneGain > 0)) {
            self->microphoneMuted = true;
            ++self->revision;
            self->resetCapture();
            return;
        }
        self->microphoneMuted = false;
        if (!audio || !audio->frames || audio->frames > 32768) return;
        obs_audio_info info{};
        if (!obs_get_audio_info(&info)) return;
        if (self->resampler && (self->captureRate != info.samples_per_sec || self->captureSpeakers != info.speakers)) {
            ++self->revision;
            self->resetCapture();
        }
        if (!self->resampler) {
            const resample_info input{info.samples_per_sec, AUDIO_FORMAT_FLOAT_PLANAR, info.speakers};
            const resample_info output{48000, AUDIO_FORMAT_FLOAT, SPEAKERS_MONO};
            self->resampler = audio_resampler_create(&output, &input);
            if (!self->resampler) {
                self->error = QStringLiteral("无法转换所选麦克风的音频格式，请重新选择麦克风。");
                return;
            }
            self->captureRate = info.samples_per_sec;
            self->captureSpeakers = info.speakers;
        }
        uint8_t *output[MAX_AV_PLANES]{};
        uint32_t frames = 0;
        uint64_t offset = 0;
        const uint8_t *input[MAX_AV_PLANES]{};
        for (size_t i = 0; i < MAX_AV_PLANES; ++i) input[i] = audio->data[i];
        if (!audio_resampler_resample(self->resampler, output, &frames, &offset, input, audio->frames) ||
            !output[0] || frames > 65536) return;
        // Source capture callbacks precede its fader. Apply that gain exactly
        // once, before S16 clipping, then write explicit little-endian samples.
        const auto *samples = reinterpret_cast<const float *>(output[0]);
        QByteArray converted(int(frames * 2), Qt::Uninitialized);
        for (uint32_t i = 0; i < frames; ++i) {
            const float value = samples[i] * self->microphoneGain;
            const int16_t sample = std::isfinite(value)
                ? int16_t(std::lround(std::clamp(value, -1.0f, 1.0f) * 32767.0f)) : 0;
            converted[int(i * 2)] = char(uint16_t(sample) & 0xff);
            converted[int(i * 2 + 1)] = char(uint16_t(sample) >> 8);
        }
        self->partial.append(converted);
        while (self->partial.size() >= PacketBytes) {
            if (self->pending.size() == MaxPendingPackets) self->pending.pop_front();
            self->pending.push_back({self->partial.first(PacketBytes), self->revision});
            self->partial.remove(0, PacketBytes);
        }
        self->wake.notify_one();
    }

    void deliver()
    {
        for (;;) {
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [this] { return !running || !pending.empty(); });
                if (!running) return;
            }
            std::lock_guard sending(dispatch);
            Packet packet;
            std::function<void(Packet)> callback;
            {
                std::lock_guard lock(mutex);
                if (!running) return;
                if (!canCapture(microphone) || microphoneMuted || !(microphoneGain > 0)) {
                    resetCapture();
                    continue;
                }
                if (pending.empty()) continue;
                packet = std::move(pending.front());
                pending.pop_front();
                if (packet.revision != revision) continue;
                callback = sink;
            }
            try { callback(std::move(packet)); }
            catch (...) {
                std::lock_guard lock(mutex);
                error = QStringLiteral("连麦麦克风发送失败，请断开后重连。");
                pending.clear();
            }
        }
    }

    static bool removeItem(obs_scene_t *, obs_sceneitem_t *item, void *context)
    {
        if (obs_sceneitem_get_source(item) == context) obs_sceneitem_remove(item);
        return true;
    }
    static bool findItem(obs_scene_t *, obs_sceneitem_t *item, void *context)
    {
        auto *args = static_cast<std::pair<obs_source_t *, bool> *>(context);
        if (obs_sceneitem_get_source(item) == args->first) args->second = true;
        return !args->second;
    }
    static bool attachScene(void *context, obs_source_t *source)
    {
        auto *self = static_cast<Impl *>(context);
        auto *scene = obs_scene_from_source(source);
        if (!scene || !self->peer || obs_source_removed(source)) return true;
        obs_scene_atomic_update(scene, [](void *peer, obs_scene_t *scene) {
            std::pair<obs_source_t *, bool> found{static_cast<obs_source_t *>(peer), false};
            obs_scene_enum_items(scene, findItem, &found);
            if (!found.second) obs_scene_add(scene, found.first);
        }, self->peer);
        return true;
    }
    static bool detachScene(void *context, obs_source_t *source)
    {
        if (auto *scene = obs_scene_from_source(source))
            obs_scene_enum_items(scene, removeItem, context);
        return true;
    }
    static void sceneCreated(void *context, calldata_t *data)
    {
        attachScene(context, static_cast<obs_source_t *>(calldata_ptr(data, "source")));
    }
};

VideoLinkAudio::VideoLinkAudio() : d(std::make_unique<Impl>()) {}
VideoLinkAudio::~VideoLinkAudio() { stop(); }

void VideoLinkAudio::registerSource()
{
    obs_source_info info{};
    info.id = PeerId;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE | OBS_SOURCE_CAP_DISABLED;
    info.get_name = peerName;
    info.create = createPeer;
    info.destroy = destroyPeer;
    obs_register_source(&info);
}

void VideoLinkAudio::removeStaleSources()
{
    std::vector<obs_source_t *> stale;
    obs_enum_sources([](void *context, obs_source_t *source) {
        if (std::strcmp(obs_source_get_unversioned_id(source), PeerId) != 0) return true;
        std::lock_guard lock(ownedMutex);
        if (!ownedSources.contains(obs_source_get_uuid(source)))
            static_cast<std::vector<obs_source_t *> *>(context)->push_back(obs_source_get_ref(source));
        return true;
    }, &stale);
    for (auto *source : stale) {
        obs_enum_scenes(Impl::detachScene, source);
        obs_source_remove(source);
        obs_source_release(source);
    }
}

QVector<VideoLinkAudio::Microphone> VideoLinkAudio::microphones()
{
    QVector<Microphone> result;
    obs_enum_sources([](void *context, obs_source_t *source) {
        if (isMicrophone(source)) static_cast<QVector<Microphone> *>(context)->push_back(
            {QString::fromUtf8(obs_source_get_uuid(source)), QString::fromUtf8(obs_source_get_name(source))});
        return true;
    }, &result);
    std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
        return a.label == b.label ? a.uuid < b.uuid : a.label < b.label;
    });
    return result;
}

bool VideoLinkAudio::start(QString uuid, std::function<void(Packet)> send)
{
    stop();
    if (!send || !obs_get_audio()) {
        std::lock_guard lock(d->mutex);
        d->error = QStringLiteral("OBS 音频尚未就绪，请检查音频设置。");
        return false;
    }
    d->peer = obs_source_create(PeerId, peerName(nullptr), nullptr, nullptr);
    if (!d->peer) return false;
    {
        std::lock_guard lock(ownedMutex);
        ownedSources.insert(obs_source_get_uuid(d->peer));
    }
    // Only the owned source is configured. User devices and monitor selection
    // remain under OBS control. Monitoring is enabled only on a real OBS host.
    obs_source_set_audio_mixers(d->peer, 0x3f);
#ifndef LIVEHIME_AUDIO_OFFLINE_TEST
    if (obs_audio_monitoring_available()) obs_source_set_monitoring_enabled(d->peer, true);
#endif
    obs_source_inc_active(d->peer);
    signal_handler_connect(obs_get_signal_handler(), "source_create", Impl::sceneCreated, d.get());
    d->sceneCallback = true;
    obs_enum_scenes(Impl::attachScene, d.get());
    {
        std::lock_guard lock(d->mutex);
        d->sink = std::move(send);
        d->running = true;
        d->error.clear();
    }
    if (!selectMicrophone(std::move(uuid))) { stop(); return false; }
    try { d->worker = std::thread([impl = d.get()] { impl->deliver(); }); }
    catch (...) { stop(); return false; }
    return true;
}

bool VideoLinkAudio::selectMicrophone(QString uuid)
{
    std::lock_guard sending(d->dispatch);
    obs_source_t *previous;
    {
        std::lock_guard lock(d->mutex);
        ++d->revision;
        previous = d->microphone;
        d->microphone = nullptr;
        d->microphoneMuted = false;
        d->resetCapture();
    }
    if (previous) {
        auto *handler = obs_source_get_signal_handler(previous);
        for (const auto *name : {"mute", "enable", "remove", "push_to_mute_changed", "push_to_talk_changed"})
            signal_handler_disconnect(handler, name, Impl::microphoneChanged, d.get());
        signal_handler_disconnect(handler, "volume", Impl::microphoneVolume, d.get());
        obs_source_remove_audio_capture_callback(previous, Impl::capture, d.get());
        obs_source_dec_active(previous);
        obs_source_release(previous);
    }
    if (uuid.isEmpty()) return true;
    auto *source = obs_get_source_by_uuid(uuid.toUtf8().constData());
    if (!isMicrophone(source)) {
        obs_source_release(source);
        std::lock_guard lock(d->mutex);
        d->error = QStringLiteral("所选 OBS 麦克风已被移除，请重新选择音频输入采集源。");
        return false;
    }
    {
        std::lock_guard lock(d->mutex);
        if (!d->running) { obs_source_release(source); return false; }
        d->microphone = source;
        d->microphoneGain = obs_source_get_volume(source);
        d->error.clear();
    }
    auto *handler = obs_source_get_signal_handler(source);
    for (const auto *name : {"mute", "enable", "remove", "push_to_mute_changed", "push_to_talk_changed"})
        signal_handler_connect(handler, name, Impl::microphoneChanged, d.get());
    signal_handler_connect(handler, "volume", Impl::microphoneVolume, d.get());
    obs_source_add_audio_capture_callback(source, Impl::capture, d.get());
    // WASAPI input capture sleeps when all its scenes are inactive. Hold only
    // an activation reference, without adding the microphone to Program.
    obs_source_inc_active(source);
    return true;
}

void VideoLinkAudio::stop()
{
    {
        std::lock_guard sending(d->dispatch);
        std::lock_guard lock(d->mutex);
        d->running = false;
        ++d->revision;
        d->resetCapture();
    }
    d->wake.notify_one();
    if (d->worker.joinable()) d->worker.join();
    selectMicrophone({});
    if (d->sceneCallback) {
        signal_handler_disconnect(obs_get_signal_handler(), "source_create", Impl::sceneCreated, d.get());
        d->sceneCallback = false;
    }
    if (d->peer) {
        obs_enum_scenes(Impl::detachScene, d->peer);
        obs_source_dec_active(d->peer);
        {
            std::lock_guard lock(ownedMutex);
            ownedSources.erase(obs_source_get_uuid(d->peer));
        }
        obs_source_remove(d->peer);
        obs_source_release(d->peer);
        d->peer = nullptr;
    }
    d->nextRemoteTimestamp = 0;
    std::lock_guard lock(d->mutex);
    d->sink = {};
}

void VideoLinkAudio::setRemotePcm(QByteArray pcm)
{
    if (!d->peer || pcm.isEmpty() || pcm.size() > PacketBytes || pcm.size() % 2 ||
        obs_source_removed(d->peer)) return;
    obs_source_audio audio{};
    audio.data[0] = reinterpret_cast<const uint8_t *>(pcm.constData());
    audio.frames = uint32_t(pcm.size() / 2);
    audio.speakers = SPEAKERS_MONO;
    audio.format = AUDIO_FORMAT_16BIT;
    audio.samples_per_sec = 48000;
    const auto now = os_gettime_ns();
    // Preserve packet cadence, but never buffer an unbounded peer backlog.
    if (!d->nextRemoteTimestamp || d->nextRemoteTimestamp + 100000000 < now ||
        d->nextRemoteTimestamp > now + 100000000) d->nextRemoteTimestamp = now;
    audio.timestamp = d->nextRemoteTimestamp;
    d->nextRemoteTimestamp += uint64_t(audio.frames) * 1000000000 / 48000;
    obs_source_output_audio(d->peer, &audio);
}

QString VideoLinkAudio::lastError() const { std::lock_guard lock(d->mutex); return d->error; }
quint64 VideoLinkAudio::captureRevision() const { std::lock_guard lock(d->mutex); return d->revision; }
QString VideoLinkAudio::remoteSourceUuid() const
{ return d->peer ? QString::fromUtf8(obs_source_get_uuid(d->peer)) : QString{}; }
} // namespace livehime
