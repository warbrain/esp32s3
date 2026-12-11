#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace hmi::util::utf8
{
struct Codepoint
{
    std::size_t begin = 0;
    std::size_t end = 0;
    std::uint32_t value = 0;
};

inline bool decode(std::string_view text, std::vector<Codepoint> &out)
{
    for (std::size_t cursor = 0; cursor < text.size();)
    {
        const auto begin = cursor;
        const auto lead = static_cast<unsigned char>(text[cursor++]);
        std::uint32_t value = lead;
        std::size_t continuation = 0;
        if (lead < 0x80U) {}
        else if (lead >= 0xc2U && lead <= 0xdfU) { value &= 0x1fU; continuation = 1; }
        else if (lead >= 0xe0U && lead <= 0xefU) { value &= 0x0fU; continuation = 2; }
        else if (lead >= 0xf0U && lead <= 0xf4U) { value &= 0x07U; continuation = 3; }
        else return false;
        if (continuation > text.size() - cursor) return false;
        for (std::size_t index = 0; index < continuation; ++index)
        {
            const auto next = static_cast<unsigned char>(text[cursor++]);
            if ((next & 0xc0U) != 0x80U) return false;
            value = (value << 6) | (next & 0x3fU);
        }
        if ((continuation == 1 && value < 0x80U) || (continuation == 2 && value < 0x800U) ||
            (continuation == 3 && value < 0x10000U) || value > 0x10ffffU ||
            (value >= 0xd800U && value <= 0xdfffU) || value == 0) return false;
        out.push_back({begin, cursor, value});
    }
    return true;
}
}
