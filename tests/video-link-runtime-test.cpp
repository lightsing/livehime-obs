#include "video-link-runtime-acquisition.hpp"
#include "rtc-host/runtime-manifest.hpp"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTemporaryDir>
#include <QTimer>
#include <cstring>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

using namespace livehime;
namespace {
void check(bool ok, const char *reason) { if (!ok) { std::fprintf(stderr, "%s\n", reason); std::exit(1); } }
const QByteArray Installer("signed-fixture-installer");
const QByteArray LegacyInstaller("signed-legacy-fixture-installer");
const QByteArray FutureInstaller("signed-future-fixture-installer");
const QString Version = "8.15.0.11311";
QJsonObject metadata(const QByteArray &installer = Installer) {
    return {{"code", 0}, {"data", QJsonObject{{"curr_version", Version}, {"build", 11311},
        {"file_size", QString::number(installer.size())},
        {"file_md5", QString::fromLatin1(QCryptographicHash::hash(installer, QCryptographicHash::Md5).toHex())},
        {"download_url", "https://dl.hdslb.com/bili/bililive/win/Livehime-Win-beta-8.15.0.11311-x64.exe"}}}};
}
QByteArray read(const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{}; }
bool write(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath()); QFile f(path); return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}
class Reply final : public QNetworkReply {
public:
    Reply(const QNetworkRequest &request, QByteArray body, QObject *parent) : QNetworkReply(parent), body_(std::move(body)) {
        setRequest(request); setUrl(request.url()); setOperation(QNetworkAccessManager::GetOperation);
        setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200); setHeader(QNetworkRequest::ContentLengthHeader, body_.size());
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        QTimer::singleShot(0, this, [this] { emit readyRead(); if (!isFinished()) { setFinished(true); emit finished(); } });
    }
    void abort() override { if (!isFinished()) { setError(OperationCanceledError, "cancelled"); setFinished(true); emit finished(); } }
    qint64 bytesAvailable() const override { return body_.size() - offset_ + QNetworkReply::bytesAvailable(); }
protected:
    qint64 readData(char *out, qint64 maximum) override {
        const auto count = std::min<qint64>(maximum, body_.size() - offset_);
        if (!count) return -1; std::memcpy(out, body_.constData() + offset_, size_t(count)); offset_ += count; return count;
    }
private:
    QByteArray body_; qint64 offset_ = 0;
};
class Network final : public QNetworkAccessManager {
public:
    QByteArray info = QJsonDocument(metadata()).toJson(), installer = Installer;
    int metadataRequests = 0, installerRequests = 0;
protected:
    QNetworkReply *createRequest(Operation op, const QNetworkRequest &request, QIODevice *) override {
        check(op == GetOperation && request.rawHeader("Cookie").isEmpty() && request.rawHeader("Authorization").isEmpty(), "runtime requests are anonymous read-only GET");
        if (request.url().host() == "api.live.bilibili.com") { ++metadataRequests; return new Reply(request, info, this); }
        check(rtcacquire::trustedInstallerUrl(request.url()), "downloader never reaches untrusted origin");
        ++installerRequests;
        return new Reply(request, request.url().fileName().contains("5.15.0.7025") ? LegacyInstaller :
            request.url().fileName().contains("9.0.0.12000") ? FutureInstaller : installer, this);
    }
};
VideoLinkRuntimeAcquisition::Options options(const QString &cache, bool valid = true, QString package = Version) {
    VideoLinkRuntimeAcquisition::Options result;
    result.cacheDirectory = cache;
    result.compatibilityFallback.size = Installer.size();
    result.compatibilityFallback.md5 = QCryptographicHash::hash(Installer, QCryptographicHash::Md5).toHex();
    result.compatibilityFallback.sha256 = QCryptographicHash::hash(Installer, QCryptographicHash::Sha256).toHex();
    result.runtimeFiles = {"plugins/engine.dll", "bridge/bridge.dll"};
    result.extractorProgram = QCoreApplication::applicationFilePath();
    result.extractorArguments = [](const QString &installer, const QString &destination) { return QStringList{"--extract-fixture", installer, destination}; };
    result.verifyInstaller = [](const QString &path) { return read(path) == Installer ? QString{} : QStringLiteral("signature rejected"); };
    result.validateRuntime = [valid, package](const QString &root, QString *reason, QString *version) {
        const bool accepted = valid && read(root + "/plugins/engine.dll") == "engine" && read(root + "/bridge/bridge.dll") == "bridge";
        if (reason) *reason = accepted ? QString{} : QStringLiteral("unsupported runtime");
        if (version) *version = package;
        return accepted;
    };
    return result;
}
bool run(VideoLinkRuntimeAcquisition &job, int *readyCount = nullptr, QString *root = nullptr) {
    QEventLoop loop; bool finished = false, success = false;
    const auto a = QObject::connect(&job, &VideoLinkRuntimeAcquisition::ready, &loop, [&](const QString &directory, const QString &, bool latest) {
        if (readyCount) ++*readyCount; if (root) *root = directory;
        if (latest || !job.busy()) { finished = success = true; loop.quit(); }
    });
    const auto b = QObject::connect(&job, &VideoLinkRuntimeAcquisition::failed, &loop, [&](const QString &) { finished = true; loop.quit(); });
    QTimer::singleShot(15000, &loop, &QEventLoop::quit); job.start(); if (!finished) loop.exec();
    QObject::disconnect(a); QObject::disconnect(b);
    check(finished, "runtime operation must complete asynchronously within test budget"); return success;
}
}
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (app.arguments().value(1) == "--live-cache") {
        VideoLinkRuntimeAcquisition::Options configuration;
        configuration.cacheDirectory = app.arguments().value(2);
        configuration.runtimeFiles = rtcruntime::relativeFiles();
        for (const auto &path : QStringList{"obs-bilirtc-loader.dll", "plugins/rtc-colive.dll", "plugins/bilibili-rtc.dll", "data/plugins/rtc-colive/remote_placeholder.png"})
            if (!configuration.runtimeFiles.contains(path)) configuration.runtimeFiles.append(path);
        configuration.validateRuntime = [](const QString &root, QString *reason, QString *version) {
            rtcruntime::Description descriptor;
            const bool supported = rtcruntime::supported(root, &descriptor, reason);
            if (version) *version = descriptor.packageVersion;
            return supported;
        };
        VideoLinkRuntimeAcquisition job(configuration);
        QEventLoop loop; int result = 1;
        QObject::connect(&job, &VideoLinkRuntimeAcquisition::changed, &loop, [&] {
            std::fprintf(stdout, "%s\n", job.status().toUtf8().constData()); std::fflush(stdout);
        });
        QObject::connect(&job, &VideoLinkRuntimeAcquisition::ready, &loop, [&](const QString &root, const QString &version, bool latest) {
            std::fprintf(stdout, "READY version=%s latest=%d directory=%s\n", version.toUtf8().constData(), latest ? 1 : 0, root.toUtf8().constData()); std::fflush(stdout);
            if (!job.busy()) { result = 0; loop.quit(); }
        });
        QObject::connect(&job, &VideoLinkRuntimeAcquisition::failed, &loop, [&](const QString &) { loop.quit(); });
        job.start(); if (job.busy()) loop.exec(); return result;
    }
    if (app.arguments().value(1) == "--extract-fixture") {
        const auto installer = app.arguments().value(2), root = app.arguments().value(3);
        const bool legacy = read(installer) == LegacyInstaller;
        const bool future = read(installer) == FutureInstaller;
        if (!legacy && !future && read(installer) != Installer) return 2;
        // Include an unrelated file: acquisition must only publish its allowlist.
        return write(root + "/plugins/engine.dll", legacy ? "engine-old" : future ? "engine-future" : "engine") &&
            write(root + "/bridge/bridge.dll", legacy ? "bridge-old" : future ? "bridge-future" : "bridge") &&
            write(root + "/unrelated.exe", "never-publish") ? 0 : 3;
    }
    auto valid = metadata();
    check(std::holds_alternative<rtcacquire::Release>(rtcacquire::parseRelease(QJsonDocument(valid).toJson())), "official metadata accepted");
    for (const QString bad : {"http://dl.hdslb.com/bili/bililive/win/Livehime-Win-beta-8.15.0.11311-x64.exe",
                              "https://dl.hdslb.com.evil.example/bili/bililive/win/Livehime-Win-beta-8.15.0.11311-x64.exe",
                              "https://dl.hdslb.com/bili/bililive/win/Livehime-Win-beta-8.15.0.11311-x64.exe?token=x"}) {
        auto badInfo = valid.value("data").toObject(); badInfo["download_url"] = bad; valid["data"] = badInfo;
        check(std::holds_alternative<ApiError>(rtcacquire::parseRelease(QJsonDocument(valid).toJson())), "untrusted download source rejected");
    }
    check(std::holds_alternative<ApiError>(rtcacquire::unpackPinnedTool("not the pinned release")), "untrusted extractor archive rejected before any execution");
    QTemporaryDir temporary; check(temporary.isValid(), "private test cache");
    const auto cache = temporary.path() + "/cache";
    Network network; QString published;
    {
        VideoLinkRuntimeAcquisition job(options(cache), nullptr, &network);
        check(network.metadataRequests == 0 && network.installerRequests == 0, "constructing runtime acquisition performs no startup download");
        check(run(job, nullptr, &published), "verified runtime download extract and publication succeeds");
        check(read(published + "/plugins/engine.dll") == "engine" && !QFileInfo::exists(published + "/unrelated.exe"), "only required runtime files published");
        check(!QFileInfo::exists(cache + "/acquisition.lock") && !job.busy(), "completion releases interprocess lock");
    }
    const auto pointer = read(cache + "/current.json");
    {
        VideoLinkRuntimeAcquisition job(options(cache), nullptr, &network); const auto downloads = network.installerRequests;
        check(run(job) && network.installerRequests == downloads, "matching verified cache reused without installer download");
    }
    check(write(published + "/plugins/engine.dll", "tampered"), "tamper fixture");
    {
        VideoLinkRuntimeAcquisition job(options(cache), nullptr, &network); const auto downloads = network.installerRequests;
        check(run(job) && network.installerRequests == downloads + 1 && read(cache + "/current.json") != pointer, "tampered cache is rejected and replaced atomically");
    }
    const auto goodPointer = read(cache + "/current.json");
    {
        Network bad; bad.installer = "bad";
        VideoLinkRuntimeAcquisition job(options(temporary.path() + "/bad"), nullptr, &bad);
        check(!run(job) && !QFileInfo::exists(temporary.path() + "/bad/current.json"), "truncated download never published");
        bad.installer = Installer; check(run(job), "failed runtime download can be retried");
    }
    {
        Network mismatched;
        VideoLinkRuntimeAcquisition job(options(temporary.path() + "/old", true, "5.15.0.7025"), nullptr, &mismatched);
        check(!run(job) && !QFileInfo::exists(temporary.path() + "/old/current.json"), "old ABI is never labelled latest package");
    }
    {
        Network unsupported;
        VideoLinkRuntimeAcquisition job(options(temporary.path() + "/unsupported", false), nullptr, &unsupported);
        check(!run(job) && read(cache + "/current.json") == goodPointer, "unsupported newest files do not replace existing good cache");
    }
    {
        Network fallbackNetwork;
        auto configuration = options(temporary.path() + "/fallback");
        configuration.compatibilityFallback = rtcacquire::compatibilityRelease();
        configuration.compatibilityFallback.version = "5.15.0.7025";
        configuration.compatibilityFallback.build = 7025;
        configuration.compatibilityFallback.url = QUrl("https://dl.hdslb.com/bili/bililive/win/Livehime-Win-beta-5.15.0.7025-x64.exe");
        configuration.compatibilityFallback.size = LegacyInstaller.size();
        configuration.compatibilityFallback.md5 = QCryptographicHash::hash(LegacyInstaller, QCryptographicHash::Md5).toHex();
        configuration.compatibilityFallback.sha256 = QCryptographicHash::hash(LegacyInstaller, QCryptographicHash::Sha256).toHex();
        configuration.verifyInstaller = [](const QString &path) { return read(path) == Installer || read(path) == LegacyInstaller ? QString{} : QStringLiteral("signature rejected"); };
        configuration.validateRuntime = [](const QString &root, QString *reason, QString *version) {
            const bool legacy = read(root + "/plugins/engine.dll") == "engine-old" && read(root + "/bridge/bridge.dll") == "bridge-old";
            if (reason) *reason = legacy ? QString{} : QStringLiteral("newest bridge unavailable");
            if (version) *version = legacy ? QStringLiteral("5.15.0.7025") : QString{};
            return legacy;
        };
        VideoLinkRuntimeAcquisition first(configuration, nullptr, &fallbackNetwork); QString fallbackRoot;
        check(run(first, nullptr, &fallbackRoot) && first.status().contains("5.15.0.7025") &&
            !first.status().contains("最新 RTC 组件 5.15"), "verified compatibility fallback reports actual legacy version");
        check(fallbackNetwork.installerRequests == 2 && read(fallbackRoot + "/plugins/engine.dll") == "engine-old", "fallback downloads official target and legacy packages exactly once");
        VideoLinkRuntimeAcquisition reopen(configuration, nullptr, &fallbackNetwork);
        check(run(reopen) && fallbackNetwork.installerRequests == 2, "verified unsupported latest inspection and good legacy cache avoid repeated large downloads");
        auto strictCurrent = configuration;
        strictCurrent.compatibilityFallback = options(configuration.cacheDirectory).compatibilityFallback;
        VideoLinkRuntimeAcquisition brokenKnown(strictCurrent, nullptr, &fallbackNetwork);
        check(!run(brokenKnown) && fallbackNetwork.installerRequests == 2,
            "known current package failing validation is an error even with a verified old cache, never a silent old-version success");
        configuration.validateRuntime = [](const QString &root, QString *reason, QString *version) {
            const auto engine = read(root + "/plugins/engine.dll"), bridge = read(root + "/bridge/bridge.dll");
            const bool current = engine == "engine" && bridge == "bridge";
            const bool legacy = engine == "engine-old" && bridge == "bridge-old";
            if (reason) *reason = current || legacy ? QString{} : QStringLiteral("unsupported runtime");
            if (version) *version = current ? Version : legacy ? QStringLiteral("5.15.0.7025") : QString{};
            return current || legacy;
        };
        QString activated;
        VideoLinkRuntimeAcquisition upgrade(configuration, nullptr, &fallbackNetwork);
        check(run(upgrade, nullptr, &activated) && activated.contains("/inspected/") && fallbackNetwork.installerRequests == 2,
            "upgraded provider activates already inspected latest files without redownload");
        VideoLinkRuntimeAcquisition restart(configuration, nullptr, &fallbackNetwork);
        check(run(restart) && fallbackNetwork.installerRequests == 2,
            "inspected current.json activation remains recognized across restart");
    }
    {
        // A future official package may have an unsupported ABI. Preserve its
        // inspected identity, then acquire the current verified 8.15 pair.
        Network future;
        auto document = metadata(FutureInstaller);
        auto data = document.value("data").toObject();
        data["curr_version"] = "9.0.0.12000"; data["build"] = 12000;
        data["download_url"] = "https://dl.hdslb.com/bili/bililive/win/Livehime-Win-beta-9.0.0.12000-x64.exe";
        document["data"] = data; future.info = QJsonDocument(document).toJson();
        auto configuration = options(temporary.path() + "/future");
        configuration.verifyInstaller = [](const QString &path) {
            return read(path) == Installer || read(path) == FutureInstaller ? QString{} : QStringLiteral("signature rejected");
        };
        QString root;
        VideoLinkRuntimeAcquisition cold(configuration, nullptr, &future);
        check(run(cold, nullptr, &root) && cold.status().contains(Version) && cold.status().contains("9.0.0.12000") &&
            future.installerRequests == 2 && read(root + "/plugins/engine.dll") == "engine",
            "unknown future falls back to verified actual 8.15, never downloads 5.15 or labels compatibility latest");
        VideoLinkRuntimeAcquisition warm(configuration, nullptr, &future);
        check(run(warm) && future.installerRequests == 2, "future inspection and verified current compatibility cache survive reopening");
    }
    {
        Network anomaly;
        auto data = metadata().value("data").toObject(); data["file_md5"] = QString(32, '0');
        anomaly.info = QJsonDocument(QJsonObject{{"code",0},{"data",data}}).toJson();
        VideoLinkRuntimeAcquisition known(options(temporary.path() + "/known-anomaly"), nullptr, &anomaly);
        check(!run(known) && anomaly.installerRequests == 0, "known official version with changed package identity fails without legacy fallback");
    }
    {
        Network unsignedPackage;
        auto configuration = options(temporary.path() + "/signature-failed");
        configuration.verifyInstaller = [](const QString &) { return QStringLiteral("signature rejected"); };
        VideoLinkRuntimeAcquisition rejected(configuration, nullptr, &unsignedPackage);
        check(!run(rejected) && unsignedPackage.installerRequests == 1 &&
            !QFileInfo::exists(configuration.cacheDirectory + "/current.json"),
            "known official package with invalid signer fails without publishing or downloading an older fallback");
    }
    check(!rtcacquire::verifyOfficialInstaller(published + "/plugins/engine.dll").isEmpty(), "real Authenticode check rejects unsigned fixture");
    if (app.arguments().size() == 3 && app.arguments()[1] == "--pinned-tool") {
        const auto extracted = rtcacquire::unpackPinnedTool(read(app.arguments()[2]));
        check(std::holds_alternative<QByteArray>(extracted) && std::get<QByteArray>(extracted).size() > 1000000, "actual pinned InnoUnp archive extracts exact verified program");
    }
    return 0;
}
