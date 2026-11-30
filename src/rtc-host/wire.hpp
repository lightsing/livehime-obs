#pragma once
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QtEndian>

namespace livehime::rtcwire {
constexpr quint32 MaxPacket = 32 * 1024 * 1024;
constexpr quint8 Json = 1;
constexpr quint8 Video = 2;
constexpr quint8 Audio = 3;
inline void append32(QByteArray &bytes, quint32 value)
{
    const auto encoded = qToBigEndian(value);
    bytes.append(reinterpret_cast<const char *>(&encoded), 4);
}
inline quint32 read32(const char *bytes) { return qFromBigEndian<quint32>(bytes); }
inline QByteArray packet(quint8 type, const QByteArray &payload)
{
    QByteArray out;
    out.reserve(payload.size() + 5);
    append32(out, static_cast<quint32>(payload.size() + 1));
    out.append(static_cast<char>(type));
    out.append(payload);
    return out;
}
inline QByteArray json(const QJsonObject &object)
{
    return packet(Json, QJsonDocument(object).toJson(QJsonDocument::Compact));
}
}
