#include "udp_proxy.hpp"

#include <winsock2.h>

#include <array>
#include <condition_variable>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace quic_probe
{
namespace
{

sockaddr_in loopback_address(std::uint16_t port)
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

bool fail(std::string &error, const char *operation, int code)
{
    error = std::string(operation) + " failed (Winsock " + std::to_string(code) + ")";
    return false;
}

} // namespace

struct UdpProxy::Impl
{
    using Clock = std::chrono::steady_clock;

    struct Rule
    {
        Impairment pending{};
        std::optional<std::size_t> last_size;
    };

    struct DelayedPacket
    {
        sockaddr_in destination;
        std::vector<char> data;
    };

    Rule &rule(Direction direction)
    {
        return direction == Direction::ClientToServer ? uplink : downlink;
    }

    void forward(const sockaddr_in &destination, const char *data, int size) const
    {
        sendto(socket, data, size, 0, reinterpret_cast<const sockaddr *>(&destination), sizeof(destination));
    }

    ~Impl()
    {
        if (worker.joinable())
        {
            worker.request_stop();
            worker.join();
        }
        if (socket != INVALID_SOCKET)
        {
            closesocket(socket);
        }
        if (winsock_started)
        {
            WSACleanup();
        }
    }

    void run(std::stop_token stop)
    {
        std::array<char, 65536> buffer{};
        sockaddr_in client{};
        std::multimap<Clock::time_point, DelayedPacket> delayed;
        while (!stop.stop_requested())
        {
            const auto now = Clock::now();
            while (!delayed.empty() && delayed.begin()->first <= now)
            {
                const auto &packet = delayed.begin()->second;
                forward(packet.destination, packet.data.data(), static_cast<int>(packet.data.size()));
                delayed.erase(delayed.begin());
            }
            sockaddr_in source{};
            int source_length = sizeof(source);
            const int size = recvfrom(socket, buffer.data(), static_cast<int>(buffer.size()), 0,
                                      reinterpret_cast<sockaddr *>(&source), &source_length);
            if (size == SOCKET_ERROR)
            {
                const int status = WSAGetLastError();
                if (status == WSAETIMEDOUT || status == WSAECONNRESET)
                {
                    continue;
                }
                break;
            }

            const bool from_server = source.sin_port == server.sin_port;
            if (!from_server)
            {
                if (client.sin_port != 0 && client.sin_port != source.sin_port)
                {
                    continue;
                }
                client = source;
            }
            const auto &destination = from_server ? client : server;
            if (destination.sin_port == 0) continue;

            std::unique_lock lock(mutex);
            auto &current = rule(from_server ? Direction::ServerToClient : Direction::ClientToServer);
            if (current.pending.packets != 0 && static_cast<std::size_t>(size) >= current.pending.minimum_size)
            {
                if (current.pending.delay)
                {
                    if (delayed.size() >= 32) break;
                    delayed.emplace(Clock::now() + *current.pending.delay,
                                    DelayedPacket{destination, {buffer.data(), buffer.data() + size}});
                }
                --current.pending.packets;
                current.last_size = static_cast<std::size_t>(size);
                changed.notify_all();
                continue;
            }
            lock.unlock();
            forward(destination, buffer.data(), size);
        }
        std::lock_guard lock(mutex);
        stopped = true;
        changed.notify_all();
    }

    SOCKET socket = INVALID_SOCKET;
    sockaddr_in server{};
    std::uint16_t port{};
    bool winsock_started{};
    std::mutex mutex;
    std::condition_variable changed;
    Rule uplink;
    Rule downlink;
    bool stopped{};
    std::jthread worker;
};

UdpProxy::UdpProxy() = default;
UdpProxy::~UdpProxy() = default;

bool UdpProxy::start(std::uint16_t forwarding_port, std::string &error)
{
    if (impl_ || forwarding_port == 0)
    {
        error = "UDP proxy needs a nonzero port and can only be started once";
        return false;
    }
    auto next = std::make_unique<Impl>();
    WSADATA winsock{};
    const int startup = WSAStartup(MAKEWORD(2, 2), &winsock);
    if (startup != 0)
    {
        return fail(error, "WSAStartup", startup);
    }
    next->winsock_started = true;
    next->socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (next->socket == INVALID_SOCKET)
    {
        return fail(error, "UDP socket", WSAGetLastError());
    }

    constexpr DWORD receive_timeout_ms = 5;
    if (setsockopt(next->socket, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char *>(&receive_timeout_ms), sizeof(receive_timeout_ms)) != 0)
    {
        return fail(error, "set UDP receive timeout", WSAGetLastError());
    }
    auto local = loopback_address(0);
    auto *address = reinterpret_cast<sockaddr *>(&local);
    int length = sizeof(local);
    if (bind(next->socket, address, length) != 0 || getsockname(next->socket, address, &length) != 0)
    {
        return fail(error, "bind UDP proxy to loopback", WSAGetLastError());
    }
    next->port = ntohs(local.sin_port);
    next->server = loopback_address(forwarding_port);
    try
    {
        next->worker = std::jthread([state = next.get()](std::stop_token stop) { state->run(stop); });
    }
    catch (const std::system_error &exception)
    {
        error = "start UDP proxy thread failed: " + std::string(exception.what());
        return false;
    }
    impl_ = std::move(next);
    return true;
}

std::uint16_t UdpProxy::local_port() const
{
    return impl_ ? impl_->port : 0;
}

bool UdpProxy::impair_next(Direction direction, Impairment impairment)
{
    if (!impl_ || impairment.packets == 0 || impairment.packets > 8 ||
        (impairment.delay && (*impairment.delay <= std::chrono::milliseconds::zero() ||
                             *impairment.delay > std::chrono::seconds(1)))) return false;
    std::lock_guard lock(impl_->mutex);
    auto &current = impl_->rule(direction);
    if (impl_->stopped || current.pending.packets != 0) return false;
    current = {impairment, std::nullopt};
    return true;
}

std::optional<std::size_t> UdpProxy::wait_for_impairment(Direction direction, std::chrono::milliseconds timeout)
{
    if (!impl_) return std::nullopt;
    std::unique_lock lock(impl_->mutex);
    auto &current = impl_->rule(direction);
    if (!impl_->changed.wait_for(lock, timeout, [&] { return current.pending.packets == 0 || impl_->stopped; }) ||
        impl_->stopped)
    {
        return std::nullopt;
    }
    return current.last_size;
}

} // namespace quic_probe
