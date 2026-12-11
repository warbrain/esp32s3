#pragma once

#include <algorithm>
#include <cstddef>
#include <string_view>

namespace hmi::engine::detail
{
inline bool has_excessive_asr_repetition(std::string_view text) noexcept
{
    constexpr std::size_t minimum_copies = 8;
    constexpr std::size_t minimum_matching_codepoints = 64;
    constexpr std::size_t maximum_period_bytes = 128;
    if (text.size() <= minimum_matching_codepoints) return false;

    // An exact repeat in UTF-8 repeats its bytes. Count only codepoint starts
    // so a multibyte token must repeat as extensively as an ASCII token.
    const auto maximum_period = std::min(text.size() / minimum_copies, maximum_period_bytes);
    for (std::size_t period = 1; period <= maximum_period; ++period)
    {
        const auto minimum_matching_bytes = period * (minimum_copies - 1);
        std::size_t matching_bytes = 0;
        std::size_t matching_codepoints = 0;
        for (std::size_t at = period; at < text.size(); ++at)
        {
            if (text[at] != text[at - period])
            {
                matching_bytes = matching_codepoints = 0;
                continue;
            }
            ++matching_bytes;
            if ((static_cast<unsigned char>(text[at]) & 0xc0U) != 0x80U) ++matching_codepoints;
            if (matching_bytes >= minimum_matching_bytes &&
                matching_codepoints >= minimum_matching_codepoints) return true;
        }
    }
    return false;
}
}
