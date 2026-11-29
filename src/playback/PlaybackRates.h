#pragma once

#include <QtGlobal>

#include <array>
#include <cmath>

namespace asmr::PlaybackRates {

inline constexpr std::array<qreal, 8> values{0.5, 0.75, 0.9, 1.0, 1.1, 1.25, 1.5, 2.0};

inline qreal normalized(qreal rate)
{
    // Multimedia backends can report a preset rounded to single precision.
    for (const qreal preset : values) {
        if (std::abs(rate - preset) < 0.000001)
            return preset;
    }
    return 1.0;
}

} // namespace asmr::PlaybackRates
