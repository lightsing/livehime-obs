#pragma once
#include "wire.hpp"

namespace livehime::rtcwire {
// PCM is always signed little-endian int16, mono, 48000 Hz. UID zero is
// microphone input; helper output must identify the authorized remote peer.
constexpr int AudioRate = 48000;
constexpr int AudioMaxSamples = 960;
inline bool validAudioPcm(const QByteArray &pcm)
{
    return !pcm.isEmpty() && pcm.size() <= AudioMaxSamples * 2 && pcm.size() % 2 == 0;
}
inline QByteArray audioPacket(quint64 uid, const QByteArray &pcm)
{
    if (!validAudioPcm(pcm)) return {};
    QByteArray payload;
    const auto encoded = qToBigEndian(uid);
    payload.append(reinterpret_cast<const char *>(&encoded), 8);
    payload.append(pcm);
    return packet(Audio, payload);
}
inline bool decodeAudio(const QByteArray &payload, quint64 &uid, QByteArray &pcm)
{
    if (payload.size() < 10 || payload.size() > 8 + AudioMaxSamples * 2 || payload.size() % 2) return false;
    const auto decoded = qFromBigEndian<quint64>(payload.constData());
    const auto samples = payload.mid(8);
    if (!validAudioPcm(samples)) return false;
    uid = decoded;
    pcm = samples;
    return true;
}
inline bool decodePeerAudio(const QByteArray &payload, quint64 expectedUid, QByteArray &pcm)
{
    quint64 uid = 0;
    QByteArray samples;
    if (!expectedUid || !decodeAudio(payload, uid, samples) || uid != expectedUid) return false;
    pcm = samples;
    return true;
}
}
