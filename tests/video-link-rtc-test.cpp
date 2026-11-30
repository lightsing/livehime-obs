#include "video-link-rtc.hpp"
#include "rtc-host/peer-state.hpp"
#include "rtc-host/video-spec.hpp"
#include "rtc-host/audio-wire.hpp"
#include "rtc-host/audio-queue.hpp"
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
    const QByteArray pcm(1920, '\0');
    const auto micPacket = rtcwire::audioPacket(0, pcm);
    check(micPacket.size() == 1933 && rtcwire::read32(micPacket.constData()) == 1929 &&
          static_cast<quint8>(micPacket.at(4)) == rtcwire::Audio, "audio packet is fully framed with bounded PCM");
    quint64 audioUid = 99;
    QByteArray audioPcm;
    check(rtcwire::decodeAudio(micPacket.mid(5), audioUid, audioPcm) && audioUid == 0 && audioPcm == pcm,
          "microphone PCM uses uid zero and preserves signed LE sample bytes");
    const QByteArray samples = QByteArray::fromHex("0080ff7f0000");
    check(rtcwire::decodeAudio(rtcwire::audioPacket(8, samples).mid(5), audioUid, audioPcm) &&
          audioUid == 8 && audioPcm == samples, "remote audio preserves peer UID and PCM sample encoding");
    check(rtcwire::decodePeerAudio(rtcwire::audioPacket(8, samples).mid(5), 8, audioPcm) && audioPcm == samples &&
          !rtcwire::decodePeerAudio(rtcwire::audioPacket(9, samples).mid(5), 8, audioPcm) &&
          !rtcwire::decodePeerAudio(micPacket.mid(5), 8, audioPcm) &&
          !rtcwire::decodePeerAudio(micPacket.mid(5), 0, audioPcm), "remote audio requires an authorized nonzero peer UID");
    check(rtcwire::audioPacket(0, {}).isEmpty() && rtcwire::audioPacket(0, QByteArray(1, '\0')).isEmpty() &&
          rtcwire::audioPacket(0, QByteArray(1922, '\0')).isEmpty(), "empty odd and oversized PCM are rejected");
    check(!rtcwire::decodeAudio(QByteArray(8, '\0'), audioUid, audioPcm) &&
          !rtcwire::decodeAudio(QByteArray(11, '\0'), audioUid, audioPcm) &&
          !rtcwire::decodeAudio(QByteArray(1930, '\0'), audioUid, audioPcm), "invalid audio payload lengths are rejected");
    rtcwire::AudioQueue outgoing;
    for (int i = 0; i < 3; ++i) {
        outgoing.push(QByteArray(1920, char(i + 1)), i * 20);
        check(outgoing.take(i * 20, 8000000).isEmpty(), "audio waits in a bounded FIFO while one video drains");
    }
    for (int i = 0; i < 3; ++i) {
        check(outgoing.hasPending(60) && outgoing.take(60, 0) == QByteArray(1920, char(i + 1)),
              "queued speech drains in order before a subsequent video is admitted");
    }
    check(!outgoing.hasPending(60), "video may resume after queued audio drains");
    for (int i = 0; i < 8; ++i) outgoing.push(QByteArray(1920, char(i + 1)), i * 20);
    check(outgoing.take(140, 0) == QByteArray(1920, char(4)), "backpressure retains at most one hundred milliseconds of newest speech");
    check(!outgoing.hasPending(300), "stalled speech expires instead of playing late");
    outgoing.push(samples, 301); outgoing.clear();
    check(!outgoing.hasPending(301), "microphone change and stop clear queued speech");
    outgoing.push(pcm, 302, 1); outgoing.push(samples, 302, 2);
    check(outgoing.take(302, 0, [](quint64 revision) { return revision == 2; }) == samples &&
          !outgoing.hasPending(302), "mute removal and switch revisions invalidate queued PCM at actual pipe drain");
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
    rtc.setMicrophoneEnabled(true); rtc.sendMicrophoneAudio(samples); rtc.setMicrophoneEnabled(false);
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
