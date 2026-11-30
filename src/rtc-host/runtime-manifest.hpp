#pragma once

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QStringList>

namespace livehime::rtcruntime {
enum class Backend { Unknown, ObsVendor092, Colive815 };
struct Description {
    QString packageVersion;
    QString sdkVersion;
    QString modulePath;
    QString enginePath;
    Backend backend = Backend::Unknown;
};
inline bool digestMatches(const QString &path, const QByteArray &expected)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    return hash.addData(&file) && hash.result().toHex() == expected;
}
inline bool identify(const QString &root, Description *description = nullptr)
{
    const QDir directory(root);
    if (digestMatches(directory.filePath("obs-bilirtc/obs-bilirtc.dll"), "89b91ea41ff83edacbe630dedd4818bb29cd42e5cbed2495c8b1883e2da50f70") &&
        digestMatches(directory.filePath("plugins/bilibili-rtc.dll"), "be25dd3449977e49c0d84fba8f744611570d7692cd17c48988767a69d0b229ca")) {
        if (description) *description = {QStringLiteral("5.15.0.7025"), QStringLiteral("2.2.12.0"),
            directory.filePath("obs-bilirtc/obs-bilirtc.dll"), directory.filePath("plugins/bilibili-rtc.dll"), Backend::ObsVendor092};
        return true;
    }
    if (digestMatches(directory.filePath("plugins/rtc-colive.dll"), "da7759877851cb129bcfb77b18dd2855afe631ff221676dfa6177298f28d1071") &&
        digestMatches(directory.filePath("plugins/bilibili-rtc.dll"), "fbcf5205b89441f6e0c5a33745efb728ca550d12f64d15580101f4660aa2f29f") &&
        digestMatches(directory.filePath("obs-bilirtc-loader.dll"), "cb4dc978047abc6cc7a7609f259a6372ee1f054e8914b04d57406318e3ea20d8") &&
        digestMatches(directory.filePath("libcurl.dll"), "1d6ad49b9b734bed0cd85aea59c029ee3a9cd848f0ad2f6ffe2740c5c93d0523") &&
        digestMatches(directory.filePath("data/plugins/rtc-colive/remote_placeholder.png"), "5324f04e495183147d68f853d655a23150cd720cf4c26c84771e34859b7363ca")) {
        if (description) *description = {QStringLiteral("8.15.0.11311"), QStringLiteral("2.7.10.65"),
            directory.filePath("plugins/rtc-colive.dll"), directory.filePath("plugins/bilibili-rtc.dll"), Backend::Colive815};
        return true;
    }
    if (description) *description = {};
    return false;
}
inline bool supported(const QString &root, Description *description = nullptr, QString *reason = nullptr)
{
    Description found;
    const bool known = identify(root, &found);
    if (description) *description = found;
    if (known && (found.backend == Backend::ObsVendor092 || found.backend == Backend::Colive815)) {
        if (reason) reason->clear();
        return true;
    }
    if (reason) {
        *reason = QStringLiteral("未找到配套的官方 RTC 组件，请选择直播姬的安装或解包目录");
    }
    return false;
}
inline QStringList relativeFiles()
{
    return {QStringLiteral("obs-bilirtc/obs-bilirtc.dll"), QStringLiteral("plugins/bilibili-rtc.dll"),
        QStringLiteral("obs-bilirtc-loader.dll"), QStringLiteral("libcurl.dll"), QStringLiteral("plugins/rtc-colive.dll"),
        QStringLiteral("data/plugins/rtc-colive/remote_placeholder.png")};
}
} // namespace livehime::rtcruntime
