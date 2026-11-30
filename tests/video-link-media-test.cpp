// Real libobs + D3D11, synthetic private sources only. No frontend, accounts,
// OBS profile, encoders, services, outputs, or network are opened by this test.
#include "video-link-media.hpp"

#include <obs.h>
#include <graphics/graphics.h>

#include <QCoreApplication>
#include <QPainter>
#include <QEventLoop>
#include <QTimer>

#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
int failures = 0;
void check(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

struct Pattern {
    gs_texture_t *texture = nullptr;
};

const char *sourceName(void *) { return "Private marked media test"; }
void *createPattern(obs_data_t *settings, obs_source_t *)
{
    auto *pattern = new Pattern;
    QImage image(1920, 1080, QImage::Format_RGBA8888);
    image.fill(obs_data_get_bool(settings, "other") ? Qt::yellow : Qt::red);
    if (!obs_data_get_bool(settings, "other")) {
        QPainter painter(&image);
        painter.fillRect(480, 270, 960, 540, Qt::green);
    }
    const uint8_t *pixels = image.constBits();
    obs_enter_graphics();
    pattern->texture = gs_texture_create(1920, 1080, GS_RGBA, 1, &pixels, 0);
    obs_leave_graphics();
    return pattern;
}
void destroyPattern(void *data)
{
    auto *pattern = static_cast<Pattern *>(data);
    obs_enter_graphics();
    gs_texture_destroy(pattern->texture);
    obs_leave_graphics();
    delete pattern;
}
uint32_t patternWidth(void *) { return 1920; }
uint32_t patternHeight(void *) { return 1080; }
void renderPattern(void *data, gs_effect_t *)
{
    auto *texture = static_cast<Pattern *>(data)->texture;
    const bool previous = gs_framebuffer_srgb_enabled();
    gs_enable_framebuffer_srgb(true);
    auto *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    gs_effect_set_texture_srgb(gs_effect_get_param_by_name(effect, "image"), texture);
    while (gs_effect_loop(effect, "Draw"))
        gs_draw_sprite(texture, 0, 1920, 1080);
    gs_enable_framebuffer_srgb(previous);
}

struct Frames {
    std::mutex mutex;
    std::condition_variable changed;
    QImage sent;
    QImage program;
    QImage other;
    QImage encodedInput;
    int sentCount = 0;
    int programCount = 0;
    int otherCount = 0;
    int outputCount = 0;
    bool badSent = false;
    gs_stagesurf_t *stage = nullptr;

    static void observed(void *context) { static_cast<Frames *>(context)->observe(); }
    static void output(void *context, video_data *frame)
    {
        auto *self = static_cast<Frames *>(context);
        QImage image(320, 180, QImage::Format_ARGB32);
        for (int y = 0; y < image.height(); ++y)
            std::memcpy(image.scanLine(y), frame->data[0] + size_t(y) * frame->linesize[0], 320 * 4);
        {
            std::lock_guard lock(self->mutex);
            self->encodedInput = std::move(image);
            ++self->outputCount;
        }
        self->changed.notify_all();
    }
    void observe()
    {
        auto *target = gs_get_render_target();
        if (!target || gs_texture_get_width(target) != 1920 || gs_texture_get_height(target) != 1080)
            return;
        if (!stage)
            stage = gs_stagesurface_create(1920, 1080, GS_BGRA);
        gs_stage_texture(stage, target);
        uint8_t *data = nullptr;
        uint32_t stride = 0;
        if (!gs_stagesurface_map(stage, &data, &stride))
            return;
        QImage image(1920, 1080, QImage::Format_ARGB32);
        for (int y = 0; y < image.height(); ++y)
            std::memcpy(image.scanLine(y), data + size_t(y) * stride, 1920 * 4);
        gs_stagesurface_unmap(stage);
        image = image.scaled(320, 180);
        {
            std::lock_guard lock(mutex);
            if (target == obs_get_main_texture()) {
                program = std::move(image);
                ++programCount;
            } else {
                other = std::move(image);
                ++otherCount;
            }
        }
        changed.notify_all();
    }

    template<class Predicate> bool wait(Predicate predicate)
    {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 5s, predicate);
    }
    void send(QImage frame)
    {
        {
            std::lock_guard lock(mutex);
            sent = std::move(frame);
            ++sentCount;
            badSent |= sent.format() != QImage::Format_RGBA8888 ||
                       sent.width() > 640 || sent.height() > 360;
        }
        changed.notify_all();
    }
};

bool color(const QImage &image, int x, int y, QColor expected)
{
    if (image.isNull())
        return false;
    const auto actual = image.pixelColor(x, y);
    return std::abs(actual.red() - expected.red()) <= 3 &&
           std::abs(actual.green() - expected.green()) <= 3 &&
           std::abs(actual.blue() - expected.blue()) <= 3;
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc != 3)
        return 2;
    const auto dataPath = QByteArray(argv[1]) + '/';
    obs_add_data_path(dataPath.constData());
    if (!obs_startup("en-US", nullptr, nullptr))
        return 3;
    obs_video_info video{};
    video.graphics_module = argv[2];
    video.fps_num = 30;
    video.fps_den = 1;
    video.base_width = video.output_width = 1920;
    video.base_height = video.output_height = 1080;
    video.output_format = VIDEO_FORMAT_BGRA;
    video.colorspace = VIDEO_CS_709;
    video.range = VIDEO_RANGE_FULL;
    video.scale_type = OBS_SCALE_BILINEAR;
    const int resetResult = obs_reset_video(&video);
    if (resetResult != OBS_VIDEO_SUCCESS) {
        obs_shutdown();
        // Only an explicit unsupported graphics adapter is skipped. Missing
        // modules, shaders, invalid settings and generic failures remain errors.
        return resetResult == OBS_VIDEO_NOT_SUPPORTED ? 77 : 4;
    }

    obs_source_info info{};
    info.id = "private-video-link-marked-test";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB;
    info.get_name = sourceName;
    info.create = createPattern;
    info.destroy = destroyPattern;
    info.get_width = patternWidth;
    info.get_height = patternHeight;
    info.video_render = renderPattern;
    obs_register_source(&info);
    auto *source = obs_source_create_private(info.id, "media-clean-source", nullptr);
    auto *settings = obs_data_create();
    obs_data_set_bool(settings, "other", true);
    auto *otherSource = obs_source_create_private(info.id, "media-private-view", settings);
    obs_data_release(settings);
    obs_set_output_source(0, source);
    auto *view = obs_view_create();
    obs_view_set_source(view, 0, otherSource);
    check(obs_view_add2(view, &video) != nullptr, "create second non-main mix");

    Frames frames;
    // OBS calls these in reverse registration order, so the observer sees the
    // media callback's result immediately before the encoder render path.
    obs_add_main_rendered_callback(Frames::observed, &frames);
    video_scale_info scaledOutput{};
    scaledOutput.format = VIDEO_FORMAT_BGRA;
    scaledOutput.width = 320;
    scaledOutput.height = 180;
    scaledOutput.range = VIDEO_RANGE_FULL;
    scaledOutput.colorspace = VIDEO_CS_709;
    obs_add_raw_video_callback(&scaledOutput, Frames::output, &frames);
    {
        livehime::VideoLinkMedia media;
        check(media.setCaptureFormat(QSize(720, 1280), 30), "portrait RTC format is supported");
        check(!media.setCaptureFormat(QSize(1920, 1920), 30) &&
              !media.setCaptureFormat(QSize(66, 720), 30) &&
              !media.setCaptureFormat(QSize(640, 63), 30), "reject excessive and misaligned RTC formats");
        check(media.setCaptureFormat(QSize(640, 360), 15), "configure bounded RTC encoder format");
        auto sink = [&frames](QImage image) { frames.send(std::move(image)); };
        QImage preview;
        QEventLoop previewLoop;
        check(media.requestPreview(&previewLoop, [&](QImage image) {
            preview = std::move(image);
            previewLoop.quit();
        }), "request standalone clean Program preview");
        QTimer::singleShot(5000, &previewLoop, &QEventLoop::quit);
        previewLoop.exec();
        check(preview.size() == QSize(640, 360) && color(preview, 10, 10, Qt::red) &&
              color(preview, 320, 180, Qt::green), "preview captures full clean Program on receiver thread");
        check(preview.text("livehime.program.width") == "1920" &&
              preview.text("livehime.program.height") == "1080", "preview carries original pixel dimensions");
        check(!media.start(QRectF(-0.1, 0, 1, 1), sink) && !media.lastError().isEmpty(),
              "reject out-of-canvas crop with actionable error");
        check(!media.start(QRectF(0, 0, 0.0001, 0.0001), sink), "reject subpixel crop");
        check(media.start(QRectF(0.25, 0.25, 0.5, 0.5), sink), "start media on SDR canvas");
        check(frames.wait([&] { return frames.sentCount > 0 && color(frames.program, 10, 10, Qt::red) &&
                                      color(frames.program, 160, 90, Qt::green); }),
              "waiting for first peer leaves existing Program untouched");
        QImage peer(90, 160, QImage::Format_RGB888);
        peer.fill(Qt::blue);
        media.setRemoteFrame(peer);
        check(frames.wait([&] {
            return frames.sentCount >= 8 && frames.otherCount >= 8 &&
                   color(frames.program, 80, 90, Qt::green) && color(frames.program, 240, 90, Qt::blue) &&
                   color(frames.encodedInput, 80, 90, Qt::green) && color(frames.encodedInput, 240, 90, Qt::blue);
        }), "real scaled main video output delivers full local Program and portrait peer side by side");
        {
            std::lock_guard lock(frames.mutex);
            check(!frames.badSent && frames.sent.size() == QSize(640, 360), "bounded owned RGBA crop downsamples 960x540 ROI");
            bool clean = true;
            for (int y = 0; y < frames.sent.height(); ++y)
                for (int x = 0; x < frames.sent.width(); ++x)
                    clean &= color(frames.sent, x, y, Qt::green);
            check(clean, "sent crop contains only selected green ROI and no remote echo");
            check(color(frames.program, 10, 10, Qt::black) && color(frames.program, 165, 90, Qt::black),
                  "fitted landscape/portrait panes preserve black letterboxing");
            check(color(frames.program, 10, 90, Qt::red), "audience local pane preserves full Program outside RTC crop");
            check(color(frames.other, 80, 90, Qt::yellow) && color(frames.other, 240, 90, Qt::yellow),
                  "non-main view remains unmodified");
        }
        media.setCrop(QRectF(0, 0, 0, 0));
        check(frames.wait([&] { return color(frames.program, 10, 10, Qt::red) &&
                                      color(frames.program, 160, 90, Qt::green); }),
              "invalid updated crop leaves audience Program intact and suspends RTC crop");
        check(!media.lastError().isEmpty(), "runtime crop error is inspectable");
        media.setCrop(QRectF(0, 0, 0.2, 0.2));
        check(frames.wait([&] { return color(frames.sent, frames.sent.width() / 2,
                                                    frames.sent.height() / 2, Qt::red); }),
              "updated crop samples new clean Program region");
        media.setRemoteFrame({});
        check(frames.wait([&] { return color(frames.program, 10, 10, Qt::red) &&
                                      color(frames.program, 160, 90, Qt::green); }),
              "clearing peer returns to original Program without source edits");
        check(media.setCaptureFormat(QSize(720, 1280), 30), "switch active crop delivery to portrait format");
        media.setCrop(QRectF(0, 0, 0.25, 1));
        check(frames.wait([&] { return frames.sent.size() == QSize(480, 1080); }),
              "portrait crop retains its pixels without a horizontal transport canvas");
        media.stop();
        int sentAfterStop;
        int programAfterStop;
        int outputAfterStop;
        {
            std::lock_guard lock(frames.mutex);
            sentAfterStop = frames.sentCount;
            programAfterStop = frames.programCount;
            outputAfterStop = frames.outputCount;
        }
        check(frames.wait([&] { return frames.programCount >= programAfterStop + 8 &&
                                      frames.outputCount >= outputAfterStop + 8; }),
              "render continues after media teardown");
        {
            std::lock_guard lock(frames.mutex);
            check(frames.sentCount == sentAfterStop, "stop disables all sampling and sink callbacks");
            check(color(frames.program, 10, 10, Qt::red) && color(frames.program, 160, 90, Qt::green),
                  "stop restores original Program without editing its scene");
            check(color(frames.encodedInput, 10, 10, Qt::red) && color(frames.encodedInput, 160, 90, Qt::green),
                  "encoder input path returns to original Program after stop");
        }
        auto *currentSource = obs_get_output_source(0);
        check(currentSource == source, "main source identity preserved");
        obs_source_release(currentSource);
        check(media.start(QRectF(0.25, 0.25, 0.5, 0.5), sink), "restart after cleanup");
        check(frames.wait([&] { return color(frames.program, 10, 10, Qt::red) &&
                                      color(frames.program, 160, 90, Qt::green); }),
              "restart clears stale peer and leaves original Program intact");
        media.stop();
        media.stop();
        // Hold an actual captured frame inside the worker while the UI changes
        // the crop/format. Its original revision must survive both delivery
        // stages, so the host can discard it immediately before RTC submission.
        for (const bool resize : {false, true}) {
            std::mutex mailboxMutex;
            std::condition_variable mailboxChanged;
            std::vector<livehime::VideoLinkMedia::CapturedFrame> mailbox;
            bool blocked = false, release = false;
            check(media.setCaptureFormat(QSize(640, 360), 30), "configure revision barrier fixture");
            check(media.startRevisioned(QRectF(0.25, 0.25, 0.5, 0.5),
                [&](livehime::VideoLinkMedia::CapturedFrame frame) {
                    std::unique_lock lock(mailboxMutex);
                    if (!blocked) {
                        blocked = true;
                        mailboxChanged.notify_all();
                        mailboxChanged.wait(lock, [&] { return release; });
                    }
                    mailbox.push_back(std::move(frame));
                    mailboxChanged.notify_all();
                }), "start revisioned real capture fixture");
            {
                std::unique_lock lock(mailboxMutex);
                check(mailboxChanged.wait_for(lock, 5s, [&] { return blocked; }), "block old frame after actual capture before mailbox delivery");
            }
            const auto previousRevision = media.captureRevision();
            media.setCrop(QRectF(0.25, 0.25, 0.5, 0.5));
            check(media.setCaptureFormat(QSize(640, 360), 30) && media.captureRevision() == previousRevision,
                  "identical crop and format do not invalidate frames or reset capture");
            if (resize) check(media.setCaptureFormat(QSize(320, 180), 30), "resize capture while old worker frame is in flight");
            else media.setCrop(QRectF(0, 0, 0.2, 0.2));
            const auto currentRevision = media.captureRevision();
            check(currentRevision != previousRevision, "crop or format update invalidates already captured frames");
            {
                std::lock_guard lock(mailboxMutex);
                release = true;
            }
            mailboxChanged.notify_all();
            {
                std::unique_lock lock(mailboxMutex);
                check(mailboxChanged.wait_for(lock, 5s, [&] {
                    return std::any_of(mailbox.begin(), mailbox.end(), [&](const auto &frame) {
                        return frame.revision == currentRevision;
                    });
                }), "new revision reaches mailbox after in-flight old capture");
                check(!mailbox.empty() && mailbox.front().revision == previousRevision &&
                      mailbox.front().revision != media.captureRevision(),
                      "old in-flight frame keeps old revision and fails final host submission check");
                const auto fresh = std::find_if(mailbox.begin(), mailbox.end(), [&](const auto &frame) {
                    return frame.revision == media.captureRevision();
                });
                check(fresh != mailbox.end() && (resize ? fresh->image.size() == QSize(320, 180) :
                    color(fresh->image, fresh->image.width() / 2, fresh->image.height() / 2, Qt::red)),
                    "accepted current revision contains only current crop pixels and current format");
            }
            media.stop();
        }
        bool cancelledPreviewCalled = false;
        check(media.requestPreview(&app, [&](QImage) { cancelledPreviewCalled = true; }),
              "request cancellable preview after session stop");
        media.stop();
        QCoreApplication::processEvents();
        check(!cancelledPreviewCalled, "stop cancels queued preview delivery");
    }
    obs_remove_main_rendered_callback(Frames::observed, &frames);
    obs_remove_raw_video_callback(Frames::output, &frames);
    obs_enter_graphics();
    gs_stagesurface_destroy(frames.stage);
    obs_leave_graphics();
    obs_view_remove(view);
    obs_view_destroy(view);
    obs_set_output_source(0, nullptr);
    obs_source_release(source);
    obs_source_release(otherSource);

    video.colorspace = VIDEO_CS_2100_PQ;
    video.output_format = VIDEO_FORMAT_P010;
    if (obs_reset_video(&video) == OBS_VIDEO_SUCCESS) {
        livehime::VideoLinkMedia media;
        check(!media.start(QRectF(0, 0, 1, 1), [](QImage) {}) && !media.lastError().isEmpty(),
              "HDR start is refused with actionable error");
    } else {
        check(false, "HDR fixture initializes for rejection test");
    }
    obs_shutdown();
    if (!failures)
        std::cout << "PASS: real libobs crop/composite, peer isolation, fail-closed crop, stop/restart and HDR rejection\n";
    return failures ? 1 : 0;
}
