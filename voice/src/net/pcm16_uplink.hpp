#pragma once

#include "voice_frame_wire.h"

#include <algorithm>
#include <cstdint>
#include <span>

namespace hmi::net::detail
{
class Pcm16UplinkFrame
{
public:
    static bool valid_part(std::span<const std::uint8_t> part)
    {
        return part.size() == VOICE_PCM16_UP_PART_INDEX_BYTES + VOICE_PCM16_UP_PART_BYTES &&
               part.front() < VOICE_PCM16_UP_PARTS;
    }

    bool append(std::span<std::uint8_t, VOICE_PCM16_UP_FRAME_BYTES> frame, std::span<const std::uint8_t> part)
    {
        if (!valid_part(part)) return false;
        const auto mask = static_cast<std::uint8_t>(1u << part.front());
        if ((parts_ & mask) != 0) return false;
        std::ranges::copy(part.subspan(VOICE_PCM16_UP_PART_INDEX_BYTES),
                          frame.begin() + part.front() * VOICE_PCM16_UP_PART_BYTES);
        parts_ |= mask;
        return true;
    }

    bool complete() const { return parts_ == (1u << VOICE_PCM16_UP_PARTS) - 1; }

private:
    std::uint8_t parts_ = 0;
};
}
