#include "frontend.hpp"
#include "wire.hpp"
#include "audio-wire.hpp"
#include "peer-state.hpp"
#include "runtime-manifest.hpp"
#include "video-spec.hpp"
#include "native-colive.hpp"
#include "native-video.hpp"
#include "native-commands.hpp"
#include "native-listener.hpp"
#include "native-audio-probe.hpp"
#include "native-audio.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QImage>
#include <QFile>
#include <QPainter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTimer>
#include <QThread>
#include <QUuid>
#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/base.h>
#include <util/platform.h>
#include <media-io/video-scaler.h>
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <cstring>
#include <algorithm>
#include <cmath>

using namespace livehime;
namespace {
std::mutex outputMutex;
std::atomic_bool stopping = false;
std::atomic_bool publishing = false;
std::atomic_bool feedRevoked = false;
std::atomic_bool nativeSdkInitialized = false;
// This clock has no OBS mix, device, scene or remote source as an input.
// Only ordered UID-zero PCM from the owning process can populate its queue.
audio_t *microphoneAudio = nullptr;
std::mutex audioMutex;
QByteArray microphonePcm;
bool microphoneEnabled = false;
const nativecolive::NativeListener *microphoneListener = nullptr; // audioMutex protects lifetime and reads
std::atomic_bool audioProbeActive = false;
std::atomic_bool remoteVideoAllowed = false, remoteAudioAllowed = false;
std::atomic<uint64_t> remoteAudioEpoch = 0;
std::atomic<uint64_t> remoteCapturedSamples = 0;
QByteArray probeMicrophonePcm;
uint64_t probeMicrophoneFrames = 0;
struct RemoteAudioState {
    uint64_t uid = 0;
    const nativecolive::NativeListener *listener = nullptr;
    std::atomic_bool active = true;
};
struct RemoteAudioPacket { uint64_t uid, epoch, queuedAt; QByteArray pcm; const RemoteAudioState *owner; };
std::deque<RemoteAudioPacket> remoteAudioPackets;
bool microphoneInput(void *, uint64_t start, uint64_t, uint64_t *timestamp, uint32_t mixers, audio_output_data *output)
{
    std::lock_guard lock(audioMutex);
    const bool sessionAllowed = !feedRevoked && !stopping && (publishing || audioProbeActive) &&
        (!microphoneListener || !microphoneListener->revoked());
    const bool allow = sessionAllowed && microphoneEnabled;
    const auto frames = allow ? std::min<qsizetype>(microphonePcm.size() / 2, AUDIO_OUTPUT_FRAMES) : 0;
    for (size_t mix = 0; mix < MAX_AUDIO_MIXES; ++mix) {
        if (!(mixers & (1u << mix))) continue;
        for (qsizetype index = 0; index < frames; ++index) {
            int16_t sample; std::memcpy(&sample, microphonePcm.constData() + index * 2, 2);
            output[mix].data[0][index] = static_cast<float>(sample) / 32768.0f;
        }
        // audio_output_open clears all 1024 frames before this callback.
    }
    if (allow) microphonePcm.remove(0, frames * 2); else microphonePcm.clear();
    *timestamp = start;
    return sessionAllowed;
}
void observeMicrophone(void *, size_t, audio_data *data)
{
    if (!audioProbeActive || !data || !data->data[0]) return;
    std::lock_guard lock(audioMutex);
    probeMicrophoneFrames += data->frames;
    // Keep a bounded observation of the exact mono int16 stream connected to
    // the official raw output. SDK allocation/ownership stays in that module.
    if (probeMicrophonePcm.size() < 48000)
        probeMicrophonePcm.append(reinterpret_cast<const char *>(data->data[0]), data->frames * 2);
}
void observeNativeMicrophone(const audio_data *data)
{
    observeMicrophone(nullptr, 0, const_cast<audio_data *>(data));
}
bool initializeMicrophoneAudio()
{
    audio_output_info info{}; info.name = "Private authorized microphone PCM";
    info.samples_per_sec = 48000; info.format = AUDIO_FORMAT_FLOAT_PLANAR; info.speakers = SPEAKERS_MONO;
    info.input_callback = microphoneInput;
    return audio_output_open(&microphoneAudio, &info) == AUDIO_OUTPUT_SUCCESS;
}
bool allowsRemoteAudio(const RemoteAudioState *state)
{
    return state && state->active && !feedRevoked && !stopping && remoteAudioAllowed &&
        (!state->listener || state->listener->audioAllowed());
}
uint64_t remoteEpoch(const RemoteAudioState *state)
{
    return state->listener ? state->listener->audioEpoch() : remoteAudioEpoch.load();
}
void captureRemoteAudio(void *parameter, obs_source_t *, const audio_data *data, bool muted)
{
    auto *state = static_cast<RemoteAudioState *>(parameter);
    if (muted || !allowsRemoteAudio(state) || !data || !data->data[0] || !data->frames || data->frames > 4800) return;
    const uint64_t epoch = remoteEpoch(state);
    const size_t channels = audio_output_get_channels(obs_get_audio());
    if (channels < 1 || channels > 2) return;
    // OBS capture callbacks supply owned-for-callback float planar samples in
    // the helper's 48 kHz format. Copy now; never keep SDK/OBS sample pointers.
    std::lock_guard lock(audioMutex);
    if (!allowsRemoteAudio(state) || remoteEpoch(state) != epoch) return;
    remoteCapturedSamples += data->frames;
    for (uint32_t offset = 0; offset < data->frames; offset += 960) {
        if (remoteAudioPackets.size() >= 5) { remoteAudioPackets.clear(); return; }
        const auto frames = std::min<uint32_t>(960, data->frames - offset);
        QByteArray pcm(frames * 2, Qt::Uninitialized);
        for (uint32_t index = 0; index < frames; ++index) {
            float value = 0;
            for (size_t channel = 0; channel < channels; ++channel) {
                if (!data->data[channel]) return;
                value += reinterpret_cast<const float *>(data->data[channel])[offset + index] / static_cast<float>(channels);
            }
            const int sample = std::isfinite(value) ? std::clamp(static_cast<int>(std::lrint(std::clamp(value, -1.0f, 1.0f) * 32768.0f)), -32768, 32767) : 0;
            const int16_t encoded = static_cast<int16_t>(sample); std::memcpy(pcm.data() + index * 2, &encoded, 2);
        }
        remoteAudioPackets.push_back({state->uid, epoch, os_gettime_ns(), std::move(pcm), state});
    }
}
// Only the helper UI thread owns mutable media dimensions and conversion.
QSize publishSize(1280, 720);
QSize legacyCanvasSize;
bool nativeBackend = false;
struct NativePublishCapture;
NativePublishCapture *activeNativeCapture = nullptr;
void captureNativeFrame(const QImage &canvas);
std::mutex membershipMutex;
QString localUid;
QString expectedUid;
std::mutex nativeCommandMutex;
nativecolive::NativeCommands *activeNativeCommands = nullptr;
void queueWork(QJsonObject command);
void stopFeed()
{
    publishing = false;
    feedRevoked = true;
    remoteAudioAllowed = false; remoteVideoAllowed = false; ++remoteAudioEpoch;
    { std::lock_guard lock(audioMutex); microphoneEnabled = false; microphonePcm.clear(); remoteAudioPackets.clear(); }
    { std::lock_guard lock(nativeCommandMutex); if (activeNativeCommands) activeNativeCommands->cancel(); }
    QMetaObject::invokeMethod(QCoreApplication::instance(), [] {
        obs_enum_outputs([](void *, obs_output_t *output) {
            if (std::strcmp(obs_output_get_id(output), "bilirtc_output") == 0 && obs_output_active(output)) obs_output_force_stop(output);
            return true;
        }, nullptr);
    }, Qt::QueuedConnection);
}
void writePacket(const QByteArray &packet)
{
    std::lock_guard lock(outputMutex);
    const auto handle = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD sent = 0;
    qsizetype offset = 0;
    while (offset < packet.size()) {
        if (!WriteFile(handle, packet.constData() + offset,
                       static_cast<DWORD>(packet.size() - offset), &sent, nullptr) || !sent) return;
        offset += sent;
    }
}
void send(const QJsonObject &object) { writePacket(rtcwire::json(object)); }
void fail(const QString &message) { send({{"event", "error"}, {"message", message}}); }
void discardLog(int, const char *format, va_list, void *)
{
    // A fixed native service milestone only. Never forward arbitrary SDK logs,
    // which can contain authorization or device-report fields.
    if (format && std::strcmp(format, "[rtc service] initialize succeed") == 0) nativeSdkInitialized = true;
}
void testLog(int level, const char *format, va_list args, void *)
{
    discardLog(level, format, args, nullptr);
    vfprintf(stderr, format, args); fputc('\n', stderr); fflush(stderr);
}

// These are the published obs-websocket C API callback layouts (API v3).
// Source: obsproject/obs-websocket, lib/obs-websocket-api.h.
using VendorCallback = void (*)(obs_data_t *, obs_data_t *, void *);
struct RequestCallback { VendorCallback callback; void *privateData; };
struct Response { unsigned int status; char *comment; char *json; };
std::mutex vendorMutex;
RequestCallback vendorCallback{};
proc_handler_t *websocketPh = nullptr;
int vendorIdentity = 0;

void getWebsocketPh(void *, calldata_t *cd) { calldata_set_ptr(cd, "ph", websocketPh); }
void getApiVersion(void *, calldata_t *cd) { calldata_set_int(cd, "version", 3); }
void getVersion(void *, calldata_t *cd)
{
    auto *response = static_cast<Response *>(bzalloc(sizeof(Response)));
    response->status = 100;
    response->json = bstrdup("{\"obsWebSocketVersion\":\"private-libobs-api-3\"}");
    calldata_set_ptr(cd, "response", response);
}
void registerVendor(void *, calldata_t *cd)
{
    if (std::strcmp(calldata_string(cd, "name"), "bilirtc") == 0)
        calldata_set_ptr(cd, "vendor", &vendorIdentity);
}
void registerRequest(void *, calldata_t *cd)
{
    const auto *callback = static_cast<const RequestCallback *>(calldata_ptr(cd, "callback"));
    const auto *type = calldata_string(cd, "type");
    if (callback && type && std::strcmp(type, "RtcSdkApi") == 0) {
        std::lock_guard lock(vendorMutex);
        vendorCallback = *callback;
        calldata_set_bool(cd, "success", true);
    }
}
void unregisterRequest(void *, calldata_t *cd)
{
    std::lock_guard lock(vendorMutex);
    vendorCallback = {};
    calldata_set_bool(cd, "success", true);
}
bool acceptPeer(const QString &event, const QString &uid, bool hasVideo = false, bool hasAudio = false)
{
    std::lock_guard lock(membershipMutex);
    if (expectedUid.isEmpty() || uid == localUid) return true;
    if (uid != expectedUid || event == "OnUserLeave") {
        stopFeed();
        fail(QStringLiteral("RTC 频道成员已变更，一对一视频已停止"));
        queueWork({{"op", "stop"}});
        return false;
    }
    if (event == "OnUserJoined" || event == "OnUserPub") queueWork({{"op", "peer-present"}});
    if (event == "OnUserPub") {
        remoteVideoAllowed = hasVideo; remoteAudioAllowed = hasAudio; ++remoteAudioEpoch;
        queueWork({{"op", "peer-tracks"}, {"video", hasVideo}, {"audio", hasAudio}});
    }
    return true;
}
void vendorEvent(void *, calldata_t *cd)
{
    const char *name = calldata_string(cd, "type");
    auto *data = static_cast<obs_data_t *>(calldata_ptr(cd, "data"));
    const auto object = data ? QJsonDocument::fromJson(obs_data_get_json(data)).object() : QJsonObject{};
    const QString event = QString::fromUtf8(name ? name : "");
    if (event == "OnUserJoined" || event == "OnUserPub" || event == "OnUserLeave") {
        const QString uid = object.value("uid").toString();
        acceptPeer(event, uid, object.value("has_video").toBool(), object.value("has_audio").toBool());
    } else if (event == "OnConnectionState" && object.value("ConnectionState").toInt() == 4) {
        // The official 5.15 OBS frontend ends video calls on this state.
        stopFeed(); fail(QStringLiteral("平台 RTC 连接已断开")); queueWork({{"op", "stop"}});
    }
    // No generic vendor events cross the process boundary: they may contain
    // SDK diagnostics or fields unrelated to this selected one-to-one peer.
    calldata_set_bool(cd, "success", true);
}
void initializeVendorApi()
{
    websocketPh = proc_handler_create();
    proc_handler_add(obs_get_proc_handler(), "void obs_websocket_api_get_ph(out ptr ph)", getWebsocketPh, nullptr);
    proc_handler_add(websocketPh, "void get_api_version(out int version)", getApiVersion, nullptr);
    proc_handler_add(websocketPh, "void call_request(string request_type, string request_data, out ptr response)", getVersion, nullptr);
    proc_handler_add(websocketPh, "void vendor_register(string name, out ptr vendor)", registerVendor, nullptr);
    proc_handler_add(websocketPh, "void vendor_request_register(ptr vendor, string type, ptr callback, out bool success)", registerRequest, nullptr);
    proc_handler_add(websocketPh, "void vendor_request_unregister(ptr vendor, string type, out bool success)", unregisterRequest, nullptr);
    proc_handler_add(websocketPh, "void vendor_event_emit(ptr vendor, string type, ptr data, out bool success)", vendorEvent, nullptr);
}
QJsonObject api(const QString &name, const QJsonObject &parameters = {})
{
    RequestCallback callback;
    { std::lock_guard lock(vendorMutex); callback = vendorCallback; }
    if (!callback.callback) return {{"status", 1}, {"msg", "Official RTC vendor was not registered"}};
    const auto bytes = QJsonDocument(QJsonObject{{"api_name", name}, {"param", parameters}}).toJson(QJsonDocument::Compact);
    auto *request = obs_data_create_from_json(bytes.constData());
    auto *response = obs_data_create();
    callback.callback(request, response, callback.privateData);
    const auto result = QJsonDocument::fromJson(obs_data_get_json(response)).object();
    obs_data_release(response);
    obs_data_release(request);
    return result;
}
bool succeeded(const QJsonObject &response) { return response.contains("status") && response.value("status").toInt(-1) == 0; }

struct Input { obs_source_t *source = nullptr; };
const char *inputName(void *) { return "Private cropped video input"; }
void *inputCreate(obs_data_t *, obs_source_t *source) { return new Input{source}; }
void inputDestroy(void *data) { delete static_cast<Input *>(data); }
void registerInput()
{
    obs_source_info info{};
    info.id = "livehime_private_rtc_input";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
    info.get_name = inputName;
    info.create = inputCreate;
    info.destroy = inputDestroy;
    obs_register_source(&info);
}
obs_source_t *inputSource = nullptr;
obs_scene_t *inputScene = nullptr;
gs_texrender_t *render = nullptr;
gs_stagesurf_t *stage = nullptr;
uint32_t stageWidth = 0, stageHeight = 0;

void inputFrame(const QByteArray &bytes)
{
    if (bytes.size() < 8 || !inputSource || stopping || feedRevoked) return;
    const quint32 width = rtcwire::read32(bytes.constData());
    const quint32 height = rtcwire::read32(bytes.constData() + 4);
    if (!rtcspec::validFrameSize(width, height) ||
        static_cast<quint64>(width) * height * 4 != static_cast<quint64>(bytes.size() - 8)) return;
    const QImage source(reinterpret_cast<const uchar *>(bytes.constData() + 8), static_cast<int>(width), static_cast<int>(height), static_cast<int>(width * 4), QImage::Format_ARGB32);
    // Legacy keeps its start-time encoder canvas; fit updated crop content.
    QImage canvas(nativeBackend ? publishSize : legacyCanvasSize, QImage::Format_ARGB32); canvas.fill(Qt::black);
    const QSize fitted = source.size().scaled(canvas.size(), Qt::KeepAspectRatio);
    { QPainter painter(&canvas); painter.setRenderHint(QPainter::SmoothPixmapTransform); painter.drawImage(QRect(QPoint((canvas.width() - fitted.width()) / 2, (canvas.height() - fitted.height()) / 2), fitted), source); }
    if (nativeBackend) {
        captureNativeFrame(canvas);
        return;
    }
    obs_source_frame frame{};
    frame.data[0] = canvas.bits();
    frame.linesize[0] = static_cast<uint32_t>(canvas.bytesPerLine());
    frame.width = static_cast<uint32_t>(canvas.width());
    frame.height = static_cast<uint32_t>(canvas.height());
    frame.format = VIDEO_FORMAT_BGRA;
    frame.timestamp = os_gettime_ns();
    frame.full_range = true;
    obs_source_output_video(inputSource, &frame);
    if (audioProbeActive) send({{"event", "legacy-input"}, {"width", canvas.width()}, {"height", canvas.height()}});
}
struct Remote { QString uid; obs_source_t *source = nullptr; std::unique_ptr<RemoteAudioState> audio; };
std::vector<Remote> remotes;
QImage renderSource(obs_source_t *source)
{
        const uint32_t width = obs_source_get_width(source);
        const uint32_t height = obs_source_get_height(source);
        if (!rtcspec::validFrameSize(width, height)) return {};
        QImage frame(static_cast<int>(width), static_cast<int>(height), QImage::Format_ARGB32);
        obs_enter_graphics();
        if (!render) render = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
        if (!stage || stageWidth != width || stageHeight != height) {
            gs_stagesurface_destroy(stage);
            stage = gs_stagesurface_create(width, height, GS_BGRA);
            stageWidth = width; stageHeight = height;
        }
        bool copied = false;
        gs_texrender_reset(render);
        if (render && stage && gs_texrender_begin(render, width, height)) {
            vec4 color{};
            gs_clear(GS_CLEAR_COLOR, &color, 0, 0);
            gs_ortho(0.0f, static_cast<float>(width), 0.0f, static_cast<float>(height), -100.0f, 100.0f);
            gs_blend_state_push(); gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
            obs_source_video_render(source);
            gs_blend_state_pop();
            gs_texrender_end(render);
            gs_stage_texture(stage, gs_texrender_get_texture(render));
            uint8_t *data = nullptr;
            uint32_t stride = 0;
            if (gs_stagesurface_map(stage, &data, &stride)) {
                for (uint32_t row = 0; row < height; ++row)
                    std::memcpy(frame.scanLine(row), data + row * stride, width * 4);
                gs_stagesurface_unmap(stage);
                copied = true;
            }
        }
        obs_leave_graphics();
        return copied ? frame : QImage{};
}
void flushRemoteAudioPackets()
{
    if (stopping || feedRevoked) return;
    std::deque<RemoteAudioPacket> audio;
    { std::lock_guard lock(audioMutex); audio.swap(remoteAudioPackets); }
    // Owners are created/removed on this same UI thread. SDK callbacks only
    // change atomic gates; stdout never blocks their sample-copy mutex.
    for (const auto &packet : audio)
        if (allowsRemoteAudio(packet.owner) && packet.epoch == remoteEpoch(packet.owner) && os_gettime_ns() - packet.queuedAt <= 100000000)
            writePacket(rtcwire::audioPacket(packet.uid, packet.pcm));
}
void captureRemotes()
{
    flushRemoteAudioPackets();
    if (stopping || feedRevoked) return;
    if (!remoteVideoAllowed) return;
    for (const auto &remote : remotes) {
        const QImage frame = renderSource(remote.source);
        if (frame.isNull()) continue;
        const auto width = static_cast<quint32>(frame.width());
        const auto height = static_cast<quint32>(frame.height());
        const auto uid = remote.uid.toUtf8();
        QByteArray payload;
        rtcwire::append32(payload, static_cast<quint32>(uid.size()));
        payload.append(uid);
        rtcwire::append32(payload, width); rtcwire::append32(payload, height);
        payload.append(reinterpret_cast<const char *>(frame.constBits()), frame.sizeInBytes());
        writePacket(rtcwire::packet(rtcwire::Video, payload));
    }
}
bool setPrivateInput(obs_source_t *source)
{
    calldata_t set{};
    calldata_set_ptr(&set, "source", obs_scene_get_source(inputScene));
    const bool called = proc_handler_call(obs_source_get_proc_handler(source), "set_source", &set);
    calldata_free(&set);
    if (!called) return false;
    calldata_t get{};
    const bool got = proc_handler_call(obs_source_get_proc_handler(source), "get_source", &get);
    auto *actual = static_cast<obs_source_t *>(calldata_ptr(&get, "return"));
    const bool matches = got && actual == obs_scene_get_source(inputScene);
    obs_source_release(actual);
    calldata_free(&get);
    return matches;
}
bool pinPrivateInput()
{
    struct State { int count = 0; bool valid = true; } state;
    obs_enum_all_sources([](void *parameter, obs_source_t *source) {
        auto &state = *static_cast<State *>(parameter);
        if (std::strcmp(obs_source_get_id(source), "bili_colive_output_source") == 0) {
            ++state.count;
            state.valid = setPrivateInput(source) && state.valid;
        }
        return true;
    }, &state);
    return state.count > 0 && state.valid;
}
// 5.15 creates and starts its raw output during SetPub (5e20/80a0), using
// obs_get_audio. That isolated helper mix is silent: input is video-only,
// remote mixers are zero, no device is registered. Before admitting any mic
// PCM, stop/rebind/restart only raw capture. Signed 105e0/10670 call only OBS
// begin/end_data_capture, never channel/session operations. Wait until the
// asynchronous OBS disconnect finishes before changing its clock pointer.
bool pinPrivateAudio(bool requireOutput = true)
{
    struct State { bool valid = true; int count = 0; } state;
    obs_enum_outputs([](void *parameter, obs_output_t *output) {
        auto &state = *static_cast<State *>(parameter);
        if (std::strcmp(obs_output_get_id(output), "bilirtc_output") != 0) return true;
        ++state.count;
        if (obs_output_audio(output) != microphoneAudio) {
            const bool active = obs_output_active(output);
            if (active) {
                obs_output_force_stop(output);
                for (int attempts = 0; obs_output_active(output) && attempts < 1000; ++attempts) QThread::msleep(1);
                if (obs_output_active(output)) { state.valid = false; return true; }
            }
            obs_output_set_media(output, obs_output_video(output), microphoneAudio);
            if (active && !obs_output_start(output)) state.valid = false;
        }
        state.valid = state.valid && obs_output_audio(output) == microphoneAudio;
        return true;
    }, &state);
    return state.valid && (!requireOutput || state.count > 0);
}
obs_output_t *startNativeAudioOutput()
{
    auto *settings = obs_data_create();
    obs_data_set_int(settings, "audio_channels", 1); obs_data_set_int(settings, "audio_samplerate", 48000);
    auto *output = obs_output_create("rtc_sp_colive_output", "Private microphone raw SDK input", settings, nullptr);
    obs_data_release(settings);
    if (output) {
        obs_output_set_media(output, nullptr, microphoneAudio);
        if (obs_output_audio(output) == microphoneAudio && obs_output_start(output)) return output;
        obs_output_release(output);
    }
    return nullptr;
}
void stopAudioOutput(obs_output_t *&output)
{
    if (!output) return;
    obs_output_force_stop(output); obs_output_release(output); output = nullptr;
}

struct Probe {
    obs_source_t *source = nullptr;
    obs_view_t *view = nullptr;
    video_t *video = nullptr;
    obs_output_t *output = nullptr;
    bool scope = false;
    bool outputStarted = false;
    bool audioRebound = false;
    QSize markerSize;
};
Probe startProbe()
{
    Probe probe;
    probe.markerSize = publishSize.height() > publishSize.width() ? publishSize : QSize(180, 360);
    QImage marker(probe.markerSize, QImage::Format_ARGB32); marker.fill(Qt::red);
    { QPainter painter(&marker); painter.fillRect(marker.width() / 2, 0, marker.width() / 2, marker.height(), Qt::blue); }
    QByteArray bytes; rtcwire::append32(bytes, static_cast<quint32>(marker.width())); rtcwire::append32(bytes, static_cast<quint32>(marker.height()));
    bytes.append(reinterpret_cast<const char *>(marker.constBits()), marker.sizeInBytes());
    inputFrame(bytes);
    probe.source = obs_source_create_private("bili_colive_output_source", "Private scope probe", nullptr);
    probe.scope = probe.source && setPrivateInput(probe.source);
    if (!probe.scope) return probe;
    probe.view = obs_view_create(); obs_view_set_source(probe.view, 0, probe.source);
    obs_video_info info{}; obs_get_video_info(&info);
    probe.video = obs_view_add2(probe.view, &info);
    auto *settings = obs_data_create();
    obs_data_set_int(settings, "video_width", publishSize.width()); obs_data_set_int(settings, "video_height", publishSize.height()); obs_data_set_int(settings, "video_fps", 30);
    obs_data_set_int(settings, "audio_channels", 2); obs_data_set_int(settings, "audio_samplerate", 48000);
    probe.output = obs_output_create("bilirtc_output", "Private offline capture probe", settings, nullptr);
    obs_data_release(settings);
    if (probe.output && probe.video) {
        // Reproduce the vendor's actual create/set_media/start order, then
        // exercise the identical production enumeration/rebind operation.
        obs_output_set_media(probe.output, probe.video, obs_get_audio());
        probe.outputStarted = obs_output_start(probe.output);
        probe.audioRebound = probe.outputStarted && pinPrivateAudio();
    }
    return probe;
}
QJsonObject finishProbe(Probe &probe)
{
    const QImage image = probe.source ? renderSource(probe.source) : QImage{};
    const QSize fitted = probe.markerSize.scaled(legacyCanvasSize, Qt::KeepAspectRatio);
    const bool pixels = !image.isNull() && image.size() == legacyCanvasSize &&
        image.pixelColor(legacyCanvasSize.width() / 2 - fitted.width() / 4, legacyCanvasSize.height() / 2) == QColor(Qt::red) &&
        image.pixelColor(legacyCanvasSize.width() / 2 + fitted.width() / 4, legacyCanvasSize.height() / 2) == QColor(Qt::blue) &&
        (fitted.width() == legacyCanvasSize.width() || image.pixelColor(0, legacyCanvasSize.height() / 2) == QColor(Qt::black));
    const bool filled = !image.isNull() && fitted == legacyCanvasSize && image.pixelColor(0, 0) == QColor(Qt::red) &&
        image.pixelColor(image.width() - 1, image.height() - 1) == QColor(Qt::blue);
    const auto frames = probe.video ? video_output_get_total_frames(probe.video) : 0;
    const bool active = probe.output && obs_output_active(probe.output);
    if (probe.output) { obs_output_force_stop(probe.output); obs_output_release(probe.output); }
    if (probe.view) { obs_view_remove(probe.view); obs_view_destroy(probe.view); }
    obs_source_release(probe.source);
    return {{"scope", probe.scope}, {"pixels", pixels}, {"full_frame", filled}, {"width", image.width()}, {"height", image.height()},
        {"raw_output_started", probe.outputStarted}, {"raw_output_active", active}, {"private_audio_rebound", probe.audioRebound}, {"frames", static_cast<qint64>(frames)}};
}

std::mutex workMutex;
std::condition_variable workReady;
std::deque<QJsonObject> work;
std::mutex frameMutex;
QByteArray latestFrame;
bool frameQueued = false;
void queueWork(QJsonObject command)
{
    {
        std::lock_guard lock(workMutex);
        if (command.value("op").toString() == "stop") { work.clear(); work.push_front(std::move(command)); }
        else if (work.size() < 16) work.push_back(std::move(command));
    }
    workReady.notify_one();
}
bool readExact(HANDLE handle, char *data, DWORD length)
{
    DWORD offset = 0;
    while (offset < length) {
        DWORD received = 0;
        if (!ReadFile(handle, data + offset, length - offset, &received, nullptr) || !received) return false;
        offset += received;
    }
    return true;
}
void readInput(QCoreApplication *app)
{
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    while (!stopping) {
        char header[4];
        if (!readExact(input, header, 4)) break;
        const quint32 size = rtcwire::read32(header);
        if (!size || size > rtcwire::MaxPacket) break;
        QByteArray bytes(size, Qt::Uninitialized);
        if (!readExact(input, bytes.data(), size)) break;
        const auto type = static_cast<quint8>(bytes.at(0));
        bytes.remove(0, 1);
        if (type == rtcwire::Video) {
            std::lock_guard lock(frameMutex);
            latestFrame = std::move(bytes);
            if (!frameQueued) {
                frameQueued = true;
                QMetaObject::invokeMethod(app, [] {
                    QByteArray frame;
                    { std::lock_guard lock(frameMutex); frame = std::move(latestFrame); frameQueued = false; }
                    inputFrame(frame);
                }, Qt::QueuedConnection);
            }
        } else if (type == rtcwire::Audio) {
            quint64 uid = 0; QByteArray pcm;
            if (!rtcwire::decodeAudio(bytes, uid, pcm) || uid != 0) { stopFeed(); fail(QStringLiteral("Invalid microphone audio packet")); break; }
            std::lock_guard lock(audioMutex);
            if (!feedRevoked && !stopping && (publishing || audioProbeActive) && microphoneEnabled) {
                // 100 ms maximum. A backlog represents stale speech, so drop
                // the old queue before accepting the newest bounded packet.
                if (microphonePcm.size() + pcm.size() > 9600) microphonePcm.clear();
                microphonePcm.append(pcm);
            }
        } else if (type == rtcwire::Json) {
            auto object = QJsonDocument::fromJson(bytes).object();
            if (object.value("op").toString() == "set-microphone") {
                std::lock_guard lock(audioMutex);
                microphonePcm.clear();
                microphoneEnabled = !feedRevoked && !stopping && object.value("enabled").toBool();
                continue;
            }
            if (object.value("op").toString() == "set-publish-size") {
                const QSize nextSize(object.value("width").toInt(), object.value("height").toInt());
                if (!rtcspec::validPublishSize(nextSize)) { stopFeed(); fail(QStringLiteral("Invalid RTC video dimensions")); queueWork({{"op", "stop"}}); break; }
                // Earlier coalesced frames are delivered before this barrier;
                // readInput cannot accept any new frame until it completes.
                QMetaObject::invokeMethod(app, [nextSize] { if (!feedRevoked && !stopping) publishSize = nextSize; }, Qt::BlockingQueuedConnection);
                continue;
            }
            if (object.value("op").toString() == "stop") stopFeed();
            queueWork(std::move(object));
        } else break;
    }
    stopFeed(); queueWork({{"op", "stop"}});
}
void uiTask(obs_task_t task, void *parameter, bool wait)
{
    auto *app = QCoreApplication::instance();
    if (QThread::currentThread() == app->thread()) task(parameter);
    else QMetaObject::invokeMethod(app, [=] { task(parameter); }, wait ? Qt::BlockingQueuedConnection : Qt::QueuedConnection);
}
void addRemote(const QString &uid, const char *sourceId = "bilirtc_source", const nativecolive::NativeListener *listener = nullptr)
{
    if (uid.isEmpty() || remotes.size() >= 8) return;
    for (const auto &entry : remotes) if (entry.uid == uid) return;
    bool ok = false;
    const auto numericUid = uid.toLongLong(&ok);
    if (!ok || numericUid <= 0) return;
    auto *settings = obs_data_create();
    obs_data_set_int(settings, "uid", numericUid);
    obs_data_set_int(settings, "video_index", 0);
    obs_data_set_int(settings, "audio_index", 0);
    obs_data_set_bool(settings, "video_only", false);
    auto *source = obs_source_create_private(sourceId, "Private remote RTC video", settings);
    if (source) obs_source_update(source, settings);
    obs_data_release(settings);
    if (source) {
        auto audio = std::make_unique<RemoteAudioState>(); audio->uid = static_cast<uint64_t>(numericUid); audio->listener = listener;
        // Remote PCM is copied through the source callback only, and cannot
        // enter the isolated microphone clock, monitoring or an OBS mix.
        obs_source_set_audio_mixers(source, 0); obs_source_set_monitoring_type(source, OBS_MONITORING_TYPE_NONE);
        obs_source_set_async_decoupled(source, true);
        obs_source_add_audio_capture_callback(source, captureRemoteAudio, audio.get());
        obs_source_inc_showing(source); obs_source_inc_active(source);
        remotes.push_back({uid, source, std::move(audio)});
    }
}
void clearRemotes()
{
    for (const auto &remote : remotes) {
        remote.audio->active = false;
        obs_source_remove_audio_capture_callback(remote.source, captureRemoteAudio, remote.audio.get());
        obs_source_dec_active(remote.source); obs_source_dec_showing(remote.source); obs_source_release(remote.source);
    }
    { std::lock_guard lock(audioMutex); remoteAudioPackets.clear(); }
    remotes.clear();
}
bool registeredType(bool (*enumerate)(size_t, const char **), const char *wanted)
{
    const char *id = nullptr;
    for (size_t index = 0; enumerate(index, &id); ++index)
        if (std::strcmp(id, wanted) == 0) return true;
    return false;
}
QJsonObject probeCurrentModule()
{
    // This probes the real public OBS entry points without constructing an
    // undocumented service or attempting a platform connection. Both native
    // create functions explicitly reject creation before their service exists.
    const bool sources = registeredType(obs_enum_input_types, "rtc_colive_source") &&
        registeredType(obs_enum_input_types, "rtc_voice_link_source");
    const bool output = registeredType(obs_enum_output_types, "rtc_sp_colive_output");
    const bool encoder = registeredType(obs_enum_encoder_types, "rtc_colive_aenc");
    auto *settings = obs_data_create();
    obs_data_set_int(settings, "uid", 2);
    obs_data_set_bool(settings, "video_only", true);
    auto *remote = obs_source_create_private("rtc_colive_source", "Native pre-service probe", settings);
    obs_data_release(settings);
    obs_source_release(remote);
    return {{"module_loaded", true}, {"sdk_loaded", true}, {"sdk_initialized", false}, {"join_attempted", false},
        {"source_registered", sources}, {"output_registered", output}, {"encoder_registered", encoder},
        {"native_service_required", true}, {"native_media_verified", false}};
}
// UI-thread owned conversion and SDK ingress. A frame's dimensions and planes
// are one synchronous unit, so a resize cannot relabel old pixels.
struct NativePublishCapture {
    void *media = nullptr;
    const nativecolive::NativeListener *listener = nullptr;
    obs_source_t *probeSource = nullptr;
    video_scaler_t *scaler = nullptr;
    QSize size;
    QByteArray planes;
    uint64_t frames = 0;
    ~NativePublishCapture() { video_scaler_destroy(scaler); }
};
void captureNativeFrame(const QImage &canvas)
{
    auto *capture = activeNativeCapture;
    if (!capture || !capture->media || feedRevoked || stopping ||
        (!capture->probeSource && (!publishing || !capture->listener || capture->listener->revoked()))) return;
    auto conversionFailed = [&] {
        // Revoke synchronously before notifying the parent. The worker owns
        // normal session teardown, and subsequent input frames see the gate.
        stopFeed();
        video_scaler_destroy(capture->scaler); capture->scaler = nullptr; capture->size = {};
        fail(QStringLiteral("RTC \u89c6\u9891\u8f6c\u6362\u5931\u8d25\uff0c\u8fde\u7ebf\u5df2\u505c\u6b62"));
        queueWork({{"op", "stop"}});
    };
    if (canvas.isNull()) { conversionFailed(); return; }
    if (capture->size != canvas.size()) {
        video_scaler_destroy(capture->scaler); capture->scaler = nullptr;
        capture->size = {};
        video_scale_info source{}; source.format = VIDEO_FORMAT_BGRA; source.colorspace = VIDEO_CS_709;
        source.range = VIDEO_RANGE_FULL; source.width = static_cast<uint32_t>(canvas.width()); source.height = static_cast<uint32_t>(canvas.height());
        auto destination = source; destination.format = VIDEO_FORMAT_I420; destination.range = VIDEO_RANGE_PARTIAL;
        if (video_scaler_create(&capture->scaler, &destination, &source, VIDEO_SCALE_BICUBIC) != VIDEO_SCALER_SUCCESS) { conversionFailed(); return; }
        capture->size = canvas.size(); capture->planes.resize(canvas.width() * canvas.height() * 3 / 2);
    }
    const auto width = static_cast<uint32_t>(canvas.width()), height = static_cast<uint32_t>(canvas.height());
    video_data data{};
    auto *pixels = reinterpret_cast<uint8_t *>(capture->planes.data());
    data.data[0] = pixels; data.data[1] = pixels + width * height; data.data[2] = pixels + width * height * 5 / 4;
    data.linesize[0] = width; data.linesize[1] = data.linesize[2] = width / 2; data.timestamp = os_gettime_ns();
    const uint8_t *input[4]{canvas.constBits()};
    const uint32_t stride[4]{static_cast<uint32_t>(canvas.bytesPerLine())};
    if (!video_scaler_scale(capture->scaler, data.data, data.linesize, input, stride)) { conversionFailed(); return; }
    if (feedRevoked || stopping || (capture->listener && capture->listener->revoked())) return;
    nativecolive::dispatchI420(capture->media, &data, width, height);
    ++capture->frames;
    // Same production SDK ingress, followed by controlled native OBS source
    // ingress for pixel readback. This does not claim SDK remote decode.
    if (capture->probeSource) {
        send({{"event", "native-input"}, {"width", static_cast<int>(width)}, {"height", static_cast<int>(height)}, {"sequence", static_cast<qint64>(capture->frames)}});
        obs_source_frame frame{};
        for (size_t index = 0; index < 3; ++index) { frame.data[index] = data.data[index]; frame.linesize[index] = data.linesize[index]; }
        frame.width = width; frame.height = height; frame.format = VIDEO_FORMAT_I420;
        frame.timestamp = data.timestamp; frame.full_range = false;
        video_format_get_parameters(VIDEO_CS_709, VIDEO_RANGE_PARTIAL, frame.color_matrix, frame.color_range_min, frame.color_range_max);
        obs_source_output_video(capture->probeSource, &frame);
    }
}
void inspectNativeInput(QCoreApplication *app, obs_source_t *source, HMODULE module, nativecolive::NativeListener *listener, obs_output_t *audioOutput)
{
    while (!stopping) {
        QJsonObject command;
        { std::unique_lock lock(workMutex); workReady.wait(lock, [] { return !work.empty(); }); command = std::move(work.front()); work.pop_front(); }
        const auto operation = command.value("op").toString();
        if (operation == "stop") break;
        if (operation == "probe-frame") {
            QMetaObject::invokeMethod(app, [source] {
                const QImage frame = renderSource(source);
                if (!frame.isNull()) {
                    send({{"event", "probe-frame"}});
                    QByteArray payload; rtcwire::append32(payload, 1); payload.append('2');
                    rtcwire::append32(payload, static_cast<quint32>(frame.width())); rtcwire::append32(payload, static_cast<quint32>(frame.height()));
                    payload.append(reinterpret_cast<const char *>(frame.constBits()), frame.sizeInBytes()); writePacket(rtcwire::packet(rtcwire::Video, payload));
                } else send({{"event", "probe-frame-pending"}});
            }, Qt::BlockingQueuedConnection);
        } else if (operation == "probe-peer") {
            send({{"event", "probe-peer"}, {"accepted", acceptPeer("OnUserJoined", command.value("uid").toString())}});
        } else if (operation == "probe-microphone") {
            std::lock_guard lock(audioMutex);
            send({{"event", "probe-microphone"}, {"pcm", QString::fromLatin1(probeMicrophonePcm.toBase64())},
                {"frames", static_cast<qint64>(probeMicrophoneFrames)}, {"private_clock", obs_output_audio(audioOutput) == microphoneAudio},
                {"official_output_active", obs_output_active(audioOutput)}});
            probeMicrophonePcm.clear();
        } else if (operation == "probe-remote-audio") {
            QMetaObject::invokeMethod(app, [=] {
                const QByteArray pcm = QByteArray::fromBase64(command.value("pcm").toString().toLatin1());
                auto *object = static_cast<nativecolive::ListenerObject *>(listener->owner().object);
                auto *table = *reinterpret_cast<nativecolive::ListenerVtable **>(object);
                if (command.contains("audio_muted")) table->userAudioMute(object, 2, command.value("audio_muted").toBool(), 0);
                if (command.contains("video_muted")) table->userVideoMute(object, 2, command.value("video_muted").toBool(), 0);
                const auto before = remoteCapturedSamples.load();
                bool uidOk = false; const auto uid = command.value("uid").toString().toULongLong(&uidOk);
                std::array<int16_t, 960> aligned{};
                const bool valid = rtcwire::validAudioPcm(pcm) && uidOk;
                if (valid) std::memcpy(aligned.data(), pcm.constData(), pcm.size());
                const bool injected = valid && nativecolive::injectAudioProbe(module, source, uid, command.value("index").toInt(), aligned.data(), pcm.size() / 2);
                send({{"event", "probe-remote-audio"}, {"injected", injected}, {"accepted_samples", static_cast<qint64>(remoteCapturedSamples.load() - before)}});
                flushRemoteAudioPackets();
            }, Qt::BlockingQueuedConnection);
        } else if (operation != "peer-present") { fail(QStringLiteral("离线媒体自检不接受入会命令")); break; }
    }
    stopping = true;
    QMetaObject::invokeMethod(app, [app] { app->quit(); }, Qt::QueuedConnection);
}
void startNativeCapture(NativePublishCapture &capture)
{
    activeNativeCapture = &capture;
}
void stopNativeCapture(NativePublishCapture &capture)
{
    publishing = false;
    if (activeNativeCapture == &capture) activeNativeCapture = nullptr;
    video_scaler_destroy(capture.scaler); capture.scaler = nullptr; capture.size = {};
}
void nativeWorker(QCoreApplication *app, HMODULE module)
{
    nativecolive::NativeListener listener;
    nativecolive::Shared service, media;
    std::unique_ptr<nativecolive::NativeCommands> commands;
    NativePublishCapture capture;
    obs_output_t *audioOutput = nullptr;
    RtcPeerState peer;
    bool initialized = false, connectAttempted = false, advertisedVideo = false;
    bool advertisedAudio = false, peerAudio = false, tracksDirty = false;
    uint64_t peerUid = 0;
    int subscribeAttempts = 0;
    auto nextSubscribe = std::chrono::steady_clock::time_point{};
    const std::string trace = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    auto clearRemoteVideo = [&] {
        peer.hasVideo = false; remoteVideoAllowed = false; tracksDirty = true; subscribeAttempts = 0; nextSubscribe = {};
        send({{"event", "peer-video-off"}, {"uid", expectedUid}});
    };
    auto advance = [&] {
        if (feedRevoked || listener.revoked()) return false;
        if (peer.needsPublish()) {
            QSize size;
            QMetaObject::invokeMethod(app, [&] { size = publishSize; }, Qt::BlockingQueuedConnection);
            if (!commands->publishVideo(size.width(), size.height(), trace, true).succeeded()) {
                fail(QStringLiteral("平台 RTC 视频发布失败")); return false;
            }
            if (feedRevoked || listener.revoked()) return false;
            QMetaObject::invokeMethod(app, [&] { audioOutput = startNativeAudioOutput(); }, Qt::BlockingQueuedConnection);
            if (!audioOutput) { fail(QStringLiteral("RTC 麦克风音频输入初始化失败")); return false; }
            peer.published = true; publishing = true;
            send({{"event", "connected"}});
        }
        if (peer.joined && tracksDirty && std::chrono::steady_clock::now() >= nextSubscribe) {
            if (!commands->subscribeVideo(peerUid, trace, peerAudio, peer.hasVideo).succeeded()) {
                nextSubscribe = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                if (++subscribeAttempts >= 10) { fail(QStringLiteral("平台 RTC 视频订阅失败")); return false; }
            } else {
                if (feedRevoked || listener.revoked()) return false;
                tracksDirty = false; peer.subscribed = peer.hasVideo; subscribeAttempts = 0;
                remoteVideoAllowed = peer.hasVideo; remoteAudioAllowed = peerAudio;
                const QString uid = expectedUid;
                QMetaObject::invokeMethod(app, [uid, &listener] { addRemote(uid, "rtc_colive_source", &listener); }, Qt::BlockingQueuedConnection);
            }
        }
        return true;
    };
    while (!stopping) {
        if (initialized) {
            if (listener.revoked()) { fail(QStringLiteral("RTC 频道成员或连接已变更，一对一视频已停止")); break; }
            for (const auto &event : listener.takeEvents()) {
                if (event.uid && event.uid != peerUid) continue; // local SDK events never admit a remote peer.
                switch (event.kind) {
                case nativecolive::ListenerEventKind::UserJoined: peer.present = true; break;
                case nativecolive::ListenerEventKind::UserPublished:
                    peer.present = true; advertisedVideo = event.hasVideo(); peer.hasVideo = advertisedVideo;
                    advertisedAudio = event.hasAudio(); peerAudio = advertisedAudio && listener.audioAllowed(); tracksDirty = true;
                    if (!peer.hasVideo) clearRemoteVideo();
                    break;
                case nativecolive::ListenerEventKind::UserUnpublished:
                    advertisedVideo = advertisedAudio = peerAudio = false; remoteAudioAllowed = false; clearRemoteVideo(); break;
                case nativecolive::ListenerEventKind::UserVideoMute:
                    if (event.flag) clearRemoteVideo(); else { peer.hasVideo = advertisedVideo; tracksDirty = true; }
                    break;
                case nativecolive::ListenerEventKind::UserAudioMute:
                    peerAudio = advertisedAudio && !event.flag; remoteAudioAllowed = false; tracksDirty = true;
                    break;
                default: break; // terminal callbacks revoke the per-frame gate synchronously.
                }
            }
            if (!advance()) break;
        }
        QJsonObject command;
        {
            std::unique_lock lock(workMutex);
            workReady.wait_for(lock, std::chrono::milliseconds(50), [] { return !work.empty(); });
            if (!work.empty()) { command = std::move(work.front()); work.pop_front(); }
        }
        const QString operation = command.value("op").toString();
        if (operation == "stop") break;
        if (operation.isEmpty() || operation == "heartbeat") continue;
        if (operation != "start" || initialized) { fail(QStringLiteral("RTC 辅助进程收到无效的会话命令")); break; }
        const auto grant = command.value("join").toObject();
        bool uidOk = false, peerOk = false;
        const auto uid = grant.value("uid").toString().toULongLong(&uidOk);
        peerUid = grant.value("expected_peer_uid").toString().toULongLong(&peerOk);
        const auto channel = grant.value("rtc_channel_id").toString().toStdString();
        const auto token = grant.value("join_token").toString().toStdString();
        if (!uidOk || !peerOk || !uid || !peerUid || uid == peerUid || channel.empty() || token.empty() ||
            !listener.configurePeers(uid, peerUid)) { fail(QStringLiteral("RTC JOIN 缺少平台凭据或指定对端")); break; }
        { std::lock_guard lock(membershipMutex); localUid = QString::number(uid); expectedUid = QString::number(peerUid); }
        nativecolive::Shared listenerArgument; listener.cloneForFactory(listenerArgument);
        if (!nativecolive::initialize(module, service, listenerArgument, token.c_str()) || !nativeSdkInitialized || !nativecolive::getMedia(module, media) ||
            !nativecolive::configureBitrate(media.object)) {
            fail(QStringLiteral("官方 RTC 初始化失败")); break;
        }
        initialized = true;
        commands = std::make_unique<nativecolive::NativeCommands>(service.object);
        { std::lock_guard lock(nativeCommandMutex); activeNativeCommands = commands.get(); }
        if (feedRevoked || listener.revoked()) break;
        capture.media = media.object; capture.listener = &listener;
        QMetaObject::invokeMethod(app, [&] {
            { std::lock_guard lock(audioMutex); microphoneListener = &listener; }
            startNativeCapture(capture);
        }, Qt::BlockingQueuedConnection);
        connectAttempted = true;
        const auto connectResult = commands->connect(uid, channel, token, trace, nativecolive::VideoConnectType, nativecolive::VideoReportType);
        if (!connectResult.succeeded()) { fail(QStringLiteral("平台 RTC 连接失败")); break; }
        if (!commands->join(trace).succeeded()) { fail(QStringLiteral("平台 RTC 入会失败")); break; }
        peer.joined = true;
    }
    stopFeed(); listener.stop();
    { std::lock_guard lock(audioMutex); microphoneListener = nullptr; }
    QMetaObject::invokeMethod(app, [&] { stopAudioOutput(audioOutput); stopNativeCapture(capture); clearRemotes(); }, Qt::BlockingQueuedConnection);
    if (commands && connectAttempted) commands->leave(trace);
    { std::lock_guard lock(nativeCommandMutex); activeNativeCommands = nullptr; }
    commands.reset(); media.reset(); service.reset();
    stopping = true;
    QMetaObject::invokeMethod(app, [app] { app->quit(); }, Qt::QueuedConnection);
}
void worker(QCoreApplication *app, bool selfTest, bool ipcTest)
{
    bool initialized = false;
    bool joined = false;
    RtcPeerState peer;
    bool peerAudio = false, tracksDirty = false;
    int subscribeAttempts = 0;
    Probe offlineProbe;
    auto advance = [&] {
        if (feedRevoked) return false;
        if (peer.published) {
            bool scope = false;
            QMetaObject::invokeMethod(app, [&] { scope = pinPrivateInput() && pinPrivateAudio(); }, Qt::BlockingQueuedConnection);
            if (!scope) { fail(QStringLiteral("RTC 独立媒体输入已失效")); return false; }
        }
        if (peer.needsPublish()) {
            const auto response = api("SetPub", {{"video_track_count", 1}, {"audio_track_count", 1}, {"video_muted", false}, {"audio_muted", false}});
            if (!succeeded(response)) { fail(QStringLiteral("平台 RTC 视频发布失败")); return false; }
            if (feedRevoked) { stopFeed(); return false; }
            bool scope = false;
            QMetaObject::invokeMethod(app, [&scope] { scope = pinPrivateInput() && pinPrivateAudio(); }, Qt::BlockingQueuedConnection);
            if (!scope) { fail(QStringLiteral("无法确认独立裁剪画面，RTC 视频已停止")); return false; }
            publishing = true; peer.published = true;
            send({{"event", "connected"}});
        }
        if (peer.joined && tracksDirty) {
            const auto response = api("SetSub", {{"uid", expectedUid}, {"sub_video", peer.hasVideo}, {"sub_audio", peerAudio}, {"video_layer_index", 0}});
            if (!succeeded(response)) {
                if (++subscribeAttempts >= 10) { fail(QStringLiteral("平台 RTC 视频订阅失败")); return false; }
            } else {
                peer.subscribed = peer.hasVideo; tracksDirty = false; subscribeAttempts = 0;
                remoteVideoAllowed = peer.hasVideo; remoteAudioAllowed = peerAudio;
                const QString uid = expectedUid;
                QMetaObject::invokeMethod(app, [uid] { addRemote(uid); }, Qt::BlockingQueuedConnection);
            }
        }
        return true;
    };
    if (selfTest) {
        const auto version = api("GetVersion");
        send({{"event", "self-test-version"}, {"response", version}});
        {
            const auto init = api("Initialize", {{"uid", "1"}});
            initialized = succeeded(init);
            Probe probe;
            QJsonObject probeResult;
            if (initialized) {
                audioProbeActive = true;
                QMetaObject::invokeMethod(app, [&probe] { probe = startProbe(); }, Qt::BlockingQueuedConnection);
                QThread::msleep(250);
                if (ipcTest) {
                    offlineProbe = probe;
                    audioProbeActive = true;
                    { std::lock_guard lock(membershipMutex); localUid = "1"; expectedUid = "2"; }
                } else QMetaObject::invokeMethod(app, [&] { probeResult = finishProbe(probe); }, Qt::BlockingQueuedConnection);
            }
            send({{"event", ipcTest ? "offline-ready" : "self-test"}, {"version", version}, {"initialize", init}, {"media", probeResult}});
        }
        if (!ipcTest) queueWork({{"op", "stop"}});
    }
    while (!stopping) {
        QJsonObject command;
        { std::unique_lock lock(workMutex); workReady.wait(lock, [] { return !work.empty(); }); command = std::move(work.front()); work.pop_front(); }
        const QString operation = command.value("op").toString();
        if (operation == "stop") break;
        if (ipcTest) {
            if (operation == "probe-peer") {
                const bool accepted = acceptPeer("OnUserJoined", command.value("uid").toString());
                send({{"event", "probe-peer"}, {"accepted", accepted}});
            } else if (operation == "probe-frame") {
                QMetaObject::invokeMethod(app, [&] {
                    const QImage input = renderSource(inputSource);
                    const QImage frame = renderSource(offlineProbe.source);
                    if (!frame.isNull()) {
                        send({{"event", "probe-frame"}, {"input_pixel", input.isNull() ? "null" : input.pixelColor(input.width() / 4, input.height() / 2).name()}});
                        QByteArray payload; rtcwire::append32(payload, 1); payload.append('2');
                        rtcwire::append32(payload, static_cast<quint32>(frame.width())); rtcwire::append32(payload, static_cast<quint32>(frame.height()));
                        payload.append(reinterpret_cast<const char *>(frame.constBits()), frame.sizeInBytes());
                        writePacket(rtcwire::packet(rtcwire::Video, payload));
                    }
                }, Qt::BlockingQueuedConnection);
            } else if (operation == "probe-microphone") {
                std::lock_guard lock(audioMutex);
                send({{"event", "probe-microphone"}, {"pcm", QString::fromLatin1(probeMicrophonePcm.toBase64())},
                    {"frames", static_cast<qint64>(probeMicrophoneFrames)}, {"private_clock", obs_output_audio(offlineProbe.output) == microphoneAudio},
                    {"official_output_active", obs_output_active(offlineProbe.output)}});
                probeMicrophonePcm.clear();
            } else if (operation == "probe-remote-audio") {
                QMetaObject::invokeMethod(app, [command] {
                    remoteAudioAllowed = true;
                    addRemote("2");
                    if (remotes.empty()) { fail(QStringLiteral("离线远端音频源创建失败")); return; }
                    auto *source = remotes.front().source;
                    if (command.contains("audio_muted")) { ++remoteAudioEpoch; obs_source_set_muted(source, command.value("audio_muted").toBool()); }
                    if (command.contains("video_muted")) remoteVideoAllowed = !command.value("video_muted").toBool();
                    const auto pcm = QByteArray::fromBase64(command.value("pcm").toString().toLatin1());
                    bool uidOk = false; const auto uid = command.value("uid").toString().toULongLong(&uidOk);
                    std::array<int16_t, 960> aligned{};
                    const bool valid = rtcwire::validAudioPcm(pcm) && uidOk;
                    if (valid) std::memcpy(aligned.data(), pcm.constData(), pcm.size());
                    const auto before = remoteCapturedSamples.load();
                    const bool injected = valid && nativecolive::injectAudioProbe(GetModuleHandleW(L"obs-bilirtc.dll"), source, uid,
                        command.value("index").toInt(), aligned.data(), pcm.size() / 2, true);
                    send({{"event", "probe-remote-audio"}, {"injected", injected}, {"accepted_samples", static_cast<qint64>(remoteCapturedSamples.load() - before)}});
                    flushRemoteAudioPackets();
                }, Qt::BlockingQueuedConnection);
            } else if (operation != "peer-present" && operation != "peer-video" && operation != "peer-video-off" && operation != "peer-tracks") { fail(QStringLiteral("离线媒体自检不接受入会命令")); break; }
            continue;
        }
        if (operation == "heartbeat") { if (initialized) api("Heartbeat"); if (!advance()) break; continue; }
        if (operation == "peer-present" || operation == "peer-video") {
            peer.present = true;
            if (operation == "peer-video") { peer.hasVideo = true; tracksDirty = true; }
            if (!advance()) break;
            continue;
        }
        if (operation == "peer-video-off") {
            peer.hasVideo = false; peer.subscribed = false; remoteVideoAllowed = false; subscribeAttempts = 0; tracksDirty = true;
            send({{"event", "peer-video-off"}, {"uid", expectedUid}});
            continue;
        }
        if (operation == "peer-tracks") {
            peer.present = true; peer.hasVideo = command.value("video").toBool(); peerAudio = command.value("audio").toBool(); tracksDirty = true;
            if (!peer.hasVideo) send({{"event", "peer-video-off"}, {"uid", expectedUid}});
            if (!advance()) break;
            continue;
        }
        if (operation == "start") {
            const auto join = command.value("join").toObject();
            const auto uid = join.value("uid").toString();
            const auto token = join.value("join_token").toString();
            const auto peerUid = join.value("expected_peer_uid").toString();
            if (uid.isEmpty() || token.isEmpty() || peerUid.isEmpty() || uid == peerUid) { fail(QStringLiteral("RTC JOIN 缺少平台凭据或指定对端")); break; }
            { std::lock_guard lock(membershipMutex); localUid = uid; expectedUid = peerUid; }
            if (feedRevoked) break;
            auto response = api("Initialize", {{"uid", uid}});
            if (!succeeded(response)) { fail("官方 RTC 初始化失败"); break; }
            initialized = true;
            bool audioScope = false;
            QMetaObject::invokeMethod(app, [&] { audioScope = pinPrivateAudio(false); }, Qt::BlockingQueuedConnection);
            if (!audioScope) { fail(QStringLiteral("无法确认独立麦克风音频输入")); break; }
            // Official 6.24 and 8.15 OBS clients build Connect(role: 0, token).
            response = api("Connect", {{"role", 0}, {"token", token}});
            if (!succeeded(response)) { fail("平台 RTC 连接失败"); break; }
            response = api("JoinChannel");
            if (!succeeded(response)) { fail("平台 RTC 入会失败"); break; }
            joined = true;
            peer.joined = true;
            bool scope = false;
            QMetaObject::invokeMethod(app, [&scope] { scope = pinPrivateInput(); }, Qt::BlockingQueuedConnection);
            if (!scope) { fail(QStringLiteral("无法确认独立裁剪画面，RTC 视频已停止")); break; }
        }
    }
    if (offlineProbe.source) QMetaObject::invokeMethod(app, [&] {
        send({{"event", "offline-media"}, {"media", finishProbe(offlineProbe)}});
    }, Qt::BlockingQueuedConnection);
    stopFeed();
    if (joined) api("LeaveChannel");
    if (initialized) api("Destroy");
    stopping = true;
    QMetaObject::invokeMethod(app, [app] { app->quit(); }, Qt::QueuedConnection);
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    const int runtimeArg = args.indexOf("--runtime-root");
    const int obsArg = args.indexOf("--obs-root");
    if (runtimeArg < 0 || runtimeArg + 1 >= args.size() || obsArg < 0 || obsArg + 1 >= args.size()) return 2;
    const QString runtime = args.at(runtimeArg + 1);
    const QString obsRoot = args.at(obsArg + 1);
    const int widthArg = args.indexOf("--publish-width");
    const int heightArg = args.indexOf("--publish-height");
    if (widthArg >= 0 || heightArg >= 0) {
        if (widthArg < 0 || heightArg < 0 || widthArg + 1 >= args.size() || heightArg + 1 >= args.size()) return 2;
        bool widthOk = false, heightOk = false;
        publishSize = QSize(args.at(widthArg + 1).toInt(&widthOk), args.at(heightArg + 1).toInt(&heightOk));
        if (!widthOk || !heightOk || !rtcspec::validPublishSize(publishSize)) { fail(QStringLiteral("平台 RTC 视频尺寸无效")); return 2; }
    }
    legacyCanvasSize = publishSize;
    const bool ipcTest = args.contains("--self-test-ipc");
    const bool selfTest = args.contains("--self-test") || ipcTest;
    rtcruntime::Description description;
    const bool identified = rtcruntime::identify(runtime, &description);
    const bool currentRuntime = identified && description.backend == rtcruntime::Backend::Colive815;
    nativeBackend = currentRuntime;
    const bool nativeIpcProbe = args.contains("--probe-native-ipc");
    const bool nativeProbe = args.contains("--probe-native-init") || nativeIpcProbe || (currentRuntime && selfTest && !ipcTest);
    const bool moduleProbe = args.contains("--probe-module") || nativeProbe;
    const bool compatible = identified && (moduleProbe ? currentRuntime :
        description.backend == rtcruntime::Backend::ObsVendor092 || (currentRuntime && !ipcTest));
    if (!compatible) {
        fail(identified && description.backend == rtcruntime::Backend::Colive815 && !moduleProbe ?
            QStringLiteral("RTC 自检参数与当前组件类型不匹配") :
            QStringLiteral("官方 RTC 模块与引擎的文件校验不匹配"));
        return 7;
    }
    base_set_log_handler(discardLog, nullptr);
    if (selfTest || moduleProbe) base_set_log_handler(testLog, nullptr);
    if (!obs_startup("en-US", nullptr, nullptr)) { fail("无法启动隔离 RTC 媒体进程"); return 3; }
    obs_set_ui_task_handler(uiTask);
    const auto dataPath = QDir::fromNativeSeparators(obsRoot + "/data/libobs/").toUtf8();
    obs_add_data_path(dataPath.constData());
    obs_audio_info audio{}; audio.samples_per_sec = 48000; audio.speakers = SPEAKERS_STEREO;
    obs_reset_audio(&audio);
    if (!initializeMicrophoneAudio()) { fail(QStringLiteral("无法启动独立麦克风音频时钟")); obs_shutdown(); return 3; }
    struct MicrophoneClockOwner { ~MicrophoneClockOwner() { audio_output_close(microphoneAudio); microphoneAudio = nullptr; } } microphoneClockOwner;
    if ((selfTest || nativeProbe) && !currentRuntime) {
        audio_convert_info conversion{}; conversion.samples_per_sec = 48000; conversion.speakers = SPEAKERS_MONO; conversion.format = AUDIO_FORMAT_16BIT;
        audio_output_connect(microphoneAudio, 0, &conversion, observeMicrophone, nullptr);
    }
    const auto graphics = QDir::toNativeSeparators(obsRoot + "/bin/64bit/libobs-d3d11.dll").toUtf8();
    obs_video_info video{};
    video.graphics_module = graphics.constData(); video.fps_num = 30; video.fps_den = 1;
    video.base_width = video.output_width = static_cast<uint32_t>(publishSize.width());
    video.base_height = video.output_height = static_cast<uint32_t>(publishSize.height());
    video.output_format = VIDEO_FORMAT_NV12; video.colorspace = VIDEO_CS_709; video.range = VIDEO_RANGE_PARTIAL;
    video.gpu_conversion = true; video.scale_type = OBS_SCALE_BICUBIC;
    const int videoResult = obs_reset_video(&video);
    if (videoResult != OBS_VIDEO_SUCCESS) { fail(QStringLiteral("隔离 RTC 图形设备初始化失败（%1）").arg(videoResult)); obs_shutdown(); return 4; }
    if (!currentRuntime) initializeVendorApi();
    registerInput();
    const auto pluginDir = QDir::toNativeSeparators(runtime + "/plugins").toStdWString();
    AddDllDirectory(pluginDir.c_str());
    const auto enginePath = QDir::toNativeSeparators(description.enginePath).toStdWString();
    HMODULE engine = LoadLibraryExW(enginePath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!engine) { fail("无法加载配套的官方 RTC 引擎"); obs_shutdown(); return 5; }
    HMODULE curl = nullptr;
    if (currentRuntime) {
        const auto curlPath = QDir::toNativeSeparators(runtime + "/libcurl.dll").toStdWString();
        curl = LoadLibraryExW(curlPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!curl) { fail("无法加载配套的官方 RTC 网络运行库"); obs_shutdown(); FreeLibrary(engine); return 5; }
    }
    obs_module_t *module = nullptr;
    const auto modulePath = QDir::toNativeSeparators(description.modulePath).toUtf8();
    const auto moduleData = QDir::toNativeSeparators(runtime + (currentRuntime ? "/data/plugins/rtc-colive" : "/data/obs-plugins/obs-bilirtc")).toUtf8();
    if (obs_open_module(&module, modulePath.constData(), moduleData.constData()) != MODULE_SUCCESS || !obs_init_module(module)) {
        fail("无法加载配套的官方 RTC OBS 模块"); obs_shutdown(); FreeLibrary(engine); if (curl) FreeLibrary(curl); return 6;
    }
    if (currentRuntime && !nativecolive::registerAudioOutput(GetModuleHandleW(QDir::toNativeSeparators(description.modulePath).toStdWString().c_str()), observeNativeMicrophone)) {
        fail(QStringLiteral("官方 RTC 音频输出注册失败")); obs_shutdown(); FreeLibrary(engine); if (curl) FreeLibrary(curl); return 6;
    }
    inputSource = obs_source_create_private("livehime_private_rtc_input", "Private cropped input", nullptr);
    inputScene = obs_scene_create_private("Private RTC input scene");
    obs_scene_add(inputScene, inputSource);
    obs_frontend_set_current_scene(obs_scene_get_source(inputScene));
    QImage initial(publishSize, QImage::Format_ARGB32); initial.fill(Qt::black);
    QByteArray initialData; rtcwire::append32(initialData, static_cast<quint32>(publishSize.width())); rtcwire::append32(initialData, static_cast<quint32>(publishSize.height()));
    initialData.append(reinterpret_cast<const char *>(initial.constBits()), initial.sizeInBytes());
    inputFrame(initialData);
    if (moduleProbe) {
        auto result = probeCurrentModule();
        result["audio_output_registration"] = nativecolive::audioOutputAdapted ? "host-sized-official-callback-adapter" : "native-registration";
        nativecolive::NativeListener nativeListener;
        nativecolive::Shared nativeService;
        nativecolive::Shared nativeMedia;
        bool nativeReady = false;
        obs_source_t *nativeSource = nullptr;
        obs_output_t *nativeAudioOutput = nullptr;
        RemoteAudioState probeAudio; probeAudio.uid = 2; probeAudio.listener = &nativeListener;
        if (nativeProbe) {
            const auto moduleHandle = GetModuleHandleW(QDir::toNativeSeparators(description.modulePath).toStdWString().c_str());
            nativecolive::Shared listenerArgument;
            nativeListener.configurePeers(1, 2); nativeListener.cloneForFactory(listenerArgument);
            nativeReady = nativecolive::initializeOffline(moduleHandle, nativeService, listenerArgument) && nativeSdkInitialized.load();
            result["sdk_initialized"] = nativeReady;
            send({{"event", "native-initialized"}, {"sdk_initialized", nativeReady}});
            if (nativeReady) {
                auto *settings = obs_data_create(); obs_data_set_int(settings, "uid", 2); obs_data_set_bool(settings, "video_only", false);
                obs_data_set_int(settings, "video_index", 0); obs_data_set_int(settings, "audio_index", 0);
                nativeSource = obs_source_create_private("rtc_colive_source", "Native offline source input", settings);
                if (nativeSource) obs_source_update(nativeSource, settings);
                obs_data_release(settings);
                result["native_source_created"] = nativeSource != nullptr;
                if (nativeSource) {
                    obs_source_set_audio_mixers(nativeSource, 0);
                    obs_source_add_audio_capture_callback(nativeSource, captureRemoteAudio, &probeAudio);
                    auto *object = static_cast<nativecolive::ListenerObject *>(nativeListener.owner().object);
                    auto *table = *reinterpret_cast<nativecolive::ListenerVtable **>(object);
                    std::array<uint8_t, 24> publication{}; publication[0] = publication[1] = 1;
                    table->userPublished(object, 2, publication.data());
                    remoteAudioAllowed = true; remoteVideoAllowed = true; audioProbeActive = true;
                    { std::lock_guard lock(audioMutex); microphoneListener = &nativeListener; }
                    nativeAudioOutput = startNativeAudioOutput();
                    result["private_audio_clock"] = nativeAudioOutput && obs_output_audio(nativeAudioOutput) == microphoneAudio;
                    result["official_audio_output_active"] = nativeAudioOutput && obs_output_active(nativeAudioOutput);
                }
                if (nativeSource && nativecolive::getMedia(moduleHandle, nativeMedia) && nativecolive::configureBitrate(nativeMedia.object)) {
                    result["bitrate_configured"] = true;
                    QImage marker(publishSize, QImage::Format_ARGB32); marker.fill(Qt::red);
                    { QPainter painter(&marker); painter.fillRect(marker.width() / 2, 0, marker.width() / 2, marker.height(), Qt::blue); }
                    QByteArray markerData; rtcwire::append32(markerData, static_cast<quint32>(marker.width())); rtcwire::append32(markerData, static_cast<quint32>(marker.height()));
                    markerData.append(reinterpret_cast<const char *>(marker.constBits()), marker.sizeInBytes()); inputFrame(markerData);
                    NativePublishCapture probe; probe.media = nativeMedia.object; probe.probeSource = nativeSource;
                    startNativeCapture(probe);
                    result["private_input_scope"] = activeNativeCapture == &probe && obs_obj_is_private(inputSource) &&
                        obs_obj_is_private(obs_scene_get_source(inputScene));
                    inputFrame(markerData);
                    // Like production captureRemotes(), consume the async
                    // native source on every tick. A lone injected frame can
                    // otherwise expire before the final readback.
                    QTimer probeRender;
                    QObject::connect(&probeRender, &QTimer::timeout, &app, [nativeSource] { renderSource(nativeSource); captureRemotes(); });
                    probeRender.start(10);
                    if (nativeIpcProbe) {
                        { std::lock_guard lock(membershipMutex); localUid = "1"; expectedUid = "2"; }
                        std::thread inspector(inspectNativeInput, &app, nativeSource, moduleHandle, &nativeListener, nativeAudioOutput);
                        std::thread input(readInput, &app);
                        send({{"event", "offline-ready"}, {"sdk_initialized", true}, {"join_attempted", false}});
                        app.exec(); inspector.join(); CancelSynchronousIo(input.native_handle()); input.join();
                    } else { QTimer::singleShot(350, &app, &QCoreApplication::quit); app.exec(); }
                    probeRender.stop();
                    stopNativeCapture(probe);
                    const QImage image = renderSource(nativeSource);
                    const QColor left = image.isNull() ? QColor{} : image.pixelColor(0, 0);
                    const QColor right = image.isNull() ? QColor{} : image.pixelColor(image.width() - 1, image.height() - 1);
                    result["native_source_frame_readback"] = image.size() == publishSize &&
                        (nativeIpcProbe || (left.red() > 240 && left.blue() < 16 && right.blue() > 240 && right.red() < 16));
                    result["native_media_callback_frames"] = static_cast<qint64>(probe.frames);
                    result["source_frame_origin"] = "offline-obs-i420-source-input";
                    result["width"] = image.width(); result["height"] = image.height();
                }
            }
        }
        result["official_audio_callback_frames"] = static_cast<qint64>(nativecolive::audioCallbackFrames.load());
        send({{"event", "module-probe"}, {"package_version", description.packageVersion}, {"sdk_version", description.sdkVersion}, {"stages", result}});
        if (selfTest) send({{"event", "self-test"}, {"backend", "native-colive-8.15"}, {"initialize", QJsonObject{{"status", nativeReady ? 0 : 1}}},
            {"media", QJsonObject{{"scope", result.value("private_input_scope")}, {"pixels", result.value("native_source_frame_readback")},
                {"native_i420_input", result.value("native_media_callback_frames").toInteger() > 0}, {"bitrate_configured", result.value("bitrate_configured")},
                {"capture_frames", result.value("native_media_callback_frames")}}}});
        stopAudioOutput(nativeAudioOutput);
        { std::lock_guard lock(audioMutex); microphoneListener = nullptr; }
        if (nativeSource) {
            probeAudio.active = false;
            obs_source_remove_audio_capture_callback(nativeSource, captureRemoteAudio, &probeAudio);
        }
        { std::lock_guard lock(audioMutex); remoteAudioPackets.clear(); }
        obs_source_release(nativeSource);
        obs_enter_graphics(); gs_stagesurface_destroy(stage); gs_texrender_destroy(render); obs_leave_graphics();
        nativeListener.stop(); nativeMedia.reset(); nativeService.reset();
        livehime_rtc_frontend_clear();
        obs_scene_release(inputScene); obs_source_release(inputSource);
        obs_shutdown(); FreeLibrary(engine); if (curl) FreeLibrary(curl);
        send({{"event", "stopped"}});
        if (nativeIpcProbe) return nativeReady ? 0 : 9;
        if (nativeProbe) return nativeReady && result.value("native_source_frame_readback").toBool() && result.value("native_media_callback_frames").toInteger() > 0 ? 0 : 9;
        return result.value("source_registered").toBool() &&
            result.value("encoder_registered").toBool() && result.value("native_service_required").toBool() ? 0 : 8;
    }
    if (!currentRuntime) {
        livehime_rtc_frontend_event(OBS_FRONTEND_EVENT_FINISHED_LOADING);
        std::lock_guard lock(vendorMutex); if (!vendorCallback.callback) { fail("官方 RTC 模块未注册媒体接口"); return 7; }
    }
    send({{"event", "ready"}, {"runtime", currentRuntime ? "rtc-colive 8.15 / BiliRTC 2.7.10.65" : "obs-bilirtc 0.9.2.2 / BiliRTC 2.2.12.0"}});
    QTimer frames; QObject::connect(&frames, &QTimer::timeout, &app, captureRemotes); frames.start(33);
    std::thread apiThread;
    if (currentRuntime) apiThread = std::thread(nativeWorker, &app, GetModuleHandleW(QDir::toNativeSeparators(description.modulePath).toStdWString().c_str()));
    else apiThread = std::thread(worker, &app, selfTest, ipcTest);
    std::thread inputThread;
    if (!selfTest || ipcTest) inputThread = std::thread(readInput, &app);
    app.exec();
    frames.stop();
    apiThread.join();
    if (inputThread.joinable()) { CancelSynchronousIo(inputThread.native_handle()); inputThread.join(); }
    clearRemotes();
    obs_enter_graphics(); gs_stagesurface_destroy(stage); gs_texrender_destroy(render); obs_leave_graphics();
    livehime_rtc_frontend_event(OBS_FRONTEND_EVENT_EXIT);
    livehime_rtc_frontend_clear();
    obs_scene_release(inputScene); obs_source_release(inputSource);
    obs_shutdown();
    if (websocketPh) proc_handler_destroy(websocketPh);
    FreeLibrary(engine);
    if (curl) FreeLibrary(curl);
    send({{"event", "stopped"}});
    return 0;
}
