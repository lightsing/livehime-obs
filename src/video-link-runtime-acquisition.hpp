#pragma once

#include "protocol.hpp"
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QStringList>
#include <QTimer>
#include <memory>

class QFile;
class QLockFile;
class QNetworkAccessManager;
class QNetworkReply;
class QThread;

namespace livehime::rtcacquire {
struct Release {
    QString version;
    int build = 0;
    qint64 size = 0;
    QByteArray md5;
    QByteArray sha256;
    QUrl url;
};
Result<Release> parseRelease(const QByteArray &json);
Release compatibilityRelease();
bool trustedInstallerUrl(const QUrl &url);
QString verifyOfficialInstaller(const QString &path);
Result<QByteArray> unpackPinnedTool(const QByteArray &zip);
}

namespace livehime {
class VideoLinkRuntimeAcquisition final : public QObject {
    Q_OBJECT
public:
    struct Options {
        QString cacheDirectory;
        QStringList runtimeFiles;
        // Pure, offline checks; invoked on a worker thread. packageVersion is
        // the original official package identity, never inferred from SDK ABI.
        std::function<bool(const QString &, QString *, QString *)> validateRuntime;
        std::function<QString(const QString &)> verifyInstaller = rtcacquire::verifyOfficialInstaller;
        rtcacquire::Release compatibilityFallback = rtcacquire::compatibilityRelease();
        // Production uses the hash-pinned data-only InnoUnp. These two fields
        // also support an offline extractor fixture in unit tests.
        QString extractorProgram;
        std::function<QStringList(const QString &, const QString &)> extractorArguments;
    };
    explicit VideoLinkRuntimeAcquisition(Options, QObject *parent = nullptr, QNetworkAccessManager *network = nullptr);
    ~VideoLinkRuntimeAcquisition() override;
    void start();
    void cancel();
    bool busy() const { return busy_; }
    QString status() const { return status_; }
signals:
    void changed();
    void ready(const QString &root, const QString &packageVersion, bool latest);
    void failed(const QString &reason);
private:
    struct WorkResult;
    void state(const QString &status);
    void fail(const QString &reason);
    void request(const QUrl &, int kind, int redirects = 0);
    void afterMetadata(const QByteArray &);
    void compatibilityFallback(const QString &reason);
    void ensureTool();
    void ensureInstaller();
    void extract();
    void publish();
    void worker(std::function<WorkResult()> job, std::function<void(WorkResult)> completed);
    Options options_;
    QNetworkAccessManager *network_ = nullptr;
    QPointer<QNetworkReply> reply_;
    QPointer<QThread> worker_;
    QProcess extractor_;
    QTimer deadline_;
    std::unique_ptr<QFile> download_;
    std::unique_ptr<QLockFile> lock_;
    rtcacquire::Release release_;
    rtcacquire::Release newestRelease_;
    QString newestReason_;
    QString status_, installer_, tool_, stage_, cachedRoot_, cachedVersion_;
    QByteArray installerSha256_;
    quint64 generation_ = 0;
    bool busy_ = false;
};
} // namespace livehime
