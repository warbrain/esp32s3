#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace quic_probe {

class Transport {
public:
    using Receive = std::function<void(std::span<const std::uint8_t>)>;
    using Allow = std::function<bool()>;

    struct Handshake {
        std::uint32_t wire_version = 0; // RFC wire version number in host byte order.
        // MsQuic's TLS version and IANA suite/group identifiers. Zero means unavailable.
        std::uint32_t tls_version = 0;
        std::uint32_t cipher_suite = 0;
        std::uint32_t tls_group = 0;
        std::string_view alpn; // Valid only during the callback.
        std::uint64_t elapsed_ms = 0; // From listener accept or client start.
        bool resumed = false;
        std::uint64_t connection_id = 0; // Process-local, scoped to this Transport.
    };

    struct Shutdown {
        enum class Source { transport, peer };

        Source source;
        std::uint32_t status; // Native MsQuic status for Source::transport.
        std::uint64_t error_code; // Wire error, or application error for Source::peer.
        std::uint64_t connection_id;
        std::uint64_t elapsed_ms;
    };

    struct Handlers {
        std::function<void()> connected;
        Receive stream;
        Receive datagram;
        std::function<void()> disconnected;
        std::function<void(std::uint32_t)> transport_error;
        Receive unidirectional;
        std::function<void(bool)> unidirectional_finished;
        std::function<void(const Handshake &)> handshake_completed;
        std::function<void(const Shutdown &)> shutdown_started;
    };

    // Final send outcomes across connections and the latest peer path RTT.
    // An acknowledgement does not confirm playback at the receiver.
    struct DatagramStatistics {
        std::uint64_t acknowledged = 0;
        std::uint64_t lost = 0;
        std::uint64_t canceled = 0;
        std::uint32_t smoothed_rtt_us = 0; // Current peer path; zero until measured.
    };

    Transport();
    ~Transport();

    // Certificate arguments are Windows PCCERT_CONTEXT values. The client pins
    // the supplied test leaf and the server credential must hold a private key.
    bool start(const char *bind_host, std::uint16_t port, const void *cert_context,
               Handlers handlers, std::string &error, std::string_view protocol = "s3voice/1");
    bool connect(const char *remote_host, std::uint16_t port, const char *server_name,
                 const void *trusted_cert, Handlers handlers, std::string &error,
                 std::string_view protocol = "s3voice/1");
    std::uint16_t local_port() const;

    bool send_control(std::span<const std::uint8_t> bytes, const Allow &allow = {});
    bool send_datagram(std::span<const std::uint8_t> bytes, const Allow &allow = {});
    DatagramStatistics datagram_statistics() const noexcept;
    void disconnect(const Allow &allow = {});

    // Call from the owner thread, outside a transport callback. This waits for
    // outstanding callbacks before releasing the transport.
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace quic_probe
