#pragma once

#include <QImage>
#include <QRectF>
#include <QString>

#include <functional>
#include <memory>

class QObject;

namespace livehime {

// Call lifecycle methods on the owning UI thread. The frame sink runs on a
// private worker and must not call start()/stop(); stop() waits for it to finish.
// No scene, source, encoder, or output configuration is changed.
class VideoLinkMedia final {
public:
    struct CapturedFrame {
        QImage image;
        quint64 revision = 0;
    };
    VideoLinkMedia();
    ~VideoLinkMedia();
    VideoLinkMedia(const VideoLinkMedia &) = delete;
    VideoLinkMedia &operator=(const VideoLinkMedia &) = delete;

    bool start(QRectF normalizedCrop, std::function<void(QImage)> sendCropped);
    bool startRevisioned(QRectF normalizedCrop, std::function<void(CapturedFrame)> sendCropped);
    // A queued frame may be sent only while this revision still matches. Crop,
    // format, start and stop changes invalidate frames already in delivery.
    quint64 captureRevision() const;
    // Match the isolated RTC encoder, including portrait formats. At most
    // 2073600 pixels, each side64..1920, width multiple4 and height multiple2.
    // Never upscales a smaller ROI. Preview size remains independently bounded.
    bool setCaptureFormat(QSize maximumSize, int framesPerSecond);
    void setCrop(QRectF normalizedCrop);
    void setRemoteFrame(QImage frame);
    // One clean Program thumbnail on the owning UI thread. Receiver must belong
    // to that thread. Works before start; never sends to RTC or changes Program.
    // stop() or receiver destruction cancels delivery.
    bool requestPreview(QObject *receiver, std::function<void(QImage)> ready);
    void stop();
    QString lastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace livehime
