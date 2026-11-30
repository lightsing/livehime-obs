#include "video-link-rtc.hpp"
#include "rtc-host/peer-state.hpp"
#include "rtc-host/video-spec.hpp"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QThread>
#include <QTimer>
#include <QTemporaryDir>
#include <obs.h>
#include <cstdio>
#include <cstdlib>

using namespace livehime;
void check(bool condition, const char *message) { if (!condition) { std::fprintf(stderr, "%s\n", message); std::exit(1); } }
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    RtcPeerState early;
    early.present = true;
    check(!early.needsPublish() && !early.needsSubscribe(), "presence before JOIN does not publish");
    early.joined = true;
    check(early.needsPublish() && !early.needsSubscribe(), "peer presence publishes without waiting for peer video");
    early.published = true; early.hasVideo = true;
    check(!early.needsPublish() && early.needsSubscribe(), "later peer publication starts subscription");
    early.subscribed = true;
    check(!early.needsPublish() && !early.needsSubscribe(), "duplicate peer events do not duplicate media actions");
    RtcPeerState alreadyPublished;
    alreadyPublished.present = true; alreadyPublished.hasVideo = true; alreadyPublished.joined = true;
    check(alreadyPublished.needsPublish() && alreadyPublished.needsSubscribe(), "already published peer starts both independent directions");
    const QJsonObject fields{{"uid", qint64(7)}, {"rtc_channel_id", "owned-channel"}, {"join_token", "synthetic-not-a-real-token"},
                             {"enable_video", true}, {"expected_peer_uid", "8"}, {"config", QJsonObject{}}};
    check(VideoLinkRtc::validJoinFields(fields), "8.15 numeric uid JOIN is accepted without invented type");
    auto stringUid = fields; stringUid["uid"] = "7";
    check(VideoLinkRtc::validJoinFields(stringUid), "decimal string uid JOIN is accepted");
    for (const auto &key : {"join_token", "rtc_channel_id", "uid", "expected_peer_uid", "enable_video"}) {
        auto missing = fields; missing.remove(key);
        check(!VideoLinkRtc::validJoinFields(missing), "partial grants are rejected");
    }
    auto same = fields; same["expected_peer_uid"] = "7";
    check(!VideoLinkRtc::validJoinFields(same), "self peer rejected");
    auto fraction = fields; fraction["uid"] = 7.5;
    check(!VideoLinkRtc::validJoinFields(fraction), "fractional uid rejected");
    check(rtcspec::validPublishSize({1280, 720}) && rtcspec::validPublishSize({720, 1280}), "landscape and portrait dimensions accepted");
    check(rtcspec::validPublishSize({1080, 1920}), "portrait full HD within pixel budget");
    check(!rtcspec::validPublishSize({1920, 1920}) && !rtcspec::validPublishSize({721, 1280}) &&
          !rtcspec::validPublishSize({0, 720}), "oversized, unaligned and empty dimensions rejected");
    VideoLinkRtc rtc;
    int errors = 0; QObject::connect(&rtc, &VideoLinkRtc::error, &app, [&](const QString &) { ++errors; });
    check(!rtc.start({}) && errors == 1 && !rtc.active(), "invalid grant never starts helper or media");
    check(!rtc.start(fields, {1920, 1920}) && errors == 2 && !rtc.active(), "invalid dimensions never initialize runtime");
    rtc.setPublishSize({640, 720}); rtc.setPublishSize({0, 0});
    check(errors == 2 && !rtc.active(), "idle size updates cannot start a transport or emit errors");
    QElapsedTimer timer; timer.start(); rtc.stop();
    check(timer.elapsed() < 100, "idle stop is immediate");
    if (argc < 2 || QString::fromLocal8Bit(argv[1]).isEmpty()) { VideoLinkRtc::shutdown(); return 0; }
    check(obs_startup("en-US", nullptr, nullptr), "test libobs startup");
    QTemporaryDir wrong;
    qputenv("LIVEHIME_RTC_RUNTIME_ROOT", wrong.path().toUtf8());
    QString reason;
    check(!VideoLinkRtc::available(&reason) && !reason.isEmpty(), "missing runtime fails closed");
    qputenv("LIVEHIME_RTC_RUNTIME_ROOT", QByteArray(argv[1]));
    int pulses = 0, changes = 0;
    QTimer pulse; pulse.setInterval(10); QObject::connect(&pulse, &QTimer::timeout, &app, [&] { ++pulses; }); pulse.start();
    QObject::connect(VideoLinkRtc::availabilityMonitor(), &VideoLinkRtc::availabilityChanged, &app, [&] { ++changes; });
    timer.restart(); check(!VideoLinkRtc::available(&reason), "first successful runtime probe is asynchronous");
    check(timer.elapsed() < 250, "availability never waits for the subprocess");
    timer.restart();
    while (!VideoLinkRtc::available(&reason) && timer.elapsed() < 12000) { app.processEvents(QEventLoop::AllEvents, 20); QThread::msleep(5); }
    check(VideoLinkRtc::available(&reason), "real paired runtime passes offline initialization and raw-video probe");
    check(pulses > 5 && changes > 0, "UI events continue during real runtime probing");
    timer.restart(); for (int i = 0; i < 100; ++i) check(VideoLinkRtc::available(), "successful availability cached");
    check(timer.elapsed() < 250, "cached availability does not reload or hash the SDK");
    VideoLinkRtc::retryAvailability();
    check(!VideoLinkRtc::available(), "explicit retry starts a fresh asynchronous check");
    timer.restart(); VideoLinkRtc::shutdown();
    check(timer.elapsed() < 1500, "plugin unload bounds cleanup of an active probe");
    app.processEvents();
    obs_shutdown();
    return 0;
}
