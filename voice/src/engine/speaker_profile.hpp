#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace hmi::engine
{
struct SpeakerProfile
{
    std::string model_id;
    std::vector<float> embedding;
};

enum class SpeakerProfileStatus { Missing, Loaded, Error };

std::filesystem::path default_speaker_profile_path(std::string *error = nullptr);
std::filesystem::path default_whisper_speaker_profile_path(std::string *error = nullptr);
SpeakerProfileStatus load_speaker_profile(const std::filesystem::path &path, SpeakerProfile &profile,
                                          std::string *error = nullptr);
bool save_speaker_profile(const std::filesystem::path &path, const SpeakerProfile &profile,
                          std::string *error = nullptr, bool replace_existing = false);
bool remove_speaker_profile(const std::filesystem::path &path, std::string *error = nullptr);
}
