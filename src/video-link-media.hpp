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
    VideoLinkMedia();
    ~VideoLinkMedia();
    VideoLinkMedia(const VideoLinkMedia &) = delete;
    VideoLinkMedia &operator=(const VideoLinkMedia &) = delete;

    bool start(QRectF normalizedCrop, std::function<void(QImage)> sendCropped);
    // Match the isolated RTC encoder. Defaults to 1280x720 / 30 FPS; never
    // upscales a smaller ROI. Preview size remains independently bounded.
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
