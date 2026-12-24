#pragma once

#include <QByteArray>
#include <QStringView>

#include <atomic>
#include <functional>
#include <memory>

class QFile;

namespace asmr {

enum class EmbeddedCoverFormat { Unsupported, Mp3, Wave, Flac, M4a };

[[nodiscard]] EmbeddedCoverFormat embeddedCoverFormat(QStringView extension);

// Read FLAC PICTURE, MP3/WAVE ID3 APIC, or M4A/MP4 covr images.
// Try front covers first when marked, keeping file order within each group.
[[nodiscard]] bool visitEmbeddedCoverImages(
    QFile &file, EmbeddedCoverFormat format, qint64 maxImageBytes,
    const std::shared_ptr<std::atomic_bool> &cancelled,
    const std::function<bool(const QByteArray &)> &visitor);

} // namespace asmr
