#include "video-link-rtc.hpp"
#include "rtc-host/wire.hpp"
#include "rtc-host/audio-wire.hpp"
#include "rtc-host/audio-queue.hpp"
#include "rtc-host/runtime-manifest.hpp"
#include "rtc-host/video-spec.hpp"
#include <QCoreApplication>
#include <QDateTime>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QPointer>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSettings>
#include <QSet>
#include <QElapsedTimer>
#include <QMutex>
#include <QMutexLocker>
#include <QTimer>
#include <obs.h>
#include <windows.h>

namespace livehime {
namespace {
QString runtimeRoot()
{
    const QString explicitRoot = qEnvironmentVariable("LIVEHIME_RTC_RUNTIME_ROOT");
    if (!explicitRoot.isEmpty()) return QDir(explicitRoot).absolutePath();
    QSettings preference(QStringLiteral("Livehime OBS"), QStringLiteral("RTC"));
    const auto configured = preference.value("runtimeDirectory").toString();
    if (!configured.isEmpty()) return QDir(configured).absolutePath();
    return [] {
        const QString registry = QStringLiteral("SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{06BB8CDE-F4AC-4B22-A680-0F3699CB9912}_is1");
        QStringList candidates;
        if (auto *module = obs_get_module("livehime-obs"))
            candidates << QDir(QString::fromUtf8(obs_get_module_data_path(module))).filePath("rtc/runtime");
        for (const auto &hive : {QStringLiteral("HKEY_LOCAL_MACHINE\\"), QStringLiteral("HKEY_CURRENT_USER\\")}) {
            QSettings settings(hive + registry, QSettings::NativeFormat);
            const QDir installed(settings.value("InstallLocation").toString());
            if (!installed.path().isEmpty() && installed.path() != ".") {
                candidates << installed.filePath("8.15.0.11311") << installed.filePath("../8.15.0.11311");
                if (installed.dirName() == "8.15.0.11311") candidates << installed.path();
            }
        }
        candidates << qEnvironmentVariable("ProgramFiles", "C:/Program Files") + "/bililive/livehime/8.15.0.11311";
        for (const auto &candidate : candidates)
            if (QFileInfo::exists(QDir(candidate).filePath("plugins/bilibili-rtc.dll"))) return QDir(candidate).absolutePath();
        return QDir(candidates.last()).absolutePath();
    }();
}
QString helperPath()
{
    if (auto *module = obs_get_module("livehime-obs"))
        return QDir(QString::fromUtf8(obs_get_module_data_path(module))).filePath("rtc/livehime-video-link-rtc-host.exe");
    const auto local = QDir(QCoreApplication::applicationDirPath()).filePath("livehime-video-link-rtc-host.exe");
    return QFileInfo::exists(local) ? local : QDir(QCoreApplication::applicationDirPath()).filePath("rtc/livehime-video-link-rtc-host.exe");
}
QString obsRoot()
{
    wchar_t buffer[32768]{};
    if (!GetModuleFileNameW(GetModuleHandleW(L"obs.dll"), buffer, 32768)) return {};
    QDir directory(QFileInfo(QString::fromWCharArray(buffer)).absolutePath());
    directory.cdUp(); directory.cdUp();
    return directory.absolutePath();
}
struct RuntimeCheck {
    QPointer<QProcess> process;
    QString key;
    QString reason;
    bool valid = false;
    qint64 checkedAt = 0;
    quint64 generation = 0;
};
QSet<QProcess *> &ownedProcesses() { static QSet<QProcess *> processes; return processes; }
QPointer<VideoLinkRtc> &monitorInstance() { static QPointer<VideoLinkRtc> monitor; return monitor; }
void trackProcess(QProcess *process)
{
    ownedProcesses().insert(process);
    QObject::connect(process, &QObject::destroyed, QCoreApplication::instance(), [process] { ownedProcesses().remove(process); });
}
RuntimeCheck &runtimeCheck() { static RuntimeCheck check; return check; }
bool validProbe(QByteArray bytes, QString *failure)
{
    bool valid = false;
    bool stopped = false;
    while (bytes.size() >= 5) {
        const auto size = rtcwire::read32(bytes.constData());
        if (!size || size > rtcwire::MaxPacket || bytes.size() < size + 4) return false;
        if (static_cast<quint8>(bytes.at(4)) == rtcwire::Json) {
            const auto event = QJsonDocument::fromJson(bytes.mid(5, size - 1)).object();
            if (event.value("event").toString() == "error" && failure) *failure = event.value("message").toString();
            if (event.value("event").toString() == "stopped") stopped = true;
            if (event.value("event").toString() == "self-test") {
                const auto media = event.value("media").toObject();
                valid = event.value("initialize").toObject().value("status").toInt(-1) == 0 &&
                    media.value("scope").toBool() && media.value("pixels").toBool() &&
                    (event.value("backend").toString() == "native-colive-8.15" ?
                        media.value("native_i420_input").toBool() && media.value("bitrate_configured").toBool() && media.value("capture_frames").toInteger() > 0 :
                        media.value("raw_output_started").toBool() && media.value("frames").toInteger() > 0);
            }
        }
        bytes.remove(0, size + 4);
    }
    return valid && stopped && bytes.isEmpty();
}
QProcessEnvironment helperEnvironment()
{
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("PATH", QFileInfo(helperPath()).absolutePath() + ";" + obsRoot() + "/bin/64bit;" + environment.value("SystemRoot") + "/System32");
    return environment;
}
bool runtimeAvailable(QString *reason)
{
    auto &check = runtimeCheck();
    const auto root = runtimeRoot();
    const QFileInfo plugin(root + "/obs-bilirtc/obs-bilirtc.dll");
    const QFileInfo nativeModule(root + "/plugins/rtc-colive.dll");
    const QFileInfo engine(root + "/plugins/bilibili-rtc.dll");
    const QFileInfo helper(helperPath());
    const QFileInfo shim(helper.dir().filePath("obs-frontend-api.dll"));
    const auto fileIdentity = [](const QFileInfo &file) {
        return file.absoluteFilePath() + ":" + QString::number(file.size()) + ":" + QString::number(file.lastModified().toMSecsSinceEpoch());
    };
    QString identity = QString::number(check.generation) + fileIdentity(helper) + fileIdentity(shim) + fileIdentity(plugin) + fileIdentity(nativeModule) + fileIdentity(engine) + obsRoot();
    for (const auto &relative : rtcruntime::relativeFiles()) identity += fileIdentity(QFileInfo(QDir(root).filePath(relative)));
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (identity == check.key && (check.process || check.valid || now - check.checkedAt < 5000)) {
        if (reason) *reason = check.reason;
        return check.valid;
    }
    if (check.process) { check.process->kill(); check.process.clear(); }
    check.key = identity; check.valid = false; check.checkedAt = now;
    if (!helper.exists() || !shim.exists())
        check.reason = QStringLiteral("缺少插件 RTC 辅助进程，请重新安装插件完整包");
    else if (!engine.exists() || (!plugin.exists() && !nativeModule.exists()))
        check.reason = QStringLiteral("未找到配套的官方 RTC 组件，请选择直播姬的安装或解包目录");
    else if (obsRoot().isEmpty()) check.reason = QStringLiteral("未找到 OBS 媒体运行库");
    else {
        check.reason = QStringLiteral("正在自检官方 RTC 组件…");
        auto *process = new QProcess(QCoreApplication::instance());
        trackProcess(process);
        check.process = process;
        process->setProcessEnvironment(helperEnvironment());
        process->setWorkingDirectory(helper.absolutePath());
        QObject::connect(process, &QProcess::readyReadStandardError, process, [process] { process->readAllStandardError(); });
        QObject::connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), process,
                         [process](int code, QProcess::ExitStatus status) {
            auto &check = runtimeCheck();
            if (check.process == process) {
                QString failure;
                const bool passed = validProbe(process->readAllStandardOutput(), &failure);
                check.valid = code == 0 && status == QProcess::NormalExit && passed;
                check.reason = check.valid ? QString{} : failure.isEmpty() ? QStringLiteral("官方 RTC 组件自检失败，请检查运行库目录后重试") : failure;
                check.checkedAt = QDateTime::currentMSecsSinceEpoch(); check.process.clear();
                emit VideoLinkRtc::availabilityMonitor()->availabilityChanged();
            }
            process->deleteLater();
        });
        QObject::connect(process, &QProcess::errorOccurred, process, [process](QProcess::ProcessError error) {
            auto &check = runtimeCheck();
            if (error == QProcess::FailedToStart && check.process == process) {
                check.valid = false; check.reason = QStringLiteral("无法启动 RTC 辅助进程，请检查安装文件后重试");
                check.checkedAt = QDateTime::currentMSecsSinceEpoch(); check.process.clear();
                emit VideoLinkRtc::availabilityMonitor()->availabilityChanged();
                process->deleteLater();
            }
        });
        QTimer::singleShot(10000, process, [process] { if (process->state() != QProcess::NotRunning) process->kill(); });
        process->start(helperPath(), {"--runtime-root", root, "--obs-root", obsRoot(), "--self-test"});
    }
    if (reason) *reason = check.reason;
    return false;
}
bool decimalUid(const QString &value)
{
    static const QRegularExpression pattern(QStringLiteral("^[1-9][0-9]{0,18}$"));
    bool ok = false;
    const auto number = value.toLongLong(&ok);
    return pattern.match(value).hasMatch() && ok && number > 0;
}
}

struct VideoLinkRtc::Impl {
    VideoLinkRtc *owner;
    QPointer<QProcess> process;
    QTimer timeout;
    QTimer heartbeat;
    QByteArray input;
    QJsonObject pendingJoin;
    QString expectedPeer;
    QSize publishSize;
    bool ready = false;
    bool running = false;
    bool connected = false;
    bool stopping = false;
    bool microphoneEnabled = false;
    bool drainingAudio = false;
    QElapsedTimer audioClock;
    rtcwire::AudioQueue outgoingAudio;
    std::function<bool(quint64)> microphoneCurrent;

    explicit Impl(VideoLinkRtc *parent) : owner(parent)
    {
        audioClock.start();
        timeout.setSingleShot(true);
        heartbeat.setInterval(1000);
        QObject::connect(&heartbeat, &QTimer::timeout, owner, [this] {
            if (running && process && process->state() == QProcess::Running) process->write(rtcwire::json({{"op", "heartbeat"}}));
        });
        QObject::connect(&timeout, &QTimer::timeout, owner, [this] { fail(QStringLiteral("RTC 连接超时，未收到指定对端的视频")); });
    }
    void createProcess()
    {
        process = new QProcess(owner);
        trackProcess(process);
        QObject::connect(process, &QProcess::bytesWritten, owner, [this](qint64) { drainAudio(); });
        QObject::connect(process, &QProcess::readyReadStandardOutput, owner, [this] { read(); });
        QObject::connect(process, &QProcess::readyReadStandardError, owner, [this] { process->readAllStandardError(); });
        QObject::connect(process, &QProcess::errorOccurred, owner, [this](QProcess::ProcessError error) {
            if (running && !stopping && error != QProcess::Crashed) fail(QStringLiteral("无法启动隔离 RTC 媒体进程"));
        });
        QObject::connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), owner,
                         [this](int code, QProcess::ExitStatus status) {
            const bool wasRunning = running;
            running = false; connected = false; microphoneEnabled = false; outgoingAudio.clear(); pendingJoin = {}; timeout.stop(); heartbeat.stop(); input.clear();
            if (!stopping && wasRunning) {
                if (code || status != QProcess::NormalExit) emit owner->error(QStringLiteral("RTC 媒体进程异常退出"));
                emit owner->disconnected();
            }
        });
    }
    void fail(const QString &message)
    {
        if (!running) return;
        emit owner->error(message);
        owner->stop();
    }
    void drainAudio()
    {
        if (drainingAudio || !running || !connected || !microphoneEnabled || !process) return;
        drainingAudio = true;
        // Once a video write drains, audio is queued before another video may
        // enter the pipe. bytesWritten resumes this loop after each packet.
        const auto pcm = outgoingAudio.take(audioClock.elapsed(), process->bytesToWrite(), microphoneCurrent);
        if (!pcm.isEmpty()) process->write(rtcwire::audioPacket(0, pcm));
        drainingAudio = false;
    }
    void read()
    {
        input.append(process->readAllStandardOutput());
        while (input.size() >= 4) {
            const quint32 length = rtcwire::read32(input.constData());
            if (!length || length > rtcwire::MaxPacket) { fail(QStringLiteral("RTC 辅助进程返回无效媒体数据")); return; }
            if (input.size() >= 5 && static_cast<quint8>(input.at(4)) == rtcwire::Audio &&
                (length < 11 || length > 9 + rtcwire::AudioMaxSamples * 2)) {
                fail(QStringLiteral("RTC 对端音频数据无效")); return;
            }
            if (input.size() < 4 + length) return;
            const auto type = static_cast<quint8>(input.at(4));
            const QByteArray payload = input.mid(5, length - 1);
            input.remove(0, 4 + length);
            if (!running) continue;
            if (type == rtcwire::Json) {
                const auto event = QJsonDocument::fromJson(payload).object();
                const auto name = event.value("event").toString();
                if (name == "ready") {
                    ready = true;
                    process->write(rtcwire::json({{"op", "set-publish-size"}, {"width", publishSize.width()}, {"height", publishSize.height()}}));
                    process->write(rtcwire::json({{"op", "start"}, {"join", pendingJoin}}));
                    pendingJoin = {};
                    heartbeat.start();
                } else if (name == "connected" && !connected) {
                    connected = true; timeout.stop(); emit owner->connected();
                } else if (name == "error") {
                    fail(event.value("message").toString(QStringLiteral("RTC 连接失败")));
                    return;
                } else if (name == "peer-video-off" && event.value("uid").toString() == expectedPeer) {
                    emit owner->remoteVideoFrame(expectedPeer, QImage{});
                }
            } else if (type == rtcwire::Audio) {
                QByteArray pcm;
                if (!rtcwire::decodePeerAudio(payload, expectedPeer.toULongLong(), pcm)) {
                    fail(QStringLiteral("RTC 对端音频数据无效")); return;
                }
                if (connected) emit owner->remoteAudioFrame(expectedPeer, pcm);
            } else if (type == rtcwire::Video && payload.size() >= 12) {
                const quint32 uidLength = rtcwire::read32(payload.constData());
                if (uidLength > 20 || payload.size() < 12 + uidLength) { fail(QStringLiteral("RTC 对端标识无效")); return; }
                const QString uid = QString::fromUtf8(payload.constData() + 4, uidLength);
                if (uid != expectedPeer) { fail(QStringLiteral("RTC 频道成员与授权的一对一连线不符")); return; }
                const quint32 width = rtcwire::read32(payload.constData() + 4 + uidLength);
                const quint32 height = rtcwire::read32(payload.constData() + 8 + uidLength);
                if (!rtcspec::validFrameSize(width, height) ||
                    static_cast<quint64>(width) * height * 4 + 12 + uidLength != static_cast<quint64>(payload.size())) {
                    fail(QStringLiteral("RTC 视频帧无效")); return;
                }
                QImage frame(reinterpret_cast<const uchar *>(payload.constData() + 12 + uidLength),
                             static_cast<int>(width), static_cast<int>(height), static_cast<int>(width * 4), QImage::Format_ARGB32);
                emit owner->remoteVideoFrame(uid, frame.copy());
            }
        }
    }
};

VideoLinkRtc::VideoLinkRtc(QObject *parent) : QObject(parent), impl_(std::make_unique<Impl>(this)) {}
VideoLinkRtc::~VideoLinkRtc() { stop(); }
bool VideoLinkRtc::available(QString *reason) { return runtimeAvailable(reason); }
bool VideoLinkRtc::supportedRuntime(const QString &root, QString *reason, QString *packageVersion)
{
    rtcruntime::Description description;
    const bool supported = rtcruntime::supported(root, &description, reason);
    if (packageVersion) *packageVersion = description.packageVersion;
    return supported;
}
void VideoLinkRtc::setRuntimeDirectory(const QString &directory)
{
    QSettings preference(QStringLiteral("Livehime OBS"), QStringLiteral("RTC"));
    preference.setValue("runtimeDirectory", directory.isEmpty() ? QString{} : QDir(directory).absolutePath());
    retryAvailability();
}
void VideoLinkRtc::retryAvailability()
{
    ++runtimeCheck().generation;
    emit availabilityMonitor()->availabilityChanged();
}
QString VideoLinkRtc::runtimeDirectory() { return runtimeRoot(); }
VideoLinkRtc *VideoLinkRtc::availabilityMonitor()
{
    auto &monitor = monitorInstance();
    if (!monitor) monitor = new VideoLinkRtc(QCoreApplication::instance());
    return monitor;
}
void VideoLinkRtc::shutdown()
{
    auto processes = ownedProcesses();
    ownedProcesses().clear();
    runtimeCheck().process.clear(); runtimeCheck().key.clear(); runtimeCheck().valid = false;
    QElapsedTimer deadline; deadline.start();
    for (auto *process : processes) {
        QObject::disconnect(process, nullptr, nullptr, nullptr);
        if (process->state() != QProcess::NotRunning) {
            process->kill();
            process->waitForFinished(static_cast<int>(qMax<qint64>(1, 1000 - deadline.elapsed())));
        }
        delete process;
    }
    delete monitorInstance().data();
    monitorInstance().clear();
}
bool VideoLinkRtc::active() const { return impl_->running; }
bool VideoLinkRtc::validJoinFields(const QJsonObject &join)
{
    const auto uid = join.value("uid").isString() ? join.value("uid").toString() : QString::number(join.value("uid").toInteger());
    const auto peer = join.value("expected_peer_uid").toString();
    const auto token = join.value("join_token").toString();
    return decimalUid(uid) && decimalUid(peer) && uid != peer && !token.isEmpty() && token.size() <= 65536 &&
        !join.value("rtc_channel_id").toString().isEmpty() && join.value("enable_video").toBool();
}
bool VideoLinkRtc::start(const QJsonObject &join, QSize publishSize)
{
    stop();
    if (!validJoinFields(join)) {
        emit error(QStringLiteral("RTC JOIN 不完整，需平台下发的视频频道、凭据和指定对端"));
        return false;
    }
    if (!rtcspec::validPublishSize(publishSize)) {
        emit error(QStringLiteral("平台 RTC 视频尺寸无效"));
        return false;
    }
    QString reason;
    if (!available(&reason)) { emit error(reason); return false; }
    const auto uid = join.value("uid").isString() ? join.value("uid").toString() : QString::number(join.value("uid").toInteger());
    const auto peer = join.value("expected_peer_uid").toString();
    const auto token = join.value("join_token").toString();
    impl_->expectedPeer = peer;
    impl_->publishSize = publishSize; impl_->ready = false;
    // Retain only the fields used by the official transport, never cookies.
    impl_->pendingJoin = {{"uid", uid}, {"expected_peer_uid", peer}, {"join_token", token},
        {"rtc_channel_id", join.value("rtc_channel_id").toString()}};
    impl_->createProcess();
    impl_->process->setProcessEnvironment(helperEnvironment());
    impl_->process->setWorkingDirectory(QFileInfo(helperPath()).absolutePath());
    impl_->stopping = false; impl_->running = true;
    impl_->timeout.start(25000);
    impl_->process->start(helperPath(), {"--runtime-root", runtimeRoot(), "--obs-root", obsRoot(),
        "--publish-width", QString::number(publishSize.width()), "--publish-height", QString::number(publishSize.height())});
    return true;
}
void VideoLinkRtc::setPublishSize(QSize publishSize)
{
    if (!impl_->running || !rtcspec::validPublishSize(publishSize) || impl_->publishSize == publishSize) return;
    impl_->publishSize = publishSize;
    // All writes run on the owning thread, preserving the size/frame boundary.
    // Before ready, read() sends the most recent size ahead of JOIN instead.
    if (impl_->ready && impl_->process)
        impl_->process->write(rtcwire::json({{"op", "set-publish-size"}, {"width", publishSize.width()}, {"height", publishSize.height()}}));
}
void VideoLinkRtc::sendVideoFrame(const QImage &croppedFrame)
{
    if (!impl_->running || !impl_->connected || !impl_->process || croppedFrame.isNull()) return;
    impl_->drainAudio();
    if (impl_->process->bytesToWrite() || impl_->outgoingAudio.hasPending(impl_->audioClock.elapsed())) return;
    const QImage image = croppedFrame.convertToFormat(QImage::Format_ARGB32);
    if (!rtcspec::validFrameSize(static_cast<quint32>(image.width()), static_cast<quint32>(image.height()))) return;
    QByteArray payload;
    rtcwire::append32(payload, static_cast<quint32>(image.width())); rtcwire::append32(payload, static_cast<quint32>(image.height()));
    for (int row = 0; row < image.height(); ++row) payload.append(reinterpret_cast<const char *>(image.constScanLine(row)), image.width() * 4);
    impl_->process->write(rtcwire::packet(rtcwire::Video, payload));
}
void VideoLinkRtc::setMicrophoneEnabled(bool enabled)
{
    enabled = enabled && impl_->running && impl_->connected;
    if (impl_->microphoneEnabled == enabled) return;
    impl_->microphoneEnabled = enabled;
    impl_->outgoingAudio.clear();
    if (impl_->ready && impl_->process)
        impl_->process->write(rtcwire::json({{"op", "set-microphone"}, {"enabled", enabled}}));
}
void VideoLinkRtc::setMicrophoneValidator(std::function<bool(quint64)> current)
{
    impl_->outgoingAudio.clear();
    impl_->microphoneCurrent = std::move(current);
}
void VideoLinkRtc::sendMicrophoneAudio(const QByteArray &pcm, quint64 revision)
{
    if (!impl_->running || !impl_->connected || !impl_->microphoneEnabled || !impl_->process) return;
    impl_->outgoingAudio.push(pcm, impl_->audioClock.elapsed(), revision);
    impl_->drainAudio();
}
void VideoLinkRtc::stop()
{
    const bool wasRunning = impl_->running;
    impl_->stopping = true; impl_->ready = false; impl_->running = false; impl_->connected = false;
    impl_->microphoneEnabled = false; impl_->pendingJoin = {};
    impl_->outgoingAudio.clear();
    impl_->heartbeat.stop(); impl_->timeout.stop();
    auto *process = impl_->process.data();
    impl_->process.clear();
    if (process) {
        QObject::disconnect(process, nullptr, this, nullptr);
        process->setParent(QCoreApplication::instance());
        if (process->state() == QProcess::NotRunning) process->deleteLater();
        else {
            QObject::connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), process,
                             [process](int, QProcess::ExitStatus) { process->deleteLater(); });
            process->write(rtcwire::json({{"op", "stop"}}));
            process->closeWriteChannel();
            QTimer::singleShot(5000, process, [process] {
                if (process->state() != QProcess::NotRunning) process->kill();
            });
        }
    }
    impl_->input.clear();
    if (wasRunning) emit disconnected();
}
} // namespace livehime
