#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hmi::engine
{
class Client;

// Keep each speaker on the same track by running one bounded attention window.
inline constexpr std::size_t kTargetSpeakerMaximumFrames = 8 * 16000;

// One offline separator, owned by the ASR worker and opened on demand.
class TargetSpeakerSeparator
{
public:
    TargetSpeakerSeparator();
    ~TargetSpeakerSeparator();
    TargetSpeakerSeparator(const TargetSpeakerSeparator &) = delete;
    TargetSpeakerSeparator &operator=(const TargetSpeakerSeparator &) = delete;

    bool open(Client &client, const std::filesystem::path &model, const std::string &backend,
              int threads, std::string *error);
    bool ready() const noexcept;
    std::string_view backend() const noexcept;
    bool separate(std::span<const float> pcm16k, std::array<std::vector<float>, 2> &tracks16k, std::string *error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
