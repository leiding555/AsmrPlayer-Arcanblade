#include "artwork/EmbeddedCoverReader.h"

#include <QByteArrayView>
#include <QDataStream>
#include <QFile>
#include <QList>
#include <QtEndian>

namespace asmr {
namespace {

constexpr qint64 Id3HeaderBytes = 10;
constexpr qint64 MaximumTagBytes = 32 * 1024 * 1024;
constexpr qsizetype MaximumPicturesPerType = 32;
constexpr int MaximumMetadataEntries = 4096;
constexpr int MaximumContainerBlocks = 4096;

struct Picture {
    QByteArray bytes; // ID3 data may have needed unsynchronisation decoding.
    qint64 fileOffset = 0;
    qint64 length = 0;

    [[nodiscard]] QByteArray read(QFile &file, qint64 &remainingBytes) const
    {
        if (!bytes.isEmpty()) return bytes;
        if (length > remainingBytes || !file.seek(fileOffset)) return {};
        remainingBytes -= length;
        const auto data = file.read(length);
        return data.size() == length ? data : QByteArray{};
    }
};

struct PictureCandidates {
    qint64 maxImageBytes;
    const std::shared_ptr<std::atomic_bool> &cancelled;
    qint64 remainingTagBytes = MaximumTagBytes;
    int remainingEntries = MaximumMetadataEntries;
    QList<Picture> front;
    QList<Picture> other;

    [[nodiscard]] bool stopped() const
    {
        return cancelled && cancelled->load(std::memory_order_relaxed);
    }
};

// ID3 packs four 7-bit groups into four bytes to avoid MPEG sync markers.
qint64 synchsafeSize(const char *bytes)
{
    const auto raw = qFromBigEndian<quint32>(bytes);
    if (raw & 0x80808080u) return -1;
    return ((raw & 0x7f000000u) >> 3) | ((raw & 0x007f0000u) >> 2)
        | ((raw & 0x00007f00u) >> 1) | (raw & 0x7fu);
}

void undoUnsynchronisation(QByteArray &bytes)
{
    auto *data = bytes.data();
    qsizetype write = 0;
    for (qsizetype read = 0; read < bytes.size(); ++read) {
        const char current = data[read];
        data[write++] = current;
        if (static_cast<quint8>(current) == 0xff
            && read + 1 < bytes.size() && data[read + 1] == '\0')
            ++read;
    }
    bytes.truncate(write);
}

// The APIC description is terminated in its own encoding. Start at its
// first byte when looking for a UTF-16 terminator to keep code units aligned.
qsizetype imageOffset(QByteArrayView frame, qsizetype description)
{
    const auto encoding = static_cast<quint8>(frame[0]);
    if (encoding == 0 || encoding == 3) {
        const auto terminator = frame.sliced(description).indexOf('\0');
        return terminator < 0 ? -1 : description + terminator + 1;
    }
    if (encoding == 1 || encoding == 2) {
        for (auto i = description; i + 1 < frame.size(); i += 2) {
            if (frame[i] == '\0' && frame[i + 1] == '\0') return i + 2;
        }
    }
    return -1;
}

void collectPicture(QByteArrayView frame, PictureCandidates &pictures)
{
    if (frame.size() < 5) return;
    const auto mimeLength = frame.sliced(1).indexOf('\0');
    if (mimeLength < 0 || mimeLength >= frame.size() - 2
        || frame.sliced(1, mimeLength) == "-->")
        return;
    const auto type = mimeLength + 2;
    const auto offset = imageOffset(frame, type + 1);
    if (offset < 0 || offset == frame.size() || frame.size() - offset > pictures.maxImageBytes)
        return;
    auto &target = frame[type] == 3 ? pictures.front : pictures.other;
    if (target.size() < MaximumPicturesPerType)
        target.append(Picture{frame.sliced(offset).toByteArray()});
}

void readId3Pictures(QFile &file, qint64 start, qint64 end, PictureCandidates &pictures)
{
    if (pictures.stopped() || end - start < Id3HeaderBytes || !file.seek(start)) return;
    const auto header = file.read(Id3HeaderBytes);
    if (header.size() != Id3HeaderBytes || !header.startsWith("ID3")) return;
    const auto version = static_cast<quint8>(header[3]);
    const auto flags = static_cast<quint8>(header[5]);
    if ((version != 3 && version != 4) || static_cast<quint8>(header[4]) == 0xff
        || (flags & (version == 3 ? 0x1f : 0x0f)))
        return;

    const qint64 bodySize = synchsafeSize(header.constData() + 6);
    const qint64 footerSize = version == 4 && (flags & 0x10) ? Id3HeaderBytes : 0;
    if (bodySize <= 0 || bodySize > pictures.remainingTagBytes
        || bodySize > end - start - Id3HeaderBytes - footerSize)
        return;
    pictures.remainingTagBytes -= bodySize;
    auto body = file.read(bodySize);
    if (body.size() != bodySize || pictures.stopped()) return;
    // v2.3 applies unsynchronisation to the entire body, including headers.
    // v2.4 lengths address the encoded frames and decoding happens per frame.
    if (version == 3 && (flags & 0x80)) undoUnsynchronisation(body);

    qsizetype offset = 0;
    if (flags & 0x40) {
        if (body.size() < 4) return;
        const qint64 extended = version == 3
            ? qint64(qFromBigEndian<quint32>(body.constData())) + 4
            : synchsafeSize(body.constData());
        if (extended < (version == 3 ? 10 : 6) || extended > body.size()) return;
        offset = extended;
    }

    const QByteArrayView data(body);
    while (data.size() - offset >= Id3HeaderBytes
           && pictures.remainingEntries > 0 && !pictures.stopped()) {
        const auto frameHeader = data.sliced(offset, Id3HeaderBytes);
        if (frameHeader[0] == '\0') break; // Padding.
        --pictures.remainingEntries;
        offset += Id3HeaderBytes;
        const qint64 length = version == 3
            ? qint64(qFromBigEndian<quint32>(frameHeader.data() + 4))
            : synchsafeSize(frameHeader.data() + 4);
        if (length <= 0 || length > data.size() - offset) break;

        auto frame = data.sliced(offset, length);
        offset += length;
        if (frameHeader.first(4) != "APIC") continue;

        const auto formatFlags = static_cast<quint8>(frameHeader[9]);
        // Skip compressed, encrypted and unknown frame formats.
        if (formatFlags & ~(version == 3 ? 0x20 : 0x43)) continue;
        QByteArray restored;
        if (version == 4 && ((flags & 0x80) || (formatFlags & 0x02))) {
            restored = frame.toByteArray();
            undoUnsynchronisation(restored);
            frame = restored;
        }
        const qsizetype groupBytes = (formatFlags & (version == 3 ? 0x20 : 0x40)) ? 1 : 0;
        const qsizetype lengthBytes = version == 4 && (formatFlags & 0x01) ? 4 : 0;
        if (frame.size() <= groupBytes + lengthBytes) continue;
        if (lengthBytes
            && synchsafeSize(frame.data() + groupBytes) != frame.size() - groupBytes - lengthBytes)
            continue;
        collectPicture(frame.sliced(groupBytes + lengthBytes), pictures);
    }
}

void readWavePictures(QFile &file, PictureCandidates &pictures)
{
    if (!file.seek(0)) return;
    const auto header = file.read(12);
    if (header.size() != 12 || !header.startsWith("RIFF")
        || QByteArrayView(header).sliced(8, 4) != "WAVE")
        return;
    const qint64 end = qint64(qFromLittleEndian<quint32>(header.constData() + 4)) + 8;
    if (end > file.size()) return;

    qint64 offset = 12;
    for (int chunk = 0; chunk < MaximumContainerBlocks && end - offset >= 8
         && pictures.remainingTagBytes > 0 && pictures.remainingEntries > 0 && !pictures.stopped(); ++chunk) {
        if (!file.seek(offset)) return;
        const auto chunkHeader = file.read(8);
        if (chunkHeader.size() != 8) return;
        const qint64 length = qFromLittleEndian<quint32>(chunkHeader.constData() + 4);
        const qint64 payload = offset + 8;
        if (length > end - payload) return;
        if (chunkHeader.startsWith("ID3 ") || chunkHeader.startsWith("id3 "))
            readId3Pictures(file, payload, payload + length, pictures);
        // RIFF chunks are word-aligned. Seek past data without reading audio.
        offset = payload + length + (length & 1);
    }
}

void collectFlacPicture(QFile &file, qint64 end, PictureCandidates &pictures)
{
    // Eight big-endian 32-bit fields, plus the MIME string, description and data.
    if (end - file.pos() < 32) return;
    QDataStream fields(&file);
    quint32 type, mimeLength, descriptionLength, imageLength;
    fields >> type >> mimeLength;
    auto &target = type == 3 ? pictures.front : pictures.other;
    if (target.size() >= MaximumPicturesPerType || mimeLength > end - file.pos() - 24
        || (mimeLength == 3 && file.peek(3) == "-->") || !file.seek(file.pos() + mimeLength))
        return;
    fields >> descriptionLength;
    // Skip the description and the four declared image properties. The image
    // decoder validates the real dimensions against the existing pixel limit.
    if (descriptionLength > end - file.pos() - 20 || !file.seek(file.pos() + descriptionLength + 16))
        return;
    fields >> imageLength;
    if (fields.status() != QDataStream::Ok || imageLength == 0 || imageLength != end - file.pos()
        || imageLength > pictures.maxImageBytes)
        return;
    // Defer reading image bytes so a large back cover cannot consume the
    // tag budget before a front cover later in the same file is considered.
    target.append(Picture{{}, file.pos(), imageLength});
}

void readFlacPictures(QFile &file, PictureCandidates &pictures)
{
    if (!file.seek(0) || file.read(4) != "fLaC") return;
    const qint64 fileSize = file.size();
    for (int block = 0; block < MaximumContainerBlocks && !pictures.stopped(); ++block) {
        const auto header = file.read(4);
        if (header.size() != 4) return;
        const auto flags = static_cast<quint8>(header[0]);
        const auto type = flags & 0x7f;
        const qint64 length = qFromBigEndian<quint32>(header.constData()) & 0x00ffffffu;
        if (length > fileSize - file.pos() || type == 127) return;
        if (block == 0 && (type != 0 || length != 34)) return; // Mandatory STREAMINFO.
        const qint64 end = file.pos() + length;
        if (type == 6) collectFlacPicture(file, end, pictures);
        if ((flags & 0x80) || !file.seek(end)) return; // Audio follows the last metadata block.
    }
}

void collectM4aPicture(QFile &file, qint64 start, qint64 end, PictureCandidates &pictures)
{
    // The iTunes data box starts with a type and locale. covr has no front/back
    // designation. Try actual PNG/JPEG payloads in the order they appear.
    const qint64 length = end - start - 8;
    if (length <= 0 || length > pictures.maxImageBytes || !file.seek(start + 8)) return;
    const auto signature = file.peek(qMin<qint64>(8, length));
    if (signature.startsWith("\x89PNG\r\n\x1a\n") || signature.startsWith("\xff\xd8\xff"))
        pictures.other.append(Picture{{}, start + 8, length});
}

void readM4aBoxes(QFile &file, qint64 start, qint64 end, QByteArrayView parent,
                  PictureCandidates &pictures)
{
    while (end - start >= 8 && pictures.remainingEntries > 0
           && pictures.other.size() < MaximumPicturesPerType && !pictures.stopped()) {
        --pictures.remainingEntries;
        if (!file.seek(start)) return;
        const auto header = file.read(8);
        if (header.size() != 8) return;
        const auto type = QByteArrayView(header).last(4);
        quint64 size = qFromBigEndian<quint32>(header.constData());
        if (size == 1) {
            if (end - start < 16) return;
            const auto extended = file.read(8);
            if (extended.size() != 8) return;
            size = qFromBigEndian<quint64>(extended.constData());
        } else if (size == 0) {
            size = static_cast<quint64>(end - start);
        }
        const qint64 payload = file.pos();
        if (size < static_cast<quint64>(payload - start) || size > static_cast<quint64>(end - start))
            return;
        const qint64 boxEnd = start + static_cast<qint64>(size);

        // Descend only along the iTunes metadata path. Seek past mdat and trak
        // regardless of their size, including when moov follows the audio.
        if ((parent.isEmpty() && type == "moov") || (parent == "moov" && type == "udta")
            || (parent == "meta" && type == "ilst") || (parent == "ilst" && type == "covr")) {
            readM4aBoxes(file, payload, boxEnd, type, pictures);
        } else if ((parent == "udta" || parent == "moov") && type == "meta" && boxEnd - payload >= 4) {
            readM4aBoxes(file, payload + 4, boxEnd, type, pictures); // meta FullBox version/flags
        } else if (parent == "covr" && type == "data") {
            collectM4aPicture(file, payload, boxEnd, pictures);
        }
        start = boxEnd;
    }
}

} // namespace

EmbeddedCoverFormat embeddedCoverFormat(QStringView extension)
{
    if (extension.compare(u"mp3", Qt::CaseInsensitive) == 0) return EmbeddedCoverFormat::Mp3;
    if (extension.compare(u"wav", Qt::CaseInsensitive) == 0) return EmbeddedCoverFormat::Wave;
    if (extension.compare(u"flac", Qt::CaseInsensitive) == 0) return EmbeddedCoverFormat::Flac;
    if (extension.compare(u"m4a", Qt::CaseInsensitive) == 0
        || extension.compare(u"mp4", Qt::CaseInsensitive) == 0)
        return EmbeddedCoverFormat::M4a;
    return EmbeddedCoverFormat::Unsupported;
}

bool visitEmbeddedCoverImages(
    QFile &file, EmbeddedCoverFormat format, qint64 maxImageBytes,
    const std::shared_ptr<std::atomic_bool> &cancelled,
    const std::function<bool(const QByteArray &)> &visitor)
{
    PictureCandidates pictures{maxImageBytes, cancelled};
    if (pictures.stopped() || maxImageBytes <= 0 || !file.isReadable() || file.isSequential() || !visitor)
        return false;
    switch (format) {
    case EmbeddedCoverFormat::Mp3: readId3Pictures(file, 0, file.size(), pictures); break;
    case EmbeddedCoverFormat::Wave: readWavePictures(file, pictures); break;
    case EmbeddedCoverFormat::Flac: readFlacPictures(file, pictures); break;
    case EmbeddedCoverFormat::M4a: readM4aBoxes(file, 0, file.size(), {}, pictures); break;
    case EmbeddedCoverFormat::Unsupported: return false;
    }
    for (const auto *list : {&pictures.front, &pictures.other}) {
        for (const auto &image : *list) {
            if (pictures.stopped()) return false;
            const auto bytes = image.read(file, pictures.remainingTagBytes);
            if (!bytes.isEmpty() && !pictures.stopped() && visitor(bytes)) return true;
        }
    }
    return false;
}

} // namespace asmr
