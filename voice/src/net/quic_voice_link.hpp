#pragma once

#include "net/audio_link.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace hmi::net
{
class QuicVoiceLink
{
public:
    // Receives ordered wire frames from a complete validated archive after FIN.
    using ArchiveSink = std::function<void(std::span<const std::uint8_t>)>;

    QuicVoiceLink();
    ~QuicVoiceLink();
    bool start(const AudioLinkConfig &config, std::string &error, ArchiveSink archive_sink = {});
    void stop();
    bool send(std::span<const std::uint8_t> frame, std::uint64_t playback_session = 0);
    std::optional<AudioPlaybackTarget> playback_target() const;
    QuicLinkStatistics statistics() const;
    // An empty frame tells the dispatcher that the board disconnected.
    std::optional<std::vector<std::uint8_t>> receive(std::chrono::milliseconds timeout);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
