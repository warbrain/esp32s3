#pragma once

#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace hmi::engine
{
inline constexpr int kSpeakerSampleRate = 16000;
inline constexpr std::size_t kSpeakerEmbeddingDimensions = 192;
inline constexpr std::size_t kSpeakerMinimumFrames = 12800;
inline constexpr std::size_t kSpeakerMaximumFrames = 30 * kSpeakerSampleRate;

// One CPU extractor, owned by the audio worker. Calls must be serialized.
class SpeakerEmbedding
{
public:
    SpeakerEmbedding();
    ~SpeakerEmbedding();
    SpeakerEmbedding(const SpeakerEmbedding &) = delete;
    SpeakerEmbedding &operator=(const SpeakerEmbedding &) = delete;

    bool open(const std::filesystem::path &runtime_dll, const std::filesystem::path &model,
              std::string *error);
    bool ready() const noexcept;
    std::string_view model_id() const noexcept;
    bool run(std::span<const float> mono16k, std::vector<float> &normalized, std::string *error);
    void close() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
