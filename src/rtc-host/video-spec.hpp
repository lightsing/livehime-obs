#pragma once
#include <QSize>

namespace livehime::rtcspec {
constexpr qint64 MaxPixels = 1920 * 1080;
inline bool validPublishSize(QSize size)
{
    return size.width() >= 64 && size.height() >= 64 && size.width() <= 1920 && size.height() <= 1920 &&
        size.width() % 4 == 0 && size.height() % 2 == 0 && qint64(size.width()) * size.height() <= MaxPixels;
}
inline bool validFrameSize(quint32 width, quint32 height)
{
    return width && height && width <= 1920 && height <= 1920 && quint64(width) * height <= MaxPixels;
}
}
