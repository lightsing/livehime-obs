// Synthetic libobs sources impersonate the WASAPI input type for identity
// checks. No WASAPI module, audio input device, monitor device or network opens.
#include "video-link-audio.hpp"
#include <obs.h>
#include <util/platform.h>
#include <QCoreApplication>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
namespace {
int failures = 0;
void check(bool ok, const char *message) { if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; } }
const char *fixtureName(void *) { return "Synthetic audio"; }
void *fixtureCreate(obs_data_t *, obs_source_t *source) { return source; }
void fixtureDestroy(void *) {}
void fixture(const char *id)
{
    obs_source_info info{};
    info.id = id; info.type = OBS_SOURCE_TYPE_INPUT; info.output_flags = OBS_SOURCE_AUDIO;
    info.get_name = fixtureName; info.create = fixtureCreate; info.destroy = fixtureDestroy;
    obs_register_source(&info);
}
void emitAudio(obs_source_t *source, float value, int blocks = 1)
{
    std::vector<float> left(441, value), right(441, value);
    static uint64_t timestamp = 0;
    for (int i = 0; i < blocks; ++i) {
        obs_source_audio audio{};
        audio.data[0] = reinterpret_cast<const uint8_t *>(left.data());
        audio.data[1] = reinterpret_cast<const uint8_t *>(right.data());
        audio.frames = 441; audio.samples_per_sec = 44100;
        audio.format = AUDIO_FORMAT_FLOAT_PLANAR; audio.speakers = SPEAKERS_STEREO;
        timestamp = std::max(timestamp, os_gettime_ns());
        audio.timestamp = timestamp; timestamp += 10000000;
        obs_source_output_audio(source, &audio);
    }
}
int itemCount(obs_scene_t *scene, obs_source_t *source)
{
    std::pair<obs_source_t *, int> args{source, 0};
    obs_scene_enum_items(scene, [](obs_scene_t *, obs_sceneitem_t *item, void *context) {
        auto *p = static_cast<std::pair<obs_source_t *, int> *>(context);
        if (obs_sceneitem_get_source(item) == p->first) ++p->second;
        return true;
    }, &args);
    return args.second;
}
struct Received {
    std::mutex mutex;
    std::vector<livehime::VideoLinkAudio::Packet> packets;
    void add(livehime::VideoLinkAudio::Packet packet) { std::lock_guard lock(mutex); packets.push_back(std::move(packet)); }
    size_t count() { std::lock_guard lock(mutex); return packets.size(); }
    void clear() { std::lock_guard lock(mutex); packets.clear(); }
    bool sign(bool positive)
    {
        std::lock_guard lock(mutex);
        for (const auto &packet : packets) {
            if (packet.pcm.isEmpty() || packet.pcm.size() > 1920 || packet.pcm.size() % 2) return false;
            for (int i = 0; i < packet.pcm.size(); i += 2) {
                const auto sample = int16_t(uint16_t(uint8_t(packet.pcm[i])) |
                                           uint16_t(uint8_t(packet.pcm[i + 1])) << 8);
                if (positive ? sample <= 1000 : sample >= -1000) return false;
            }
        }
        return !packets.empty();
    }
    double amplitude()
    {
        std::lock_guard lock(mutex);
        double total = 0; int count = 0;
        for (const auto &packet : packets) for (int i = 0; i < packet.pcm.size(); i += 2) {
            const auto sample = int16_t(uint16_t(uint8_t(packet.pcm[i])) |
                                       uint16_t(uint8_t(packet.pcm[i + 1])) << 8);
            total += std::abs(int(sample)); ++count;
        }
        return count ? total / count : 0;
    }
};
struct Mixed {
    std::mutex mutex;
    float peak = 0;
    static void capture(void *context, size_t, audio_data *audio)
    {
        auto *self = static_cast<Mixed *>(context);
        std::lock_guard lock(self->mutex);
        const auto *samples = reinterpret_cast<const float *>(audio->data[0]);
        for (uint32_t i = 0; samples && i < audio->frames; ++i)
            self->peak = std::max(self->peak, std::abs(samples[i]));
    }
    float take() { std::lock_guard lock(mutex); const auto value = peak; peak = 0; return value; }
};
void settle() { std::this_thread::sleep_for(100ms); }
}
int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    if (argc < 3 || !obs_startup("en-US", nullptr, nullptr)) return 77;
    const auto dataPath = QByteArray(argv[1]) + '/';
    obs_add_data_path(dataPath.constData());
    obs_audio_info audio{44100, SPEAKERS_STEREO};
    if (!obs_reset_audio(&audio)) { obs_shutdown(); return 77; }
    obs_video_info video{};
    video.graphics_module = argv[2]; video.fps_num = 30; video.fps_den = 1;
    video.base_width = video.output_width = 320; video.base_height = video.output_height = 180;
    video.output_format = VIDEO_FORMAT_NV12; video.colorspace = VIDEO_CS_709;
    video.range = VIDEO_RANGE_PARTIAL; video.scale_type = OBS_SCALE_BILINEAR;
    video.gpu_conversion = true;
    if (obs_reset_video(&video) != OBS_VIDEO_SUCCESS) { obs_shutdown(); return 77; }
    fixture("wasapi_input_capture"); fixture("wasapi_output_capture"); fixture("unrelated_audio");
    livehime::VideoLinkAudio::registerSource();
    auto *micA = obs_source_create("wasapi_input_capture", "Same microphone label", nullptr, nullptr);
    auto *micB = obs_source_create("wasapi_input_capture", "Other microphone", nullptr, nullptr);
    auto *desktop = obs_source_create("wasapi_output_capture", "Desktop", nullptr, nullptr);
    auto *unrelated = obs_source_create("unrelated_audio", "哔哩哔哩连麦 · 对方声音", nullptr, nullptr);
    auto *first = obs_scene_create("First scene");
    auto *second = obs_scene_create("Second scene");
    obs_scene_add(first, desktop);
    obs_set_output_source(0, obs_scene_get_source(first));
    const auto desktopVolume = obs_source_get_volume(desktop);
    const auto list = livehime::VideoLinkAudio::microphones();
    check(list.size() == 2, "inventory includes only input type");
    check(list[0].uuid != list[1].uuid && !list[0].uuid.isEmpty(), "microphones have stable unique UUIDs");
    const auto aUuid = QString::fromUtf8(obs_source_get_uuid(micA));
    const auto bUuid = QString::fromUtf8(obs_source_get_uuid(micB));
    Received received;
    livehime::VideoLinkAudio bridge;
    check(!obs_source_active(micA) && !obs_source_active(micB), "fixture microphones initially inactive");
    check(bridge.start(aUuid, [&](auto packet) { received.add(std::move(packet)); }), "start selected microphone");
    check(obs_source_active(micA) && !obs_source_active(micB), "selected inactive microphone activated without activating other mic");
    check(itemCount(first, micA) == 0 && itemCount(second, micA) == 0, "selected microphone not inserted into Program");
    const auto peerUuid = bridge.remoteSourceUuid();
    auto *peer = obs_get_source_by_uuid(peerUuid.toUtf8().constData());
    check(peer && obs_source_active(peer), "remote source active for mixer");
    check(peer && itemCount(first, peer) == 1 && itemCount(second, peer) == 1, "one peer item per scene");
    emitAudio(desktop, -.8f, 12); emitAudio(micB, -.5f, 12); settle();
    check(received.count() == 0, "unselected mic and desktop never captured");
    emitAudio(micA, .25f, 12); settle();
    check(received.sign(true), "selected stereo 44.1k microphone normalized into bounded mono S16LE packets");
    const auto fullVolume = received.amplitude();
    received.clear(); obs_source_set_volume(micA, .5f);
    emitAudio(micA, .25f, 12); settle();
    check(std::abs(received.amplitude() / fullVolume - .5) < .03, "source fader gain applied once");
    received.clear(); obs_source_set_volume(micA, 0.f);
    emitAudio(micA, .25f, 12); settle();
    check(received.count() == 0, "source minus-infinity fader silences RTC");
    obs_source_set_volume(micA, 1.f);
    received.clear();
    obs_source_set_muted(micA, true); emitAudio(micA, .25f, 12); settle();
    check(received.count() == 0, "muted microphone suppressed");
    obs_source_set_muted(micA, false);
    obs_source_set_enabled(micA, false); emitAudio(micA, .25f, 12); settle();
    check(received.count() == 0, "disabled microphone suppressed");
    obs_source_set_enabled(micA, true);
    check(bridge.selectMicrophone(bUuid), "strict microphone switch");
    check(!obs_source_active(micA) && obs_source_active(micB), "switch balances microphone activation refs");
    const auto revision = bridge.captureRevision();
    received.clear(); emitAudio(micA, .25f, 12); emitAudio(micB, -.25f, 12); settle();
    check(received.sign(false), "switch excludes old microphone");
    {
        std::lock_guard lock(received.mutex);
        for (const auto &packet : received.packets) check(packet.revision == revision, "only current revision delivered");
    }
    received.clear();
    check(!bridge.selectMicrophone(QString::fromUtf8(obs_source_get_uuid(desktop))), "desktop UUID rejected");
    check(!obs_source_active(micB), "invalid switch releases old microphone activation");
    emitAudio(micB, -.25f, 12); settle();
    check(received.count() == 0, "invalid switch suspends old microphone");
    check(bridge.selectMicrophone(bUuid), "reselect microphone");
    obs_source_remove(micB); emitAudio(micB, -.25f, 12); settle();
    check(received.count() == 0, "removed microphone suppressed");
    check(bridge.selectMicrophone({}), "receive-only capture suspend");
    int remoteFrames = 0;
    const auto remoteCaptured = [](void *context, obs_source_t *, const audio_data *data, bool) {
        *static_cast<int *>(context) += int(data->frames);
    };
    obs_source_add_audio_capture_callback(peer, remoteCaptured, &remoteFrames);
    for (int i = 0; i < 8; ++i) bridge.setRemotePcm(QByteArray(1920, '\x20'));
    check(remoteFrames > 0, "remote PCM enters owned OBS audio source");
    check(received.count() == 0, "remote audio never loops into outgoing mic");
    obs_set_output_source(0, obs_scene_get_source(second));
    auto *third = obs_scene_create("Created while connected");
    check(itemCount(third, peer) == 1, "new scene automatically includes peer");
    check(obs_source_active(peer), "peer remains active across scene switch");
    obs_source_set_volume(peer, .3f); obs_source_set_muted(peer, true);
    obs_set_output_source(0, obs_scene_get_source(first));
    check(obs_source_get_volume(peer) == .3f && obs_source_muted(peer), "peer mixer controls survive scene switches");
    livehime::VideoLinkAudio::removeStaleSources();
    check(!obs_source_removed(peer), "cleanup preserves live session source");
    obs_source_remove_audio_capture_callback(peer, remoteCaptured, &remoteFrames);
    bridge.stop();
    check(!obs_source_active(micA), "stop releases selected microphone activation");
    check(itemCount(first, peer) == 0 && itemCount(second, peer) == 0 && itemCount(third, peer) == 0,
          "stop removes only owned scene items");
    check(obs_source_removed(peer), "stop removes peer source");
    check(obs_source_get_volume(desktop) == desktopVolume && itemCount(first, desktop) == 1 &&
          !obs_source_removed(unrelated), "user sources and controls preserved");
    auto *stale = obs_source_create("livehime_video_link_peer_audio", "Previous session", nullptr, nullptr);
    obs_scene_add(first, stale);
    livehime::VideoLinkAudio::removeStaleSources();
    check(obs_source_removed(stale) && itemCount(first, stale) == 0, "stale session recovery removes owned type and refs");
    check(bridge.start({}, [&](auto packet) { received.add(std::move(packet)); }), "receive-only start works");
    bridge.stop();
    received.clear();
    check(bridge.start(aUuid, [&](auto packet) {
        std::this_thread::sleep_for(40ms); received.add(std::move(packet));
    }), "start slow sender");
    emitAudio(micA, .25f, 200);
    std::this_thread::sleep_for(400ms);
    bridge.stop();
    check(received.count() > 0 && received.count() <= 8, "slow sender keeps bounded mailbox instead of queued backlog");
    const auto stoppedCount = received.count(); emitAudio(micA, .25f, 12); settle();
    check(received.count() == stoppedCount, "stopped bridge never delivers more microphone packets");
    // Observe the actual OBS stream mix. The same peer in an outer scene and
    // nested scene must reach the bus once, with the same level as a direct item.
    Mixed mixed;
    check(audio_output_connect(obs_get_audio(), 0, nullptr, Mixed::capture, &mixed), "connect synthetic stream mix observer");
    auto *mixScene = obs_scene_create("Mix bus test");
    check(bridge.start({}, [&](auto packet) { received.add(std::move(packet)); }), "receive-only mix test start");
    obs_set_output_source(0, obs_scene_get_source(mixScene));
    auto sendTone = [&] {
        QByteArray tone(1920, '\0');
        for (int i = 0; i < tone.size(); i += 2) { tone[i] = 0; tone[i + 1] = '\x20'; }
        for (int i = 0; i < 35; ++i) { bridge.setRemotePcm(tone); std::this_thread::sleep_for(20ms); }
    };
    mixed.take(); sendTone(); settle(); const auto directPeak = mixed.take();
    check(directPeak > .24f && directPeak < .26f, "peer PCM reaches real OBS stream mix at expected level");
    auto *nested = obs_scene_create("Nested mix bus test");
    obs_scene_add(mixScene, obs_scene_get_source(nested));
    sendTone(); settle(); const auto nestedPeak = mixed.take();
    check(nestedPeak > .24f && nestedPeak <= directPeak * 1.05f,
          "nested and direct references do not duplicate remote audio in stream mix");
    bridge.stop();
    audio_output_disconnect(obs_get_audio(), 0, Mixed::capture, &mixed);
    obs_set_output_source(0, nullptr);
    obs_source_remove(obs_scene_get_source(mixScene));
    obs_source_remove(obs_scene_get_source(nested));
    obs_scene_release(mixScene); obs_scene_release(nested);
    obs_source_release(stale); obs_source_release(peer);
    obs_set_output_source(0, nullptr);
    obs_source_remove(obs_scene_get_source(first));
    obs_source_remove(obs_scene_get_source(second));
    obs_source_remove(obs_scene_get_source(third));
    obs_scene_release(first); obs_scene_release(second); obs_scene_release(third);
    obs_source_release(micA); obs_source_release(micB); obs_source_release(desktop); obs_source_release(unrelated);
    obs_wait_for_destroy_queue();
    obs_shutdown();
    return failures ? 1 : 0;
}
