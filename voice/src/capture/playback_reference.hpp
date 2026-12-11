#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace hmi::capture
{
class PlaybackReference
{
public:
    PlaybackReference();
    ~PlaybackReference();
    PlaybackReference(const PlaybackReference &) = delete;
    PlaybackReference &operator=(const PlaybackReference &) = delete;

    bool start(std::string *error = nullptr);
    void stop() noexcept;

    // Copies 16 kHz mono samples on the host QPC timeline. The optional side
    // channel has the same length and preserves stereo activity lost in the mix.
    // Returns false if any part of the requested interval is unavailable.
    bool read(std::int64_t begin_100ns, std::span<float> output, std::span<float> stereo_side = {}) const;
    static std::int64_t now_100ns() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
