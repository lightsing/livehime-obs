#include "video-link-media.hpp"

#include <obs.h>
#include <graphics/graphics.h>
#include <graphics/vec4.h>

#include <QPainter>
#include <QPointer>
#include <QObject>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

namespace livehime {
namespace {
constexpr int MaxWidth = 640;
constexpr int MaxHeight = 360;

bool validCrop(const QRectF &r)
{
    return std::isfinite(r.x()) && std::isfinite(r.y()) &&
           std::isfinite(r.width()) && std::isfinite(r.height()) &&
           r.x() >= 0 && r.y() >= 0 && r.width() > 0 && r.height() > 0 &&
           r.x() + r.width() <= 1 && r.y() + r.height() <= 1;
}

QSize boundedSize(int width, int height, QSize maximum = QSize(MaxWidth, MaxHeight))
{
    const double scale = std::min({1.0, double(maximum.width()) / width, double(maximum.height()) / height});
    return {std::max(1, int(width * scale)), std::max(1, int(height * scale))};
}

bool supportedColor(video_colorspace space)
{
    return space == VIDEO_CS_DEFAULT || space == VIDEO_CS_601 ||
           space == VIDEO_CS_709 || space == VIDEO_CS_SRGB;
}

bool supportedFormat(video_format format)
{
    switch (format) {
    case VIDEO_FORMAT_I010:
    case VIDEO_FORMAT_P010:
    case VIDEO_FORMAT_I210:
    case VIDEO_FORMAT_I412:
    case VIDEO_FORMAT_YA2L:
    case VIDEO_FORMAT_P216:
    case VIDEO_FORMAT_P416:
        return false;
    default:
        return true;
    }
}

void clearBlack()
{
    vec4 black;
    vec4_set(&black, 0, 0, 0, 1);
    gs_clear(GS_CLEAR_COLOR, &black, 1, 0);
}

void drawTexture(gs_texture_t *texture, uint32_t width, uint32_t height)
{
    auto *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(effect, "image"), texture);
    while (gs_effect_loop(effect, "Draw"))
        gs_draw_sprite(texture, 0, width, height);
}

void drawFitted(gs_texture_t *texture, float x, float width, float height)
{
    if (!texture)
        return;
    const float tw = float(gs_texture_get_width(texture));
    const float th = float(gs_texture_get_height(texture));
    const float scale = std::min(width / tw, height / th);
    const auto w = std::max(1U, uint32_t(tw * scale));
    const auto h = std::max(1U, uint32_t(th * scale));
    gs_matrix_push();
    gs_matrix_translate3f(x + (width - float(w)) / 2, (height - float(h)) / 2, 0);
    drawTexture(texture, w, h);
    gs_matrix_pop();
}
} // namespace

struct VideoLinkMedia::Impl {
    mutable std::mutex mutex;
    std::condition_variable wake;
    bool running = false;
    bool registered = false;
    QRectF crop;
    uint64_t cropRevision = 0;
    QSize maximumCaptureSize{1280, 720};
    int captureFps = 30;
    QString error;
    QImage remote;
    QImage pending;
    quint64 pendingRevision = 0;
    std::function<void(CapturedFrame)> sink;
    std::thread worker;
    QPointer<QObject> previewReceiver;
    std::function<void(QImage)> previewReady;
    std::shared_ptr<std::atomic<uint64_t>> previewSequence = std::make_shared<std::atomic<uint64_t>>(0);
    QObject previewMailbox; // lives on the owning UI thread until callback removal

    // Only accessed with OBS graphics ownership, after callback registration or
    // after synchronous callback removal during stop().
    gs_texrender_t *cropped = nullptr;
    gs_stagesurf_t *stage = nullptr;
    gs_texture_t *remoteTexture = nullptr;
    gs_texture_t *cleanProgram = nullptr;
    gs_texture_t *roiTexture = nullptr;
    QSize stageSize;
    qint64 remoteKey = 0;
    std::chrono::steady_clock::time_point lastSample{};

    void fail(const QString &message)
    {
        std::lock_guard lock(mutex);
        error = message;
        pending = {};
    }

    void deliver()
    {
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [this] { return !running || !pending.isNull(); });
            if (!running)
                return;
            CapturedFrame frame{std::move(pending), pendingRevision};
            auto callback = sink;
            lock.unlock();
            try {
                callback(std::move(frame));
            } catch (...) {
                fail(QStringLiteral("连麦视频发送失败，请断开后重连。"));
            }
            lock.lock();
        }
    }

    static void rendered(void *context) { static_cast<Impl *>(context)->render(); }

    void postPreview(QPointer<QObject> receiver, std::function<void(QImage)> ready, uint64_t revision, QImage image)
    {
        if (!receiver || !ready)
            return;
        auto sequence = previewSequence;
        QMetaObject::invokeMethod(&previewMailbox, [sequence, revision, receiver, ready = std::move(ready),
                                           image = std::move(image)]() mutable {
            if (receiver && sequence->load() == revision)
                ready(std::move(image));
        }, Qt::QueuedConnection);
    }

    bool ensureTexture(gs_texture_t *&texture, uint32_t width, uint32_t height, gs_color_format format)
    {
        if (texture && (gs_texture_get_width(texture) != width || gs_texture_get_height(texture) != height ||
                        gs_texture_get_color_format(texture) != format)) {
            gs_texture_destroy(texture);
            texture = nullptr;
        }
        if (!texture)
            texture = gs_texture_create(width, height, format, 1, nullptr, GS_RENDER_TARGET);
        return texture != nullptr;
    }

    QImage readBounded(gs_texture_t *source, QSize maximum = QSize(MaxWidth, MaxHeight))
    {
        const auto sw = gs_texture_get_width(source);
        const auto sh = gs_texture_get_height(source);
        const QSize size = boundedSize(int(sw), int(sh), maximum);
        gs_texrender_reset(cropped);
        if (!gs_texrender_begin(cropped, uint32_t(size.width()), uint32_t(size.height()))) {
            fail(QStringLiteral("无法创建连麦视频纹理，请检查显卡资源后重连。"));
            return {};
        }
        clearBlack();
        gs_ortho(0, float(sw), 0, float(sh), -100, 100);
        drawTexture(source, sw, sh);
        gs_texrender_end(cropped);
        if (stageSize != size || !stage) {
            gs_stagesurface_destroy(stage);
            stage = gs_stagesurface_create(uint32_t(size.width()), uint32_t(size.height()), GS_RGBA);
            stageSize = size;
        }
        if (!stage) {
            fail(QStringLiteral("无法分配连麦视频读回缓冲区，请重连。"));
            return {};
        }
        gs_stage_texture(stage, gs_texrender_get_texture(cropped));
        uint8_t *pixels = nullptr;
        uint32_t stride = 0;
        if (!gs_stagesurface_map(stage, &pixels, &stride)) {
            fail(QStringLiteral("无法读取连麦画面，请检查显卡后重连。"));
            return {};
        }
        QImage frame(size, QImage::Format_RGBA8888);
        if (!frame.isNull() && stride >= uint32_t(size.width() * 4)) {
            for (int y = 0; y < size.height(); ++y)
                std::memcpy(frame.scanLine(y), pixels + size_t(y) * stride, size_t(size.width()) * 4);
        } else {
            frame = {};
            fail(QStringLiteral("无法分配连麦视频帧，请重试。"));
        }
        gs_stagesurface_unmap(stage);
        return frame;
    }

    void render()
    {
        // OBS invokes rendered callbacks for every video mix, including private
        // views. Only the main canvas render target is ours to read and modify.
        auto *program = obs_get_main_texture();
        if (!program || gs_get_render_target() != program)
            return;

        QRectF selected;
        uint64_t revision;
        QImage incoming;
        bool active;
        QPointer<QObject> receiver;
        std::function<void(QImage)> ready;
        uint64_t previewRevision;
        QSize captureSize;
        int fps;
        {
            std::lock_guard lock(mutex);
            active = running;
            if (!active && !previewReady)
                return;
            selected = active ? crop : QRectF(0, 0, 1, 1);
            revision = cropRevision;
            incoming = remote;
            receiver = previewReceiver;
            ready = std::move(previewReady);
            previewRevision = previewSequence->load();
            captureSize = maximumCaptureSize;
            fps = captureFps;
        }

        if (gs_get_color_space() != GS_CS_SRGB ||
            (gs_texture_get_color_format(program) != GS_RGBA &&
             gs_texture_get_color_format(program) != GS_BGRA)) {
            fail(QStringLiteral("连麦仅支持 SDR 8 位画布，请将 OBS 色彩空间设为 Rec.709 / sRGB 后重连。"));
            postPreview(receiver, std::move(ready), previewRevision, {});
            return;
        }
        if (active && !validCrop(selected)) {
            fail(QStringLiteral("裁剪区域无效，请在主画布内重新选择分享范围。"));
            postPreview(receiver, std::move(ready), previewRevision, {});
            return;
        }

        const auto width = gs_texture_get_width(program);
        const auto height = gs_texture_get_height(program);
        // Round inward: never sample a pixel outside the selected rectangle.
        const int left = int(std::ceil(selected.x() * width));
        const int top = int(std::ceil(selected.y() * height));
        const int right = int(std::floor((selected.x() + selected.width()) * width));
        const int bottom = int(std::floor((selected.y() + selected.height()) * height));
        if (active && (left >= right || top >= bottom)) {
            fail(QStringLiteral("裁剪区域小于一个像素，请扩大分享范围。"));
            postPreview(receiver, std::move(ready), previewRevision, {});
            return;
        }

        const bool previousSrgb = gs_framebuffer_srgb_enabled();
        gs_enable_framebuffer_srgb(true);
        gs_blend_state_push();
        gs_enable_blending(true);
        gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

        if (ready && receiver) {
            auto image = readBounded(program);
            image.setText(QStringLiteral("livehime.program.width"), QString::number(width));
            image.setText(QStringLiteral("livehime.program.height"), QString::number(height));
            postPreview(receiver, std::move(ready), previewRevision, std::move(image));
        }

        const auto now = std::chrono::steady_clock::now();
        bool captureOk = true;
        if (active && now - lastSample >= std::chrono::microseconds(1000000 / fps)) {
            lastSample = now;
            // Copy exactly the inward-rounded ROI first. Scaling this isolated
            // texture clamps bilinear taps to ROI edges, so even boundary pixels
            // can never interpolate private pixels outside the selected area.
            const auto format = gs_texture_get_color_format(program);
            if (ensureTexture(roiTexture, uint32_t(right - left), uint32_t(bottom - top), format)) {
                gs_copy_texture_region(roiTexture, 0, 0, program, uint32_t(left), uint32_t(top),
                                       uint32_t(right - left), uint32_t(bottom - top));
                QImage frame = readBounded(roiTexture, captureSize);
                captureOk = !frame.isNull();
                {
                    std::lock_guard lock(mutex);
                    if (running && revision == cropRevision && captureOk) {
                        pending = std::move(frame); // one frame, never a growing queue
                        pendingRevision = revision;
                    }
                }
                wake.notify_one();
            } else {
                captureOk = false;
                fail(QStringLiteral("无法创建连麦裁剪纹理，请检查显卡资源。"));
            }
        }

        if (active && incoming.cacheKey() != remoteKey) {
            gs_texture_destroy(remoteTexture);
            remoteTexture = nullptr;
            remoteKey = incoming.cacheKey();
            if (!incoming.isNull()) {
                const uint8_t *pixels = incoming.constBits();
                remoteTexture = gs_texture_create(uint32_t(incoming.width()), uint32_t(incoming.height()),
                                                  GS_RGBA, 1, &pixels, 0);
                if (!remoteTexture) {
                    remoteKey = 0; // retry the same frame on the next render
                    fail(QStringLiteral("无法创建对方的视频纹理，请检查显卡资源。"));
                }
            }
        }

        // No peer / errors: leave the audience's original Program untouched.
        // Local on-air pane keeps full Program resolution; RTC crop is separate.
        if (active && captureOk && !incoming.isNull() && remoteTexture) {
            if (ensureTexture(cleanProgram, width, height, gs_texture_get_color_format(program))) {
                gs_copy_texture(cleanProgram, program);
                gs_projection_push();
                gs_matrix_push();
                gs_matrix_identity();
                gs_ortho(0, float(width), 0, float(height), -100, 100);
                clearBlack();
                drawFitted(cleanProgram, 0, float(width) / 2, float(height));
                drawFitted(remoteTexture, float(width) / 2, float(width) / 2, float(height));
                gs_matrix_pop();
                gs_projection_pop();
            } else {
                fail(QStringLiteral("无法创建连麦合成纹理，请检查显卡资源。"));
            }
        }
        gs_blend_state_pop();
        gs_enable_framebuffer_srgb(previousSrgb);
    }

    void destroyGraphics()
    {
        gs_texrender_destroy(cropped);
        gs_stagesurface_destroy(stage);
        gs_texture_destroy(remoteTexture);
        gs_texture_destroy(cleanProgram);
        gs_texture_destroy(roiTexture);
        cropped = nullptr;
        stage = nullptr;
        remoteTexture = nullptr;
        cleanProgram = nullptr;
        roiTexture = nullptr;
        stageSize = {};
        remoteKey = 0;
        lastSample = {};
    }
};

VideoLinkMedia::VideoLinkMedia() : d(std::make_unique<Impl>()) {}
VideoLinkMedia::~VideoLinkMedia() { stop(); }

bool VideoLinkMedia::setCaptureFormat(QSize maximumSize, int framesPerSecond)
{
    if (maximumSize.width() < 64 || maximumSize.height() < 64 ||
        maximumSize.width() > 1920 || maximumSize.height() > 1920 ||
        qint64(maximumSize.width()) * maximumSize.height() > 1920 * 1080 ||
        maximumSize.width() % 4 || maximumSize.height() % 2 ||
        framesPerSecond < 1 || framesPerSecond > 60) {
        d->fail(QStringLiteral("连麦视频规格无效，请使用不超过 2073600 像素、每边 64–1920 像素、1–60 FPS 的格式。"));
        return false;
    }
    std::lock_guard lock(d->mutex);
    if (d->maximumCaptureSize == maximumSize && d->captureFps == framesPerSecond) return true;
    d->maximumCaptureSize = maximumSize;
    d->captureFps = framesPerSecond;
    ++d->cropRevision;
    d->pending = {};
    return true;
}

bool VideoLinkMedia::start(QRectF normalizedCrop, std::function<void(QImage)> sendCropped)
{
    if (!sendCropped) return startRevisioned(normalizedCrop, {});
    return startRevisioned(normalizedCrop, [sendCropped = std::move(sendCropped)](CapturedFrame frame) {
        sendCropped(std::move(frame.image));
    });
}

bool VideoLinkMedia::startRevisioned(QRectF normalizedCrop, std::function<void(CapturedFrame)> sendCropped)
{
    stop();
    if (!validCrop(normalizedCrop) || !sendCropped) {
        d->fail(QStringLiteral("请选择有效的主画布裁剪区域，并连接视频发送通道。"));
        return false;
    }
    obs_video_info info{};
    if (!obs_get_video_info(&info) || !info.base_width || !info.base_height) {
        d->fail(QStringLiteral("OBS 主画布尚未就绪，请先完成视频设置。"));
        return false;
    }
    if (!supportedColor(info.colorspace) || !supportedFormat(info.output_format)) {
        d->fail(QStringLiteral("连麦仅支持 SDR 8 位画布，请将 OBS 设为 Rec.709 / sRGB 及 NV12 / I420 后重连。"));
        return false;
    }
    if (std::ceil(normalizedCrop.left() * info.base_width) >=
            std::floor((normalizedCrop.x() + normalizedCrop.width()) * info.base_width) ||
        std::ceil(normalizedCrop.top() * info.base_height) >=
            std::floor((normalizedCrop.y() + normalizedCrop.height()) * info.base_height)) {
        d->fail(QStringLiteral("裁剪区域小于一个像素，请扩大分享范围。"));
        return false;
    }
    obs_enter_graphics();
    d->cropped = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
    obs_leave_graphics();
    if (!d->cropped) {
        d->fail(QStringLiteral("无法初始化连麦视频纹理，请检查显卡资源。"));
        return false;
    }
    {
        std::lock_guard lock(d->mutex);
        d->crop = normalizedCrop;
        ++d->cropRevision;
        d->sink = std::move(sendCropped);
        d->error.clear();
        d->running = true;
    }
    try {
        d->worker = std::thread([impl = d.get()] { impl->deliver(); });
    } catch (...) {
        stop();
        d->fail(QStringLiteral("无法启动连麦视频发送线程，请重试。"));
        return false;
    }
    obs_add_main_rendered_callback(Impl::rendered, d.get());
    d->registered = true;
    return true;
}

void VideoLinkMedia::setCrop(QRectF normalizedCrop)
{
    std::lock_guard lock(d->mutex);
    if (d->crop == normalizedCrop) return;
    d->crop = normalizedCrop; // invalid input suspends capture; never falls back to full Program
    ++d->cropRevision;
    d->pending = {};
    if (!validCrop(normalizedCrop))
        d->error = QStringLiteral("裁剪区域无效，请在主画布内重新选择分享范围。");
}

void VideoLinkMedia::setRemoteFrame(QImage frame)
{
    // Normalize stride/format and bound peer-controlled allocation before upload.
    if (!frame.isNull()) {
        if (frame.width() > 4096 || frame.height() > 4096)
            return;
        QImage opaque(frame.size(), QImage::Format_RGBA8888);
        opaque.fill(Qt::black);
        QPainter painter(&opaque);
        painter.drawImage(0, 0, frame);
        painter.end();
        frame = std::move(opaque);
    }
    std::lock_guard lock(d->mutex);
    if (d->running)
        d->remote = std::move(frame);
}

bool VideoLinkMedia::requestPreview(QObject *receiver, std::function<void(QImage)> ready)
{
    if (!receiver || !ready || receiver->thread() != d->previewMailbox.thread())
        return false;
    obs_video_info info{};
    if (!obs_get_video_info(&info) || !info.base_width || !info.base_height ||
        !supportedColor(info.colorspace) || !supportedFormat(info.output_format)) {
        d->fail(QStringLiteral("无法预览主画布，请将 OBS 视频设为 SDR 8 位后重试。"));
        return false;
    }
    if (!d->cropped) {
        obs_enter_graphics();
        d->cropped = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
        obs_leave_graphics();
        if (!d->cropped) {
            d->fail(QStringLiteral("无法创建主画布预览纹理，请检查显卡资源。"));
            return false;
        }
    }
    {
        std::lock_guard lock(d->mutex);
        ++*d->previewSequence;
        d->previewReceiver = receiver;
        d->previewReady = std::move(ready);
    }
    if (!d->registered) {
        obs_add_main_rendered_callback(Impl::rendered, d.get());
        d->registered = true;
    }
    return true;
}

void VideoLinkMedia::stop()
{
    {
        std::lock_guard lock(d->mutex);
        d->running = false;
        ++d->cropRevision;
        d->pending = {};
        d->previewReady = {};
        d->previewReceiver = nullptr;
        ++*d->previewSequence;
    }
    if (d->registered) {
        // libobs holds its callback mutex throughout invocation. Removal waits
        // for an in-flight render before any GPU objects are destroyed.
        obs_remove_main_rendered_callback(Impl::rendered, d.get());
        d->registered = false;
    }
    d->wake.notify_one();
    if (d->worker.joinable())
        d->worker.join();
    if (d->cropped || d->stage || d->remoteTexture || d->cleanProgram || d->roiTexture) {
        obs_enter_graphics();
        d->destroyGraphics();
        obs_leave_graphics();
    }
    std::lock_guard lock(d->mutex);
    d->remote = {};
    d->sink = {};
}

QString VideoLinkMedia::lastError() const
{
    std::lock_guard lock(d->mutex);
    return d->error;
}

quint64 VideoLinkMedia::captureRevision() const
{
    std::lock_guard lock(d->mutex);
    return d->cropRevision;
}

} // namespace livehime
