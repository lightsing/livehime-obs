#include "video-link-runtime-acquisition.hpp"
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QNetworkAccessManager>
#include <QNetworkCookieJar>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QThread>
#include <QUuid>
#include <QtEndian>
#include <algorithm>
#include <zlib.h>
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>

namespace livehime {
namespace {
constexpr qint64 MaxInstaller = 2LL * 1024 * 1024 * 1024;
constexpr qint64 MaxToolZip = 20 * 1024 * 1024;
constexpr auto Metadata = "https://api.live.bilibili.com/xlive/app-blink/v1/liveVersionInfo/getHomePageLiveVersion?system_version=2";
constexpr auto ToolUrl = "https://github.com/jrathlev/InnoUnpacker-Windows-GUI/releases/download/ui_2_2_14/innounp-2.zip";
constexpr auto ToolZipHash = "078ddb005aa17e669f0b5545980bff92200f7401418174172dca0d75f9e5d8f0";
constexpr auto ToolHash = "516be0ae6b7d7e402e31e6bc2c9f81f6f0b5552beb68e88676da7af4bd95b16d";
ApiError invalid(const QString &text) { return {ApiError::Kind::InvalidResponse, text}; }
bool versionValid(const QString &s) { return QRegularExpression(QStringLiteral("^[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+$")).match(s).hasMatch(); }
bool relativeSafe(const QString &s)
{
    return !s.isEmpty() && !QDir::isAbsolutePath(s) && !s.contains('\\') && !s.contains(':') &&
        !s.split('/').contains("..") && !s.split('/').contains(".") && !s.contains("//");
}
bool plainTree(const QString &root)
{
    if (!QDir(root).isAbsolute() || QFileInfo(root).isSymLink() || QFileInfo(root).isJunction()) return false;
    QDirIterator entries(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
    while (entries.hasNext()) {
        entries.next();
        const auto info = entries.fileInfo();
        if (info.isSymLink() || info.isJunction() || (!info.isFile() && !info.isDir())) return false;
    }
    return true;
}
QByteArray digest(const QString &path, QCryptographicHash::Algorithm algorithm)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || QFileInfo(path).isSymLink()) return {};
    QCryptographicHash hash(algorithm);
    while (!file.atEnd()) {
        if (QThread::currentThread()->isInterruptionRequested()) return {};
        const auto bytes = file.read(1024 * 1024);
        if (bytes.isEmpty() && file.error() != QFile::NoError) return {};
        hash.addData(bytes);
    }
    return hash.result().toHex();
}
bool jsonSave(const QString &path, const QJsonObject &data)
{
    QSaveFile file(path);
    const auto bytes = QJsonDocument(data).toJson(QJsonDocument::Compact);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit();
}
QJsonObject jsonRead(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 256 * 1024 || QFileInfo(path).isSymLink()) return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}
bool trustedToolUrl(const QUrl &url)
{
    const auto host = url.host().toLower();
    return url.scheme() == "https" && url.userInfo().isEmpty() && !url.hasFragment() &&
        (url.port() == -1 || url.port() == 443) &&
        (host == "github.com" || host == "release-assets.githubusercontent.com" || host == "objects.githubusercontent.com");
}
bool fileListSafe(const QStringList &paths)
{
    QSet<QString> seen;
    for (const auto &path : paths) {
        if (!relativeSafe(path) || seen.contains(path.toLower())) return false;
        seen.insert(path.toLower());
    }
    return !paths.isEmpty();
}
void removeStage(const QString &cache, const QString &stage)
{
    if (!stage.isEmpty() && QFileInfo(stage).absolutePath() == QDir(cache).absolutePath() &&
        QFileInfo(stage).fileName().startsWith(".stage-") && plainTree(stage)) QDir(stage).removeRecursively();
}
struct Cached { QString root, version; };
QJsonObject verifiedPayload(const QString &root, const VideoLinkRuntimeAcquisition::Options &options)
{
    const auto manifest = jsonRead(QDir(root).filePath("runtime.json"));
    const auto files = manifest.value("files").toObject();
    if (!plainTree(root) || manifest.value("schema").toInt() != 1 || !versionValid(manifest.value("version").toString()) || files.isEmpty()) return {};
    QSet<QString> permitted{"runtime.json"};
    for (auto i = files.begin(); i != files.end(); ++i) {
        if (!relativeSafe(i.key()) || !options.runtimeFiles.contains(i.key()) ||
            !QRegularExpression(QStringLiteral("^[a-f0-9]{64}$")).match(i.value().toString()).hasMatch() ||
            digest(QDir(root).filePath(i.key()), QCryptographicHash::Sha256) != i.value().toString().toLatin1()) return {};
        permitted.insert(i.key());
    }
    QDirIterator actual(root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (actual.hasNext()) if (!permitted.contains(QDir(root).relativeFilePath(actual.next()))) return {};
    return manifest;
}
Cached cachedRuntime(const VideoLinkRuntimeAcquisition::Options &options)
{
    const auto pointer = jsonRead(QDir(options.cacheDirectory).filePath("current.json"));
    const auto relative = pointer.value("directory").toString();
    if (!relativeSafe(relative) || (!relative.startsWith("runtimes/") && !relative.startsWith("inspected/"))) return {};
    const auto root = QDir(options.cacheDirectory).filePath(relative);
    const auto manifest = verifiedPayload(root, options);
    if (manifest.isEmpty()) return {};
    QString reason, version;
    if (!options.validateRuntime(root, &reason, &version) || version != manifest.value("version").toString()) return {};
    return {root, version};
}
}

namespace rtcacquire {
Release compatibilityRelease()
{
    Release result;
    result.version = "8.15.0.11311"; result.build = 11311; result.size = 364156040;
    result.md5 = "514fd76d7dd2ccd1656362a0c1c6685a";
    result.sha256 = "cb13cc776a4c6e801e97ef9345ece88c3a524563ac633a7797cb7d58e66f2bae";
    result.url = QUrl(QStringLiteral("https://dl.hdslb.com/bili/bililive/win/Livehime-Win-beta-8.15.0.11311-x64.exe"));
    return result;
}
bool trustedInstallerUrl(const QUrl &url)
{
    return url.isValid() && url.scheme() == "https" && url.host().compare("dl.hdslb.com", Qt::CaseInsensitive) == 0 &&
        (url.port() == -1 || url.port() == 443) && url.userInfo().isEmpty() && !url.hasQuery() && !url.hasFragment() &&
        QRegularExpression(QStringLiteral("^/bili/bililive/win/Livehime-Win-(?:beta-)?[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+-x64\\.exe$")).match(url.path()).hasMatch();
}
Result<Release> parseRelease(const QByteArray &json)
{
    const auto envelope = QJsonDocument::fromJson(json).object();
    const auto data = envelope.value("data").toObject();
    Release release;
    release.version = data.value("curr_version").toString();
    release.build = data.value("build").toInt();
    bool sizeOk = false;
    const auto size = data.value("file_size");
    release.size = size.isString() ? size.toString().toLongLong(&sizeOk) : size.toInteger(-1);
    if (!size.isString()) sizeOk = size.isDouble();
    release.md5 = data.value("file_md5").toString().toLatin1().toLower();
    release.url = QUrl(data.value("download_url").toString(), QUrl::StrictMode);
    if (envelope.value("code").toInt(-1) != 0 || !versionValid(release.version) || release.build <= 0 ||
        release.version.section('.', -1).toInt() != release.build || !sizeOk || release.size <= 0 || release.size > MaxInstaller ||
        !QRegularExpression(QStringLiteral("^[a-f0-9]{32}$")).match(QString::fromLatin1(release.md5)).hasMatch() ||
        !trustedInstallerUrl(release.url) || !release.url.fileName().contains("-" + release.version + "-x64.exe"))
        return invalid(QStringLiteral("官网没有返回有效的 Windows x64 直播姬版本信息。"));
    return release;
}
QString verifyOfficialInstaller(const QString &path)
{
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    WINTRUST_FILE_INFO file{}; file.cbStruct = sizeof(file); file.pcwszFilePath = native.c_str();
    WINTRUST_DATA trust{}; trust.cbStruct = sizeof(trust); trust.dwUIChoice = WTD_UI_NONE;
    trust.fdwRevocationChecks = WTD_REVOKE_NONE; trust.dwUnionChoice = WTD_CHOICE_FILE; trust.pFile = &file;
    trust.dwStateAction = WTD_STATEACTION_VERIFY; trust.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const auto result = WinVerifyTrust(nullptr, &policy, &trust);
    bool signer = false;
    if (result == ERROR_SUCCESS) {
        auto *provider = WTHelperProvDataFromStateData(trust.hWVTStateData);
        auto *chain = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        auto *certificate = chain && chain->csCertChain ? chain->pasCertChain[0].pCert : nullptr;
        if (certificate) {
            wchar_t organization[512]{};
            CertGetNameStringW(certificate, CERT_NAME_ATTR_TYPE, 0, const_cast<char *>(szOID_ORGANIZATION_NAME), organization, 512);
            signer = QString::fromWCharArray(organization) == QStringLiteral("上海幻电信息科技有限公司");
        }
    }
    trust.dwStateAction = WTD_STATEACTION_CLOSE; WinVerifyTrust(nullptr, &policy, &trust);
    return result == ERROR_SUCCESS && signer ? QString{} : QStringLiteral("直播姬安装包的官方数字签名校验未通过。");
}
Result<QByteArray> unpackPinnedTool(const QByteArray &zip)
{
    if (zip.size() > MaxToolZip || QCryptographicHash::hash(zip, QCryptographicHash::Sha256).toHex() != ToolZipHash)
        return invalid(QStringLiteral("解包工具下载校验未通过。"));
    auto u16 = [&](qsizetype n) { return qFromLittleEndian<quint16>(zip.constData() + n); };
    auto u32 = [&](qsizetype n) { return qFromLittleEndian<quint32>(zip.constData() + n); };
    for (qsizetype cursor = 0; cursor + 30 <= zip.size();) {
        if (u32(cursor) != 0x04034b50) break;
        const auto flags = u16(cursor + 6), method = u16(cursor + 8);
        const auto compressed = u32(cursor + 18), expanded = u32(cursor + 22);
        const auto nameSize = u16(cursor + 26), extraSize = u16(cursor + 28);
        const auto payload = cursor + 30 + nameSize + extraSize;
        if ((flags & 9) || payload > zip.size() || compressed > zip.size() - payload || expanded > 16 * 1024 * 1024)
            return invalid(QStringLiteral("解包工具压缩包格式无效。"));
        const auto name = zip.mid(cursor + 30, nameSize);
        if (name == "innounp.exe") {
            QByteArray output;
            if (method == 0 && compressed == expanded) output = zip.mid(payload, compressed);
            else if (method == 8) {
                output.resize(expanded); z_stream stream{};
                stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(zip.constData() + payload)); stream.avail_in = compressed;
                stream.next_out = reinterpret_cast<Bytef *>(output.data()); stream.avail_out = expanded;
                if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) return invalid(QStringLiteral("无法读取解包工具。"));
                const auto status = inflate(&stream, Z_FINISH); inflateEnd(&stream);
                if (status != Z_STREAM_END || stream.total_out != expanded || stream.total_in != compressed) output.clear();
            }
            if (!output.isEmpty() && QCryptographicHash::hash(output, QCryptographicHash::Sha256).toHex() == ToolHash) return output;
            return invalid(QStringLiteral("解包工具程序校验未通过。"));
        }
        cursor = payload + compressed;
    }
    return invalid(QStringLiteral("解包工具压缩包缺少固定版本程序。"));
}
}

struct VideoLinkRuntimeAcquisition::WorkResult {
    QString error, root, version;
    QByteArray sha256;
    bool installer = false;
    bool inspected = false, compatible = false;
};
VideoLinkRuntimeAcquisition::VideoLinkRuntimeAcquisition(Options options, QObject *parent, QNetworkAccessManager *network)
    : QObject(parent), options_(std::move(options)), network_(network ? network : new QNetworkAccessManager(this))
{
    deadline_.setSingleShot(true);
    connect(&deadline_, &QTimer::timeout, this, [this] { fail(QStringLiteral("RTC 组件准备超时，可重新尝试。")); });
    connect(&extractor_, &QProcess::readyReadStandardOutput, this, [this] { extractor_.readAllStandardOutput(); });
    connect(&extractor_, &QProcess::readyReadStandardError, this, [this] { extractor_.readAllStandardError(); });
    connect(&extractor_, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        if (busy_) fail(QStringLiteral("无法启动数据解包工具，请重新准备。"));
    });
    connect(&extractor_, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, [this](int code, QProcess::ExitStatus status) {
        if (!busy_) { removeStage(options_.cacheDirectory, stage_); return; }
        if (status != QProcess::NormalExit || code != 0) { fail(QStringLiteral("官方 RTC 文件提取失败，可重新尝试。")); return; }
        publish();
    });
}
VideoLinkRuntimeAcquisition::~VideoLinkRuntimeAcquisition()
{
    cancel();
    if (worker_) { worker_->requestInterruption(); worker_->wait(); delete worker_.data(); worker_.clear(); }
    if (extractor_.state() != QProcess::NotRunning) { extractor_.kill(); extractor_.waitForFinished(3000); }
    removeStage(options_.cacheDirectory, stage_);
}
void VideoLinkRuntimeAcquisition::state(const QString &text) { if (status_ != text) { status_ = text; emit changed(); } }
void VideoLinkRuntimeAcquisition::cancel()
{
    ++generation_; busy_ = false; deadline_.stop();
    if (reply_) { reply_->disconnect(this); reply_->abort(); reply_->deleteLater(); reply_.clear(); }
    if (worker_) worker_->requestInterruption();
    if (extractor_.state() != QProcess::NotRunning) extractor_.kill();
    if (download_) { download_->close(); download_.reset(); }
    lock_.reset();
    if (!worker_ && extractor_.state() == QProcess::NotRunning) removeStage(options_.cacheDirectory, stage_);
}
void VideoLinkRuntimeAcquisition::fail(const QString &reason)
{
    cancel(); state(reason); emit failed(reason);
}
void VideoLinkRuntimeAcquisition::worker(std::function<WorkResult()> job, std::function<void(WorkResult)> completed)
{
    const auto generation = generation_;
    const auto stage = stage_;
    const auto result = std::make_shared<WorkResult>();
    auto *thread = QThread::create([job = std::move(job), result] { *result = job(); });
    worker_ = thread;
    connect(thread, &QThread::finished, this, [this, thread, generation, stage, result, completed = std::move(completed)] {
        if (worker_ == thread) worker_.clear();
        thread->deleteLater();
        if (generation == generation_ && busy_) completed(*result);
        else removeStage(options_.cacheDirectory, stage);
    });
    thread->start();
}
void VideoLinkRuntimeAcquisition::start()
{
    if (busy_ || worker_ || extractor_.state() != QProcess::NotRunning) return;
    if (!QDir(options_.cacheDirectory).isAbsolute() || QFileInfo(options_.cacheDirectory).isSymLink() || QFileInfo(options_.cacheDirectory).isJunction() ||
        !fileListSafe(options_.runtimeFiles) || !options_.validateRuntime || !options_.verifyInstaller ||
        !QDir().mkpath(options_.cacheDirectory)) { fail(QStringLiteral("无法创建安全的 RTC 用户缓存。")); return; }
    lock_ = std::make_unique<QLockFile>(QDir(options_.cacheDirectory).filePath("acquisition.lock"));
    if (!lock_->tryLock(0)) { fail(QStringLiteral("另一个 OBS 正在准备 RTC 组件，请稍后重试。")); return; }
    ++generation_; busy_ = true; cachedRoot_.clear(); cachedVersion_.clear(); installerSha256_.clear();
    deadline_.start(15 * 60 * 1000);
    state(QStringLiteral("正在校验已有 RTC 缓存…"));
    const auto options = options_;
    worker([options] { const auto cached = cachedRuntime(options); WorkResult r; r.root = cached.root; r.version = cached.version; return r; },
        [this](WorkResult result) {
            if (!result.root.isEmpty()) {
                cachedRoot_ = result.root; cachedVersion_ = result.version;
                emit ready(result.root, result.version, false);
            }
            state(QStringLiteral("正在查询 B 站官网的最新 Windows x64 RTC 组件…"));
            request(QUrl(QString::fromLatin1(Metadata)), 0);
        });
}
void VideoLinkRuntimeAcquisition::request(const QUrl &url, int kind, int redirects)
{
    if ((kind == 0 && url != QUrl(QString::fromLatin1(Metadata))) || (kind == 1 && !trustedToolUrl(url)) ||
        (kind == 2 && !rtcacquire::trustedInstallerUrl(url)) || redirects > 4) {
        fail(QStringLiteral("RTC 下载地址不在官方允许范围内。")); return;
    }
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setRawHeader("Accept", kind ? "application/octet-stream" : "application/json");
    request.setRawHeader("User-Agent", "Livehime-OBS/RTC-runtime"); request.setTransferTimeout(30000);
    const auto limit = kind == 0 ? qint64(256 * 1024) : kind == 1 ? MaxToolZip : release_.size;
    auto *reply = network_->get(request); reply_ = reply; reply->setReadBufferSize(1024 * 1024);
    const auto bytes = std::make_shared<QByteArray>(); const auto received = std::make_shared<qint64>(0);
    const auto failure = std::make_shared<QString>(); const auto generation = generation_;
    connect(reply, &QIODevice::readyRead, this, [this, reply, kind, limit, bytes, received, failure] {
        while (reply->bytesAvailable() > 0) {
            const auto chunk = reply->read(1024 * 1024);
            *received += chunk.size();
            if (*received > limit || reply->header(QNetworkRequest::ContentLengthHeader).toLongLong() > limit) {
                *failure = QStringLiteral("RTC 下载内容超过官网声明的大小。"); reply->abort(); return;
            }
            if (kind == 2) {
                if (!download_ || download_->write(chunk) != chunk.size()) {
                    *failure = QStringLiteral("无法写入 RTC 下载缓存。"); reply->abort(); return;
                }
            } else bytes->append(chunk);
        }
        if (kind == 2) state(QStringLiteral("正在下载官方直播姬并准备 RTC：%1%").arg(*received * 100 / std::max<qint64>(1, limit)));
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, kind, redirects, generation, bytes, received, failure] {
        reply->deleteLater(); if (reply_ == reply) reply_.clear();
        if (generation != generation_ || !busy_) return;
        const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status >= 300 && status < 400) {
            const auto next = reply->url().resolved(reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl());
            if (kind == 2 && download_) { download_->resize(0); download_->seek(0); }
            this->request(next, kind, redirects + 1); return;
        }
        if (!failure->isEmpty()) { fail(*failure); return; }
        if (reply->error() != QNetworkReply::NoError || status != 200) { fail(QStringLiteral("官方 RTC 下载暂时失败，请重新尝试。")); return; }
        if (kind == 0) afterMetadata(*bytes);
        else if (kind == 1) {
            const auto result = rtcacquire::unpackPinnedTool(*bytes);
            if (const auto *error = std::get_if<ApiError>(&result)) { fail(error->message); return; }
            QSaveFile file(tool_); const auto program = std::get<QByteArray>(result);
            if (!file.open(QIODevice::WriteOnly) || file.write(program) != program.size() || !file.commit()) { fail(QStringLiteral("无法保存已校验的解包工具。")); return; }
            ensureInstaller();
        } else {
            if (download_) { download_->close(); download_.reset(); }
            if (*received != release_.size) { fail(QStringLiteral("官方直播姬下载不完整，请重新尝试。")); return; }
            ensureInstaller();
        }
    });
}
void VideoLinkRuntimeAcquisition::afterMetadata(const QByteArray &bytes)
{
    const auto parsed = rtcacquire::parseRelease(bytes);
    if (const auto *error = std::get_if<ApiError>(&parsed)) { fail(error->message); return; }
    release_ = std::get<rtcacquire::Release>(parsed);
    if (release_.version == options_.compatibilityFallback.version) {
        const auto &known = options_.compatibilityFallback;
        if (release_.size != known.size || release_.md5 != known.md5 || release_.url != known.url) {
            fail(QStringLiteral("官网已知版本的安装包标识发生变化，未采用替代组件，请重试或更新插件。")); return;
        }
        release_.sha256 = known.sha256;
    }
    newestRelease_ = release_; newestReason_.clear();
    QDir cache(options_.cacheDirectory); cache.mkpath("downloads"); cache.mkpath("tools"); cache.mkpath("runtimes"); cache.mkpath("inspected");
    installer_ = cache.filePath("downloads/" + release_.version + "-" + QString::fromLatin1(release_.md5) + ".exe");
    tool_ = options_.extractorProgram.isEmpty() ? cache.filePath("tools/innounp-2.71.4.exe") : options_.extractorProgram;
    if (!cachedRoot_.isEmpty() && cachedVersion_ == release_.version) {
        busy_ = false; deadline_.stop(); lock_.reset();
        state(QStringLiteral("已复用官网当前版本 %1 的已验证 RTC 缓存。").arg(cachedVersion_));
        emit ready(cachedRoot_, cachedVersion_, true); return;
    }
    const auto options = options_; const auto release = release_;
    worker([options, release] {
        WorkResult result;
        const auto pointer = jsonRead(QDir(options.cacheDirectory).filePath("inspection.json"));
        const auto relative = pointer.value("directory").toString();
        if (!relativeSafe(relative) || !relative.startsWith("inspected/")) return result;
        const auto root = QDir(options.cacheDirectory).filePath(relative);
        const auto manifest = verifiedPayload(root, options);
        if (manifest.value("version").toString() != release.version || manifest.value("installer_md5").toString().toLatin1() != release.md5) return result;
        const auto requested = manifest.value("requested_files").toArray();
        for (const auto &path : options.runtimeFiles) if (!requested.contains(path)) return result;
        result.root = root; result.version = release.version; result.inspected = true;
        QString actual;
        result.compatible = options.validateRuntime(root, &result.error, &actual) && actual == release.version;
        if (result.compatible && !jsonSave(QDir(options.cacheDirectory).filePath("current.json"), {{"schema", 1}, {"directory", relative}})) {
            result.compatible = false; result.error = QStringLiteral("无法发布已经校验的 RTC 缓存。");
        }
        return result;
    }, [this](WorkResult result) {
        if (result.compatible) {
            busy_ = false; deadline_.stop(); lock_.reset(); state(QStringLiteral("官网当前 RTC 组件 %1 已通过验证。").arg(result.version));
            emit ready(result.root, result.version, true); return;
        }
        if (result.inspected) { compatibilityFallback(result.error); return; }
        ensureTool();
    });
}
void VideoLinkRuntimeAcquisition::compatibilityFallback(const QString &reason)
{
    newestReason_ = reason.isEmpty() ? QStringLiteral("官网当前版本尚缺已验证的 RTC 控制桥") : reason;
    if (newestRelease_.version == options_.compatibilityFallback.version) {
        fail(newestReason_); return;
    }
    if (!cachedRoot_.isEmpty()) {
        busy_ = false; deadline_.stop(); lock_.reset();
        state(QStringLiteral("官网 %1 已核对但暂不可用；继续使用已验证组件 %2。").arg(newestRelease_.version, cachedVersion_));
        emit ready(cachedRoot_, cachedVersion_, false); return;
    }
    if (release_.version == options_.compatibilityFallback.version || !rtcacquire::trustedInstallerUrl(options_.compatibilityFallback.url)) {
        fail(newestReason_); return;
    }
    release_ = options_.compatibilityFallback;
    installer_ = QDir(options_.cacheDirectory).filePath("downloads/" + release_.version + "-" + QString::fromLatin1(release_.md5) + ".exe");
    state(QStringLiteral("官网 %1 暂缺兼容控制桥，正在准备已验证兼容组件 %2（不是最新版）…").arg(newestRelease_.version, release_.version));
    ensureTool();
}
void VideoLinkRuntimeAcquisition::ensureTool()
{
    if (!options_.extractorProgram.isEmpty() || digest(tool_, QCryptographicHash::Sha256) == ToolHash) { ensureInstaller(); return; }
    state(QStringLiteral("正在下载并校验固定版本的数据解包工具…")); request(QUrl(QString::fromLatin1(ToolUrl)), 1);
}
void VideoLinkRuntimeAcquisition::ensureInstaller()
{
    const auto options = options_; const auto path = installer_; const auto release = release_;
    state(QStringLiteral("正在校验官方安装包，不会运行安装器…"));
    worker([options, path, release] {
        WorkResult result;
        if (QFileInfo(path).size() != release.size || digest(path, QCryptographicHash::Md5) != release.md5) return result;
        result.error = options.verifyInstaller(path);
        if (!result.error.isEmpty()) return result;
        result.sha256 = digest(path, QCryptographicHash::Sha256);
        if (!release.sha256.isEmpty() && result.sha256 != release.sha256) { result.error = QStringLiteral("兼容组件官方安装包 SHA-256 校验失败。"); return result; }
        result.installer = !result.sha256.isEmpty(); return result;
    }, [this](WorkResult result) {
        if (!result.error.isEmpty()) { QFile::remove(installer_); fail(result.error); return; }
        if (result.installer) { installerSha256_ = result.sha256; extract(); return; }
        // A newly downloaded file with the declared size but wrong digest must
        // fail this attempt, rather than silently starting an endless redownload.
        const bool mismatched = QFileInfo(installer_).size() == release_.size;
        QFile::remove(installer_);
        if (mismatched) { fail(QStringLiteral("官方安装包摘要校验失败，请重新尝试。")); return; }
        download_ = std::make_unique<QFile>(installer_);
        if (!download_->open(QIODevice::WriteOnly | QIODevice::Truncate)) { fail(QStringLiteral("无法创建 RTC 下载缓存。")); return; }
        state(release_.version == newestRelease_.version ? QStringLiteral("正在下载官网最新直播姬 %1（只提取 RTC 文件）…").arg(release_.version) :
            QStringLiteral("正在下载官方兼容组件 %1（不是最新版，只提取 RTC 文件）…").arg(release_.version));
        request(release_.url, 2);
    });
}
void VideoLinkRuntimeAcquisition::extract()
{
    if (options_.extractorProgram.isEmpty() && digest(tool_, QCryptographicHash::Sha256) != ToolHash) { fail(QStringLiteral("解包工具程序校验未通过。")); return; }
    stage_ = QDir(options_.cacheDirectory).filePath(".stage-" + QUuid::createUuid().toString(QUuid::Id128));
    if (!QDir().mkpath(stage_ + "/extracted")) { fail(QStringLiteral("无法创建 RTC 提取暂存目录。")); return; }
    QStringList arguments;
    if (options_.extractorArguments) arguments = options_.extractorArguments(installer_, stage_ + "/extracted");
    else {
        arguments = {"-x", "-b", "-q", "-y", "-d" + QDir::toNativeSeparators(stage_ + "/extracted"), "-c{app}", QDir::toNativeSeparators(installer_)};
        for (const auto &relative : options_.runtimeFiles) arguments.append("{app}\\" + QString(relative).replace('/', '\\'));
    }
    state(QStringLiteral("正在只读提取并验证官方 RTC 文件…"));
    extractor_.setProgram(tool_); extractor_.setArguments(arguments); extractor_.setWorkingDirectory(stage_);
    extractor_.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *arguments) { arguments->flags |= CREATE_NO_WINDOW; });
    extractor_.start();
}
void VideoLinkRuntimeAcquisition::publish()
{
    const auto options = options_; const auto stage = stage_; const auto release = release_; const auto installerHash = installerSha256_;
    worker([options, stage, release, installerHash] {
        WorkResult result; const auto extracted = stage + "/extracted", payload = stage + "/payload";
        if (!plainTree(extracted) || !QDir().mkpath(payload)) { result.error = QStringLiteral("RTC 提取目录无效。"); return result; }
        QJsonObject files;
        for (const auto &relative : options.runtimeFiles) {
            if (QThread::currentThread()->isInterruptionRequested()) { result.error = QStringLiteral("RTC 准备已取消。"); return result; }
            const auto source = QDir(extracted).filePath(relative);
            if (!QFileInfo::exists(source)) continue; // Validator defines the complete ABI-specific required set.
            const auto target = QDir(payload).filePath(relative);
            if (!QFileInfo(source).isFile() || QFileInfo(source).size() > 256 * 1024 * 1024 ||
                !QDir().mkpath(QFileInfo(target).absolutePath()) || !QFile::copy(source, target)) { result.error = QStringLiteral("RTC 必需文件复制失败。"); return result; }
            const auto hash = digest(target, QCryptographicHash::Sha256);
            if (hash.isEmpty()) { result.error = QStringLiteral("RTC 文件摘要校验失败。"); return result; }
            files.insert(relative, QString::fromLatin1(hash));
        }
        QString version;
        result.compatible = options.validateRuntime(payload, &result.error, &version) && version == release.version;
        if (result.error.isEmpty() && !result.compatible) result.error = QStringLiteral("提取组件与官网目标版本不匹配。");
        const auto relative = (result.compatible ? "runtimes/" : "inspected/") + release.version + "-" + QString::fromLatin1(installerHash.left(16)) + "-" + QUuid::createUuid().toString(QUuid::Id128);
        const auto destination = QDir(options.cacheDirectory).filePath(relative);
        const QJsonObject manifest{{"schema", 1}, {"version", release.version}, {"build", release.build}, {"source", release.url.toString()}, {"compatible", result.compatible},
            {"installer_md5", QString::fromLatin1(release.md5)}, {"installer_sha256", QString::fromLatin1(installerHash)}, {"files", files},
            {"requested_files", QJsonArray::fromStringList(options.runtimeFiles)}};
        if (QThread::currentThread()->isInterruptionRequested()) { result.error = QStringLiteral("RTC 准备已取消。"); return result; }
        if (!jsonSave(payload + "/runtime.json", manifest) || !QDir().rename(payload, destination) ||
            !jsonSave(QDir(options.cacheDirectory).filePath(result.compatible ? "current.json" : "inspection.json"), {{"schema", 1}, {"directory", relative}})) {
            result.error = QStringLiteral("无法原子发布 RTC 缓存，已保留原有版本。"); return result;
        }
        result.root = destination; result.version = release.version; result.inspected = !result.compatible; return result;
    }, [this](WorkResult result) {
        // Only a generated staging child can be deleted; installed Livehime and
        // previously published runtime directories are never modified.
        removeStage(options_.cacheDirectory, stage_);
        if (result.root.isEmpty()) { fail(result.error.isEmpty() ? QStringLiteral("官网最新 RTC 组件暂不兼容，已保留原有可用缓存。") : result.error); return; }
        QFile::remove(installer_);
        if (result.inspected) {
            if (release_.version == newestRelease_.version && release_.version != options_.compatibilityFallback.version) compatibilityFallback(result.error);
            else fail(result.error.isEmpty() ? QStringLiteral("已验证兼容 RTC 组件也未能通过本机验证。") : result.error);
            return;
        }
        busy_ = false; deadline_.stop(); lock_.reset();
        const bool latest = result.version == newestRelease_.version;
        state(latest ? QStringLiteral("官网最新 RTC 组件 %1 已准备完成。").arg(result.version) :
            QStringLiteral("已使用官方兼容 RTC 组件 %1；官网 %2 已核对但暂不可用。").arg(result.version, newestRelease_.version));
        emit ready(result.root, result.version, latest);
    });
}
} // namespace livehime
