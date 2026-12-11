#pragma once

#include "voice_frame_wire.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace hmi::net
{
enum class FrameType : std::uint8_t
{
    Hello = VOICE_FRAME_HELLO,
    AudioUp = VOICE_FRAME_AUDIO_UP,
    AudioDown = VOICE_FRAME_AUDIO_DOWN,
    Control = VOICE_FRAME_CONTROL,
    Status = VOICE_FRAME_STATUS,
};

struct FrameHeader
{
    FrameType type;
    std::uint8_t flags;
    std::uint16_t sequence;
    std::uint32_t timestamp_ms = 0;
};

inline constexpr char kBleRelayHost[] = "127.0.0.1";

struct AudioLinkConfig
{
    using QuicDiagnosticSink = std::function<void(bool warning, std::string_view message)>;

    std::string host = kBleRelayHost; // Fixed relay peer for BLE, listener bind address for QUIC.
    int port = 5000;
    int keepalive_ms = 2000;
    bool quic = false;
    std::string quic_mdns_host = "voice";
    std::string quic_server_name;
    std::string quic_certificate;
    std::string quic_device_key;
    bool quic_pcm16_uplink = false;
    bool quic_adaptive_opus_jitter = true;
    int quic_playback_rate_hz = 48000;
    QuicDiagnosticSink quic_diagnostic;
};

struct AudioPlaybackTarget
{
    // A zero session is the fixed BLE relay endpoint.
    std::uint64_t session = 0;
    bool supports_48k = false;
};

// Cumulative datagram counts across peers for the lifetime of this QUIC link.
// Final send outcomes arrive asynchronously.
struct QuicLinkStatistics
{
    std::uint64_t rx_audio_queue_drops = 0;
    std::uint64_t tx_datagrams_acked = 0;
    std::uint64_t tx_datagrams_lost = 0;
    std::uint64_t tx_datagrams_canceled = 0;
    std::uint32_t smoothed_rtt_us = 0; // Current peer path; zero until measured.
};

// The bridge framing is shared by the BLE relay and the QUIC link.
class AudioLink
{
public:
    using FrameSink = std::function<void(FrameHeader header, const std::uint8_t *payload, std::size_t size)>;
    // Called on the receive thread before it waits, to run pending timers.
    // True requests a short wait while a timer is armed.
    using ReceiveTimer = std::function<bool()>;

    AudioLink();
    ~AudioLink();
    AudioLink(const AudioLink &) = delete;
    AudioLink &operator=(const AudioLink &) = delete;

    bool open(const AudioLinkConfig &config, std::string *error);
    void close();
    bool running() const noexcept;

    // Both are thread-safe. QUIC control frames use the reliable control stream.
    bool send(FrameType type, const void *payload, std::size_t size);
    bool send_text(FrameType type, const std::string &text);
    std::optional<AudioPlaybackTarget> playback_target() const;
    bool send_playback(AudioPlaybackTarget target, bool full_rate, const void *payload, std::size_t size);
    std::optional<QuicLinkStatistics> quic_statistics() const;

    // Starts the receive thread; the sink runs on it, so it must not block.
    // The optional archive sink runs separately on the QUIC transport worker.
    bool start(FrameSink sink, std::string *error, ReceiveTimer timer = {}, FrameSink archive_sink = {});

private:
    bool send_keepalive(bool request_pcm16_uplink = false);
    bool send_with_flags(FrameType type, std::uint8_t flags, const void *payload, std::size_t size,
                         std::uint64_t playback_session = 0);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
