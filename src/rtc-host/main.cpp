#include "frontend.hpp"
#include "wire.hpp"
#include "peer-state.hpp"
#include "runtime-manifest.hpp"
#include "video-spec.hpp"
#include "native-colive.hpp"
#include "native-video.hpp"
#include "native-commands.hpp"
#include "native-listener.hpp"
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

using namespace livehime;
namespace {
std::mutex outputMutex;
std::atomic_bool stopping = false;
std::atomic_bool publishing = false;
std::atomic_bool feedRevoked = false;
std::atomic_bool nativeSdkInitialized = false;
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
bool acceptPeer(const QString &event, const QString &uid, bool hasVideo = false)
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
    if (event == "OnUserPub") queueWork({{"op", hasVideo ? "peer-video" : "peer-video-off"}});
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
        acceptPeer(event, uid, object.value("has_video").toBool());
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
}
struct Remote { QString uid; obs_source_t *source = nullptr; };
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
void captureRemotes()
{
    if (stopping) return;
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

struct Probe {
    obs_source_t *source = nullptr;
    obs_view_t *view = nullptr;
    video_t *video = nullptr;
    obs_output_t *output = nullptr;
    bool scope = false;
    bool outputStarted = false;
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
        obs_output_set_media(probe.output, probe.video, obs_get_audio());
        probe.outputStarted = obs_output_start(probe.output);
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
        {"raw_output_started", probe.outputStarted}, {"raw_output_active", active}, {"frames", static_cast<qint64>(frames)}};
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
        } else if (type == rtcwire::Json) {
            auto object = QJsonDocument::fromJson(bytes).object();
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
void addRemote(const QString &uid, const char *sourceId = "bilirtc_source")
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
    obs_data_set_bool(settings, "video_only", true);
    auto *source = obs_source_create_private(sourceId, "Private remote RTC video", settings);
    if (source) obs_source_update(source, settings);
    obs_data_release(settings);
    if (source) {
        obs_source_inc_showing(source); obs_source_inc_active(source);
        remotes.push_back({uid, source});
    }
}
void clearRemotes()
{
    for (const auto &remote : remotes) {
        obs_source_dec_active(remote.source); obs_source_dec_showing(remote.source); obs_source_release(remote.source);
    }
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
void inspectNativeInput(QCoreApplication *app, obs_source_t *source)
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
                    QByteArray payload; rtcwire::append32(payload, 1); payload.append('2');
                    rtcwire::append32(payload, static_cast<quint32>(frame.width())); rtcwire::append32(payload, static_cast<quint32>(frame.height()));
                    payload.append(reinterpret_cast<const char *>(frame.constBits()), frame.sizeInBytes()); writePacket(rtcwire::packet(rtcwire::Video, payload));
                } else send({{"event", "probe-frame-pending"}});
            }, Qt::BlockingQueuedConnection);
        } else if (operation == "probe-peer") {
            send({{"event", "probe-peer"}, {"accepted", acceptPeer("OnUserJoined", command.value("uid").toString())}});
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
    RtcPeerState peer;
    bool initialized = false, connectAttempted = false, advertisedVideo = false;
    uint64_t peerUid = 0;
    int subscribeAttempts = 0;
    auto nextSubscribe = std::chrono::steady_clock::time_point{};
    const std::string trace = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    auto clearRemoteVideo = [&] {
        peer.hasVideo = false; peer.subscribed = false; subscribeAttempts = 0; nextSubscribe = {};
        QMetaObject::invokeMethod(app, [] { clearRemotes(); }, Qt::BlockingQueuedConnection);
        send({{"event", "peer-video-off"}, {"uid", expectedUid}});
    };
    auto advance = [&] {
        if (feedRevoked || listener.revoked()) return false;
        if (peer.needsPublish()) {
            QSize size;
            QMetaObject::invokeMethod(app, [&] { size = publishSize; }, Qt::BlockingQueuedConnection);
            if (!commands->publishVideo(size.width(), size.height(), trace).succeeded()) {
                fail(QStringLiteral("平台 RTC 视频发布失败")); return false;
            }
            if (feedRevoked || listener.revoked()) return false;
            peer.published = true; publishing = true;
            send({{"event", "connected"}});
        }
        if (peer.needsSubscribe() && std::chrono::steady_clock::now() >= nextSubscribe) {
            if (!commands->subscribeVideo(peerUid, trace).succeeded()) {
                nextSubscribe = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                if (++subscribeAttempts >= 10) { fail(QStringLiteral("平台 RTC 视频订阅失败")); return false; }
            } else {
                if (feedRevoked || listener.revoked()) return false;
                peer.subscribed = true; subscribeAttempts = 0;
                const QString uid = expectedUid;
                QMetaObject::invokeMethod(app, [uid] { addRemote(uid, "rtc_colive_source"); }, Qt::BlockingQueuedConnection);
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
                    if (!peer.hasVideo) clearRemoteVideo();
                    break;
                case nativecolive::ListenerEventKind::UserUnpublished: advertisedVideo = false; clearRemoteVideo(); break;
                case nativecolive::ListenerEventKind::UserVideoMute:
                    if (event.flag) clearRemoteVideo(); else peer.hasVideo = advertisedVideo;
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
        QMetaObject::invokeMethod(app, [&] { startNativeCapture(capture); }, Qt::BlockingQueuedConnection);
        connectAttempted = true;
        const auto connectResult = commands->connect(uid, channel, token, trace, nativecolive::VideoConnectType, nativecolive::VideoReportType);
        if (!connectResult.succeeded()) { fail(QStringLiteral("平台 RTC 连接失败")); break; }
        if (!commands->join(trace).succeeded()) { fail(QStringLiteral("平台 RTC 入会失败")); break; }
        peer.joined = true;
    }
    stopFeed(); listener.stop();
    QMetaObject::invokeMethod(app, [&] { stopNativeCapture(capture); clearRemotes(); }, Qt::BlockingQueuedConnection);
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
    int subscribeAttempts = 0;
    Probe offlineProbe;
    auto advance = [&] {
        if (feedRevoked) return false;
        if (peer.needsPublish()) {
            const auto response = api("SetPub", {{"video_track_count", 1}, {"audio_track_count", 0}, {"video_muted", false}, {"audio_muted", true}});
            if (!succeeded(response)) { fail(QStringLiteral("平台 RTC 视频发布失败")); return false; }
            if (feedRevoked) { stopFeed(); return false; }
            bool scope = false;
            QMetaObject::invokeMethod(app, [&scope] { scope = pinPrivateInput(); }, Qt::BlockingQueuedConnection);
            if (!scope) { fail(QStringLiteral("无法确认独立裁剪画面，RTC 视频已停止")); return false; }
            publishing = true; peer.published = true;
            send({{"event", "connected"}});
        }
        if (peer.needsSubscribe()) {
            const auto response = api("SetSub", {{"uid", expectedUid}, {"sub_video", true}, {"sub_audio", false}, {"video_layer_index", 0}});
            if (!succeeded(response)) {
                if (++subscribeAttempts >= 10) { fail(QStringLiteral("平台 RTC 视频订阅失败")); return false; }
            } else {
                peer.subscribed = true; subscribeAttempts = 0;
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
                QMetaObject::invokeMethod(app, [&probe] { probe = startProbe(); }, Qt::BlockingQueuedConnection);
                QThread::msleep(250);
                if (ipcTest) {
                    offlineProbe = probe;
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
                    const QImage frame = renderSource(offlineProbe.source);
                    if (!frame.isNull()) {
                        QByteArray payload; rtcwire::append32(payload, 1); payload.append('2');
                        rtcwire::append32(payload, static_cast<quint32>(frame.width())); rtcwire::append32(payload, static_cast<quint32>(frame.height()));
                        payload.append(reinterpret_cast<const char *>(frame.constBits()), frame.sizeInBytes());
                        writePacket(rtcwire::packet(rtcwire::Video, payload));
                    }
                }, Qt::BlockingQueuedConnection);
            } else if (operation != "peer-present" && operation != "peer-video" && operation != "peer-video-off") { fail(QStringLiteral("离线媒体自检不接受入会命令")); break; }
            continue;
        }
        if (operation == "heartbeat") { if (initialized) api("Heartbeat"); if (!advance()) break; continue; }
        if (operation == "peer-present" || operation == "peer-video") {
            peer.present = true;
            if (operation == "peer-video") peer.hasVideo = true;
            if (!advance()) break;
            continue;
        }
        if (operation == "peer-video-off") {
            peer.hasVideo = false; peer.subscribed = false; subscribeAttempts = 0;
            QMetaObject::invokeMethod(app, [] { clearRemotes(); }, Qt::BlockingQueuedConnection);
            send({{"event", "peer-video-off"}, {"uid", expectedUid}});
            continue;
        }
        if (operation == "start") {
            const auto join = command.value("join").toObject();
            const auto uid = join.value("uid").toString();
            const auto token = join.value("join_token").toString();
            const auto peerUid = join.value("expected_peer_uid").toString();
            if (uid.isEmpty() || token.isEmpty() || peerUid.isEmpty() || uid == peerUid) { fail(QStringLiteral("RTC JOIN 缺少平台凭据或指定对端")); break; }
            { std::lock_guard lock(membershipMutex); localUid = uid; expectedUid = peerUid; }
            feedRevoked = false;
            auto response = api("Initialize", {{"uid", uid}});
            if (!succeeded(response)) { fail("官方 RTC 初始化失败"); break; }
            initialized = true;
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
        nativecolive::NativeListener nativeListener;
        nativecolive::Shared nativeService;
        nativecolive::Shared nativeMedia;
        bool nativeReady = false;
        obs_source_t *nativeSource = nullptr;
        if (nativeProbe) {
            const auto moduleHandle = GetModuleHandleW(QDir::toNativeSeparators(description.modulePath).toStdWString().c_str());
            nativecolive::Shared listenerArgument;
            nativeListener.configurePeers(1, 2); nativeListener.cloneForFactory(listenerArgument);
            nativeReady = nativecolive::initializeOffline(moduleHandle, nativeService, listenerArgument) && nativeSdkInitialized.load();
            result["sdk_initialized"] = nativeReady;
            send({{"event", "native-initialized"}, {"sdk_initialized", nativeReady}});
            if (nativeReady) {
                auto *settings = obs_data_create(); obs_data_set_int(settings, "uid", 2); obs_data_set_bool(settings, "video_only", true);
                obs_data_set_int(settings, "video_index", 0); obs_data_set_int(settings, "audio_index", 0);
                nativeSource = obs_source_create_private("rtc_colive_source", "Native offline source input", settings);
                if (nativeSource) obs_source_update(nativeSource, settings);
                obs_data_release(settings);
                result["native_source_created"] = nativeSource != nullptr;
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
                    QObject::connect(&probeRender, &QTimer::timeout, &app, [nativeSource] { renderSource(nativeSource); });
                    probeRender.start(10);
                    if (nativeIpcProbe) {
                        { std::lock_guard lock(membershipMutex); localUid = "1"; expectedUid = "2"; }
                        std::thread inspector(inspectNativeInput, &app, nativeSource);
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
        send({{"event", "module-probe"}, {"package_version", description.packageVersion}, {"sdk_version", description.sdkVersion}, {"stages", result}});
        if (selfTest) send({{"event", "self-test"}, {"backend", "native-colive-8.15"}, {"initialize", QJsonObject{{"status", nativeReady ? 0 : 1}}},
            {"media", QJsonObject{{"scope", result.value("private_input_scope")}, {"pixels", result.value("native_source_frame_readback")},
                {"native_i420_input", result.value("native_media_callback_frames").toInteger() > 0}, {"bitrate_configured", result.value("bitrate_configured")},
                {"capture_frames", result.value("native_media_callback_frames")}}}});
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
