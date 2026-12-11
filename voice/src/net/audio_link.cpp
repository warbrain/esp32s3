#include "net/audio_link.hpp"
#include "net/quic_voice_link.hpp"

#include <winsock2.h>

#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace hmi::net
{
namespace
{
constexpr std::size_t kMaximumOutboundFrameBytes = 1600;
constexpr DWORD kIdleReceiveMs = 200;
constexpr DWORD kTimerReceiveMs = 10;

bool winsock_ready()
{
    static const bool ready = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ready;
}
} // namespace

struct AudioLink::Impl
{
    AudioLinkConfig config;
    SOCKET socket = INVALID_SOCKET;
    sockaddr_in target{};
    std::atomic<bool> running{false};
    std::thread worker;
    FrameSink sink;
    std::mutex send_mutex;
    std::uint16_t sequence = 0;
    std::unique_ptr<QuicVoiceLink> quic;

    static void deliver_to(const FrameSink &sink, const std::uint8_t *packet, std::size_t received)
    {
        const auto frame_size = voice_frame_size(packet, received);
        if (frame_size == 0 || frame_size > received || !sink) return;
        const FrameHeader header{static_cast<FrameType>(voice_frame_type(packet)), voice_frame_flags(packet),
                                 voice_frame_sequence(packet), voice_frame_timestamp_ms(packet)};
        sink(header, packet + VOICE_FRAME_HEADER_BYTES, frame_size - VOICE_FRAME_HEADER_BYTES);
    }
};

AudioLink::AudioLink() : impl_(std::make_unique<Impl>()) {}

AudioLink::~AudioLink()
{
    close();
}

bool AudioLink::open(const AudioLinkConfig &config, std::string *error)
{
    if (config.quic)
    {
        std::lock_guard lock(impl_->send_mutex);
        impl_->config = config;
        impl_->quic = std::make_unique<QuicVoiceLink>();
        return true;
    }
    if (config.host != kBleRelayHost || config.port < 1 || config.port > 65535)
    {
        if (error) *error = "The BLE relay endpoint must be 127.0.0.1 with a port from 1 to 65535";
        return false;
    }
    if (!winsock_ready())
    {
        if (error) *error = "WSAStartup failed";
        return false;
    }
    if (impl_->socket != INVALID_SOCKET)
    {
        return true;
    }

    impl_->config = config;
    impl_->socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl_->socket == INVALID_SOCKET)
    {
        if (error) *error = "socket() failed";
        return false;
    }

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    local.sin_port = 0;
    if (bind(impl_->socket, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0)
    {
        if (error) *error = "bind() failed";
        closesocket(impl_->socket);
        impl_->socket = INVALID_SOCKET;
        return false;
    }

    int buffer_bytes = 1 << 20;
    setsockopt(impl_->socket, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<const char *>(&buffer_bytes), sizeof(buffer_bytes));

    // Wake up regularly so the keepalive can run even when the relay is silent.
    DWORD timeout_ms = kIdleReceiveMs;
    setsockopt(impl_->socket, SOL_SOCKET, SO_RCVTIMEO,
               reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms));

    impl_->target = {};
    impl_->target.sin_family = AF_INET;
    impl_->target.sin_port = htons(static_cast<unsigned short>(config.port));
    impl_->target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return true;
}

bool AudioLink::start(FrameSink sink, std::string *error, ReceiveTimer timer, FrameSink archive_sink)
{
    if (impl_->quic)
    {
        if (impl_->running.load()) return true;
        std::string detail;
        const auto &config = impl_->config;
        QuicVoiceLink::ArchiveSink archive;
        if (archive_sink)
            archive = [sink = std::move(archive_sink)](auto frame) {
                Impl::deliver_to(sink, frame.data(), frame.size());
            };
        if (!impl_->quic->start(config, detail, std::move(archive)))
        {
            if (error) *error = std::move(detail);
            return false;
        }
        impl_->sink = std::move(sink);
        impl_->running.store(true);
        impl_->worker = std::thread([this, timer = std::move(timer), request_pcm16_uplink = config.quic_pcm16_uplink] {
            using Clock = std::chrono::steady_clock;
            auto last_ping = Clock::time_point{};
            while (impl_->running.load())
            {
                const auto wait = std::chrono::milliseconds(timer && timer() ? kTimerReceiveMs : 100);
                if (auto frame = impl_->quic->receive(wait))
                {
                    if (frame->empty() && impl_->sink)
                    {
                        constexpr std::uint8_t lost[]{'l','i','n','k','_','l','o','s','t'};
                        impl_->sink({FrameType::Control, 0, 0}, lost, sizeof(lost));
                        last_ping = {};
                    }
                    else Impl::deliver_to(impl_->sink, frame->data(), frame->size());
                }
                const auto now = Clock::now();
                if (now - last_ping >= std::chrono::milliseconds(impl_->config.keepalive_ms) &&
                    send_keepalive(request_pcm16_uplink)) last_ping = now;
            }
        });
        return true;
    }
    if (impl_->socket == INVALID_SOCKET)
    {
        if (error) *error = "audio link is not open";
        return false;
    }
    if (impl_->running.load())
    {
        return true;
    }

    impl_->sink = std::move(sink);
    send_text(FrameType::Control, "backend_hello");
    send_keepalive();
    impl_->running.store(true);
    impl_->worker = std::thread([this, timer = std::move(timer)] {
        using Clock = std::chrono::steady_clock;
        std::vector<std::uint8_t> packet(2048);
        auto last_keepalive = Clock::now();
        DWORD applied_timeout_ms = kIdleReceiveMs;
        while (impl_->running.load())
        {
            const DWORD timeout_ms = timer && timer() ? kTimerReceiveMs : kIdleReceiveMs;
            if (timeout_ms != applied_timeout_ms && setsockopt(impl_->socket, SOL_SOCKET, SO_RCVTIMEO,
                    reinterpret_cast<const char *>(&timeout_ms), sizeof(timeout_ms)) == 0)
                applied_timeout_ms = timeout_ms;
            sockaddr_in from{};
            int from_size = sizeof(from);
            const int received = recvfrom(impl_->socket, reinterpret_cast<char *>(packet.data()),
                                          static_cast<int>(packet.size()), 0,
                                          reinterpret_cast<sockaddr *>(&from), &from_size);
            if (received == SOCKET_ERROR)
            {
                const auto error_code = WSAGetLastError();
                if (error_code != WSAETIMEDOUT && error_code != WSAEWOULDBLOCK)
                    std::this_thread::sleep_for(std::chrono::milliseconds(kTimerReceiveMs));
            }
            const auto now = Clock::now();
            if (now - last_keepalive >= std::chrono::milliseconds(impl_->config.keepalive_ms))
            {
                send_keepalive();
                last_keepalive = now;
            }
            if (received < VOICE_FRAME_HEADER_BYTES || from.sin_family != AF_INET ||
                from.sin_port != impl_->target.sin_port || from.sin_addr.s_addr != impl_->target.sin_addr.s_addr)
            {
                continue;
            }

            Impl::deliver_to(impl_->sink, packet.data(), static_cast<std::size_t>(received));
        }
    });
    return true;
}

void AudioLink::close()
{
    const bool was_running = impl_->running.exchange(false);
    if (impl_->worker.joinable())
    {
        impl_->worker.join();
    }
    if (was_running) send_text(FrameType::Control, "backend_goodbye");
    {
        // Under the send lock so a concurrent send() cannot touch a closed handle.
        std::lock_guard lock(impl_->send_mutex);
        impl_->quic.reset();
        if (impl_->socket != INVALID_SOCKET)
        {
            closesocket(impl_->socket);
            impl_->socket = INVALID_SOCKET;
        }
    }
}

bool AudioLink::running() const noexcept
{
    return impl_->running.load();
}

bool AudioLink::send(FrameType type, const void *payload, std::size_t size)
{
    return send_with_flags(type, 0, payload, size);
}

bool AudioLink::send_keepalive(bool request_pcm16_uplink)
{
    constexpr char ping[] = "ping";
    const auto flags = static_cast<std::uint8_t>(
        VOICE_CAPTURE_ID_FLAG | (request_pcm16_uplink ? VOICE_PING_PCM16_UP_FLAG : 0));
    return send_with_flags(FrameType::Control, flags, ping, sizeof(ping) - 1);
}

bool AudioLink::send_with_flags(FrameType type, std::uint8_t flags, const void *payload, std::size_t size,
                                std::uint64_t playback_session)
{
    if (size > kMaximumOutboundFrameBytes - VOICE_FRAME_HEADER_BYTES || (size != 0 && payload == nullptr))
    {
        return false;
    }

    std::uint8_t packet[kMaximumOutboundFrameBytes];
    std::lock_guard lock(impl_->send_mutex);
    if (impl_->socket == INVALID_SOCKET && !impl_->quic)
    {
        return false;
    }
    const auto timestamp_ms = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    voice_frame_write_header(packet, static_cast<std::uint8_t>(type), flags, impl_->sequence++,
                             static_cast<std::uint16_t>(size), timestamp_ms);
    if (size != 0) std::memcpy(packet + VOICE_FRAME_HEADER_BYTES, payload, size);

    const auto frame_size = VOICE_FRAME_HEADER_BYTES + size;
    if (impl_->quic) return impl_->quic->send({packet, frame_size}, playback_session);
    if (playback_session != 0) return false;
    const int sent = sendto(impl_->socket, reinterpret_cast<const char *>(packet),
                            static_cast<int>(frame_size), 0,
                            reinterpret_cast<const sockaddr *>(&impl_->target),
                            sizeof(impl_->target));
    return sent == static_cast<int>(frame_size);
}

bool AudioLink::send_text(FrameType type, const std::string &text)
{
    return send(type, text.data(), text.size());
}

std::optional<AudioPlaybackTarget> AudioLink::playback_target() const
{
    std::lock_guard lock(impl_->send_mutex);
    if (impl_->quic) return impl_->quic->playback_target();
    if (impl_->socket == INVALID_SOCKET) return std::nullopt;
    return AudioPlaybackTarget{};
}

bool AudioLink::send_playback(AudioPlaybackTarget target, bool full_rate, const void *payload, std::size_t size)
{
    if (full_rate && (!target.supports_48k || target.session == 0)) return false;
    return send_with_flags(FrameType::AudioDown, full_rate ? VOICE_AUDIO_DOWN_48K_FLAG : 0,
                           payload, size, target.session);
}

std::optional<QuicLinkStatistics> AudioLink::quic_statistics() const
{
    std::lock_guard lock(impl_->send_mutex);
    if (!impl_->quic) return std::nullopt;
    return impl_->quic->statistics();
}
}
