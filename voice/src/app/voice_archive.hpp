#pragma once

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <span>
#include <string>
#include <string_view>

namespace hmi::app
{
inline constexpr auto voice_archive_relative_path = L"history/voice.jsonl";

struct VoiceArchiveTurn
{
    enum class Kind { Transcript, Assistant };

    Kind kind;
    std::uint64_t request_id;
    std::string_view text;
    std::string_view application{};
    std::string_view delivery{};
    std::string_view question{};
    std::span<const std::string> choices{};
};

bool append_voice_archive(const std::filesystem::path &base_directory, std::string_view run_id,
                          const VoiceArchiveTurn &turn, std::string *error = nullptr);
bool write_voice_archive(std::ostream &output, const std::filesystem::path &base_directory,
                         std::string *error = nullptr);
}
