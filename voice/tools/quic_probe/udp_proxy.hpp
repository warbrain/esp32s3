#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace quic_probe
{

class UdpProxy
{
public:
    enum class Direction { ClientToServer, ServerToClient };

    struct Impairment
    {
        unsigned packets;
        std::optional<std::chrono::milliseconds> delay; // An empty delay drops the packets.
        std::size_t minimum_size = 0;
    };

    UdpProxy();
    ~UdpProxy();

    UdpProxy(const UdpProxy &) = delete;
    UdpProxy &operator=(const UdpProxy &) = delete;

    bool start(std::uint16_t forwarding_port, std::string &error);
    std::uint16_t local_port() const;
    bool impair_next(Direction direction, Impairment impairment);
    // Returns the last matching UDP packet size once the rule is exhausted.
    std::optional<std::size_t> wait_for_impairment(Direction direction, std::chrono::milliseconds timeout);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace quic_probe
