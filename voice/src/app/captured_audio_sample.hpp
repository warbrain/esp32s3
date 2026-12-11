#pragma once

#include <windows.h>

#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <system_error>

namespace hmi::app::detail
{
inline bool write_sample_wave(const std::filesystem::path &path, std::span<const float> samples,
                              std::uint16_t channels, std::uint32_t sample_rate)
{
    static_assert(std::endian::native == std::endian::little && sizeof(float) == 4 &&
                  std::numeric_limits<float>::is_iec559);
    constexpr std::uint32_t wave_header_without_riff = 48;
    if (samples.empty() || channels == 0 || samples.size() % channels != 0 ||
        samples.size_bytes() > std::numeric_limits<std::uint32_t>::max() - wave_header_without_riff)
        return false;
    auto temporary = path;
    temporary += L".tmp";
    std::ofstream out(temporary, std::ios::binary | std::ios::noreplace);
    if (!out) return false;
    const auto write_u16 = [&](std::uint16_t value) {
        out.write(reinterpret_cast<const char *>(&value), sizeof(value));
    };
    const auto write_u32 = [&](std::uint32_t value) {
        out.write(reinterpret_cast<const char *>(&value), sizeof(value));
    };
    const auto block_bytes = static_cast<std::uint16_t>(channels * sizeof(float));
    const auto data_bytes = static_cast<std::uint32_t>(samples.size_bytes());
    out.write("RIFF", 4);
    write_u32(wave_header_without_riff + data_bytes);
    out.write("WAVEfmt ", 8);
    write_u32(16);
    write_u16(3); // WAVE_FORMAT_IEEE_FLOAT
    write_u16(channels);
    write_u32(sample_rate);
    write_u32(sample_rate * block_bytes);
    write_u16(block_bytes);
    write_u16(32);
    out.write("fact", 4);
    write_u32(4);
    write_u32(static_cast<std::uint32_t>(samples.size() / channels));
    out.write("data", 4);
    write_u32(data_bytes);
    out.write(reinterpret_cast<const char *>(samples.data()), static_cast<std::streamsize>(data_bytes));
    out.close();
    // The files are siblings, so publishing is a rename that leaves any existing sample intact.
    if (out.good() && MoveFileExW(temporary.c_str(), path.c_str(), 0)) return true;
    std::error_code cleanup_error;
    std::filesystem::remove(temporary, cleanup_error);
    return false;
}
}
