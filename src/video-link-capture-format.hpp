#pragma once

#include <QJsonObject>
#include <QSize>
#include "rtc-host/video-spec.hpp"
#include <algorithm>
#include <cmath>

namespace livehime {
// Native scene sizes persist across calls in the same account and room. A
// complete RTC resolution update replaces both orientations together.
class VideoLinkCaptureFormat final {
public:
    static QSize initialSize(QSize program)
    {
        // 8.15 ctor RVA 0x3c65c8..0x3c65e0 primes these scene dimensions.
        return portrait(program) ? QSize(720, 1152) : QSize(1000, 800);
    }
    void request(QSize program, const QJsonObject &streamControl)
    {
        const auto resolution = streamControl.value("pub_sub_control").toObject().value("rtc_resolution").toObject();
        const QSize horizontal(resolution.value("horizontal_width").toInt(), resolution.value("horizontal_height").toInt());
        const QSize vertical(resolution.value("vertical_width").toInt(), resolution.value("vertical_height").toInt());
        // Native UpdateSceneInfo 0x3d271c..0x3d2764 requires all four values.
        if (horizontal.width() > 0 && horizontal.height() > 0 && vertical.width() > 0 && vertical.height() > 0) {
            horizontal_ = horizontal;
            vertical_ = vertical;
        }
        requested_ = portrait(program) ? vertical_ : horizontal_;
    }
    QSize requested() const
    {
        return requested_;
    }
    QSize transportSize() const
    {
        if (rtcspec::validPublishSize(requested_)) return requested_;
        // Crop geometry follows the native dimensions exactly. Only the raw
        // frame envelope is scaled/aligned; capture and RTC aspect-fit inside it.
        const double width = requested_.width(), height = requested_.height();
        const double scale = std::min({1.0, 1920.0 / width, 1920.0 / height,
                                       std::sqrt(double(rtcspec::MaxPixels) / width / height)});
        return QSize(std::max(64, int(width * scale) / 4 * 4),
                     std::max(64, int(height * scale) / 2 * 2));
    }
private:
    static bool portrait(QSize program)
    {
        // Native GetSceneInfo 0x3e3489 uses width > height for horizontal.
        return program.width() > 0 && program.height() > 0 && program.width() <= program.height();
    }
    QSize horizontal_{initialSize({})};
    QSize vertical_{initialSize(QSize(1, 1))};
    QSize requested_{horizontal_};
};
} // namespace livehime
