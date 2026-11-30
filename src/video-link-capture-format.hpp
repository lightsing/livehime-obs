#pragma once

#include <QJsonObject>
#include <QSize>

namespace livehime {
// One run's raw video contract is shared by the RTC helper and Program capture.
// Server updates may change the next requested format while the active run
// retains the exact dimensions both sides were started with.
class VideoLinkCaptureFormat final {
public:
    static QSize resolve(QSize program, const QJsonObject &streamControl)
    {
        // Native 8.15 GetSceneInfo RVA 0x3e3489 uses width > height for
        // horizontal, so square canvases follow the vertical branch too.
        const bool portrait = program.isValid() && program.width() <= program.height();
        QSize size = portrait ? QSize(720, 1280) : QSize(1280, 720);
        const auto resolution = streamControl.value("pub_sub_control").toObject().value("rtc_resolution").toObject();
        const auto width = resolution.value(portrait ? "vertical_width" : "horizontal_width").toInt();
        const auto height = resolution.value(portrait ? "vertical_height" : "horizontal_height").toInt();
        if (width >= 64 && width <= 1920 && height >= 64 && height <= 1920 && width % 4 == 0 && height % 2 == 0 &&
            qint64(width) * height <= 2073600)
            size = QSize(width, height);
        return size;
    }
    void request(QSize program, const QJsonObject &streamControl)
    {
        requested_ = resolve(program, streamControl);
    }
    QSize requested() const
    {
        return requested_;
    }
    QSize effective() const
    {
        return active_.isValid() ? active_ : requested_;
    }
    QSize freeze()
    {
        if (!active_.isValid())
            active_ = requested_;
        return active_;
    }
    void release()
    {
        active_ = {};
    }
    bool pendingChange() const
    {
        return active_.isValid() && active_ != requested_;
    }

private:
    QSize requested_{1280, 720};
    QSize active_;
};
} // namespace livehime
