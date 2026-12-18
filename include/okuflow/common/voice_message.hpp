#pragma once
#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QtEndian>

namespace okuflow::voice {
// Assistant drafts are bounded, in-memory mono PCM. No filenames or arbitrary
// media containers are accepted by either provider.
inline constexpr int Seconds = 90;
inline constexpr int Header = 44;
inline constexpr int MaxBytes = Header + Seconds * 48000 * 2;

inline QByteArray WaveHeader(qsizetype size, int rate)
{
    if ((rate != 16000 && rate != 48000 && rate != 44100) ||
        size <= 0 || size % 2 || size > Seconds * rate * 2) return {};
    QByteArray data(Header, '\0');
    data.replace(0,4,"RIFF");
    data.replace(8,8,"WAVEfmt ");
    data.replace(36,4,"data");
    const auto put = [&](int offset, quint32 value) { qToLittleEndian(value, data.data()+offset); };
    put(4,36+size);
    put(16,16);
    put(20,0x00010001); // PCM, one channel
    put(24,rate);
    put(28,rate*2);
    put(32,0x00100002); // two-byte alignment, 16 bits
    put(40,size);
    return data;
}

inline QByteArray Wave(const QByteArray& pcm, int rate = 16000)
{
    const auto header=WaveHeader(pcm.size(),rate);
    return header.isEmpty() ? QByteArray() : header + pcm;
}

inline bool Valid(const QByteArray& wav)
{
    if (wav.size() <= Header || wav.size() > MaxBytes) return false;
    const auto rate = qFromLittleEndian<quint32>(wav.constData()+24);
    return wav.first(Header) == WaveHeader(wav.size()-Header,rate);
}

// Use the provider's live declaration and pin that model on the actual turn.
// Never substitute a different provider or fall back to a text-only submission.
inline QString AudioModel(const QJsonArray& models, const QString& requested, bool image)
{
    for (const auto& value : models) {
        const auto row = value.toObject();
        const auto id = row.value("id").toString();
        if (id.isEmpty() || (requested.isEmpty() ? !row.value("isDefault").toBool() :
                id != requested && row.value("model")!=requested)) continue;
        const auto modes = row.value("inputModalities").toArray();
        if (modes.contains("audio") && (!image || modes.contains("image"))) return id;
    }
    return {};
}

inline QJsonObject CodexInput(const QByteArray& wav)
{
    return {{"type","audio"},{"url",QStringLiteral("data:audio/wav;base64,")+QString::fromLatin1(wav.toBase64())}};
}
} // namespace okuflow::voice
