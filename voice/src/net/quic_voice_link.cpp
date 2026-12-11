#include "net/quic_voice_link.hpp"
#include "net/audio_link.hpp"

#include "certificate.hpp"
#include "msquic_transport.hpp"
#include "voice_quic_live.h"

#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <windns.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <format>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hmi::net
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::size_t max_packets = 96;
constexpr std::string_view auth_prefix = VOICE_QUIC_AUTH_PREFIX;
constexpr auto auth_timeout = 3s;
constexpr std::uint32_t msquic_tls_1_3 = 0x3000;

template <typename... Args>
void report_diagnostic(const AudioLinkConfig::QuicDiagnosticSink &diagnostic, bool warning,
                       std::format_string<Args...> format, Args &&...args) noexcept
{
    if (!diagnostic) return;
    try {
        diagnostic(warning, std::format(format, std::forward<Args>(args)...));
    } catch (...) {
        // Diagnostics must stay independent of connection state.
    }
}

std::int64_t elapsed_ms(Clock::time_point start)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

std::span<const std::uint8_t> take_voice_frame(std::span<const std::uint8_t> &stream)
{
    const auto length = voice_quic_frame_size(stream.data(), stream.size());
    if (length == 0 || length > stream.size()) return {};
    const auto frame = stream.first(length);
    stream = stream.subspan(length);
    return frame;
}

std::string_view archive_control(std::span<const std::uint8_t> frame, std::string_view prefix)
{
    if (frame.empty() || voice_frame_type(frame.data()) != VOICE_FRAME_CONTROL ||
        voice_frame_flags(frame.data()) != 0) return {};
    const auto payload = frame.subspan(VOICE_FRAME_HEADER_BYTES);
    const std::string_view text(reinterpret_cast<const char *>(payload.data()), payload.size());
    return text.starts_with(prefix) ? text.substr(prefix.size()) : std::string_view{};
}

bool read_archive_number(std::string_view field, std::uint32_t &value)
{
    if (field.empty()) return false;
    const auto end = field.data() + field.size();
    const auto [parsed, error] = std::from_chars(field.data(), end, value);
    return error == std::errc{} && parsed == end;
}

bool complete_archive(std::span<const std::uint8_t> bytes)
{
    constexpr auto audio_header_bytes = static_cast<std::size_t>(VOICE_FRAME_HEADER_BYTES) + VOICE_CAPTURE_ID_BYTES;
    constexpr auto audio_format_flags = static_cast<unsigned>(VOICE_CAPTURE_ID_FLAG) | VOICE_AUDIO_UP_PCM16_FLAG;
    const auto begin = archive_control(take_voice_frame(bytes), VOICE_QUIC_ARCHIVE_BEGIN);
    const auto separator = begin.find(':');
    std::uint32_t id = 0;
    std::uint32_t frames = 0;
    if (separator == std::string_view::npos ||
        !read_archive_number(begin.substr(0, separator), id) || id == 0 ||
        !read_archive_number(begin.substr(separator + 1), frames) ||
        frames == 0 || frames > VOICE_QUIC_ARCHIVE_MAX_FRAMES) return false;

    std::uint32_t next_sequence = 0;
    while (!bytes.empty()) {
        const auto frame = take_voice_frame(bytes);
        if (frame.empty()) return false;
        if (voice_frame_type(frame.data()) == VOICE_FRAME_CONTROL) {
            const auto end = archive_control(frame, VOICE_QUIC_ARCHIVE_END);
            std::uint32_t end_id = 0;
            return bytes.empty() && read_archive_number(end, end_id) && end_id == id;
        }
        const auto sequence = voice_frame_sequence(frame.data());
        if (frame.size() <= audio_header_bytes ||
            frame.size() > VOICE_QUIC_LIVE_MAX_DATAGRAM ||
            voice_frame_type(frame.data()) != VOICE_FRAME_AUDIO_UP ||
            (voice_frame_flags(frame.data()) & audio_format_flags) != VOICE_CAPTURE_ID_FLAG ||
            sequence < next_sequence || sequence >= frames ||
            voice_capture_read_id(frame.data() + VOICE_FRAME_HEADER_BYTES) != id) return false;
        next_sequence = static_cast<std::uint32_t>(sequence) + 1;
    }
    return false;
}

struct NetworkAddress
{
    ULONG interface_index = 0;
    IP4_ADDRESS ipv4 = 0;
    bool operator==(const NetworkAddress &) const = default;
};

std::optional<NetworkAddress> select_network_address(IP4_ADDRESS bound_ipv4)
{
    ULONG size = 16 * 1024;
    std::vector<std::uint8_t> storage(size);
    auto *adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(storage.data());
    ULONG status = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, nullptr, adapters, &size);
    if (status == ERROR_BUFFER_OVERFLOW) {
        storage.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(storage.data());
        status = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, nullptr, adapters, &size);
    }
    if (status != NO_ERROR) return std::nullopt;

    long best_score = std::numeric_limits<long>::min();
    std::optional<NetworkAddress> selected;
    for (auto *adapter = adapters; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        const bool has_gateway = adapter->FirstGatewayAddress != nullptr;
        for (auto *unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next) {
            if (!unicast->Address.lpSockaddr || unicast->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto *address = reinterpret_cast<const sockaddr_in *>(unicast->Address.lpSockaddr);
            if (bound_ipv4 != 0 && address->sin_addr.s_addr != bound_ipv4) continue;
            const auto host_order = ntohl(address->sin_addr.s_addr);
            if (host_order == INADDR_ANY || (host_order >> 24) == 127 || (host_order >> 16) == 0xA9FE) continue;
            const long score = (adapter->IfType == IF_TYPE_IEEE80211 ? 100000L : 0L) +
                (has_gateway ? 50000L : 0L) - static_cast<long>(std::min(adapter->Ipv4Metric, 50000UL));
            if (score > best_score) {
                best_score = score;
                selected = NetworkAddress{adapter->IfIndex, address->sin_addr.s_addr};
            }
        }
    }
    return selected;
}

enum class MdnsOutcome { Pending, Registered, NoAddress, ConstructFailed, SubmitFailed, CompletionFailed };

struct MdnsResult
{
    MdnsOutcome outcome = MdnsOutcome::Pending;
    DWORD status = ERROR_SUCCESS;
    bool operator==(const MdnsResult &) const = default;
};

std::string_view mdns_outcome_name(MdnsOutcome outcome) noexcept
{
    switch (outcome) {
        case MdnsOutcome::Registered: return "registered";
        case MdnsOutcome::NoAddress: return "no_address";
        case MdnsOutcome::ConstructFailed: return "construct_failed";
        case MdnsOutcome::SubmitFailed: return "submit_failed";
        case MdnsOutcome::CompletionFailed: return "completion_failed";
        case MdnsOutcome::Pending: return "pending";
    }
    return "unknown";
}

class MdnsAdvertisement : public std::enable_shared_from_this<MdnsAdvertisement>
{
public:
    MdnsAdvertisement(NetworkAddress endpoint, const std::wstring &fqdn, std::uint16_t port)
        : address(endpoint), instance_(nullptr, DnsServiceFreeInstance)
    {
        in_addr ip{};
        ip.s_addr = address.ipv4;
        std::array<wchar_t, INET_ADDRSTRLEN> ip_text{};
        if (!InetNtopW(AF_INET, &ip, ip_text.data(), ip_text.size())) return;

        // Publish the address in DNS-SD for clients that cannot resolve the host alias directly.
        PCWSTR keys[] = {L"ipv4"};
        PCWSTR values[] = {ip_text.data()};
        instance_.reset(DnsServiceConstructInstance(L"Voice._voice._udp.local", fqdn.c_str(),
            &endpoint.ipv4, nullptr, port, 0, 0, 1, keys, values));
    }

    const NetworkAddress address;

    void start()
    {
        if (instance_) {
            state_.store(State::Registering);
            submit(false);
        } else result_.store({MdnsOutcome::ConstructFailed});
    }

    void retire()
    {
        retired_.store(true);
        auto state = State::Registered;
        if (state_.compare_exchange_strong(state, State::Removing)) submit(true);
    }

    bool inactive() const noexcept { return state_.load() == State::Inactive; }
    MdnsResult result() const noexcept { return result_.load(); }

private:
    enum class State { Inactive, Registering, Registered, Removing };
    struct Operation
    {
        std::shared_ptr<MdnsAdvertisement> owner;
        DNS_SERVICE_REGISTER_REQUEST request{};
        bool removing;
    };

    static void WINAPI complete(DWORD status, PVOID context, PDNS_SERVICE_INSTANCE instance)
    {
        const std::unique_ptr<std::shared_ptr<Operation>> pending(static_cast<std::shared_ptr<Operation> *>(context));
        const auto &operation = *pending;
        if (instance) DnsServiceFreeInstance(instance);
        auto &owner = *operation->owner;
        if (!operation->removing) {
            const auto outcome = status == ERROR_SUCCESS ? MdnsOutcome::Registered : MdnsOutcome::CompletionFailed;
            owner.result_.store({outcome, status});
        }
        if (operation->removing || status != ERROR_SUCCESS) {
            owner.state_.store(State::Inactive);
            return;
        }
        owner.state_.store(State::Registered);
        if (owner.retired_.load()) owner.retire();
    }

    void submit(bool removing)
    {
        // The request remains valid through both the API call and its callback.
        const auto operation = std::make_shared<Operation>(Operation{shared_from_this(), {}, removing});
        auto *pending = new std::shared_ptr<Operation>(operation);
        operation->request.Version = DNS_QUERY_REQUEST_VERSION1;
        operation->request.InterfaceIndex = address.interface_index;
        operation->request.pServiceInstance = instance_.get();
        operation->request.pRegisterCompletionCallback = complete;
        operation->request.pQueryContext = pending;
        const DWORD status = removing ? DnsServiceDeRegister(&operation->request, nullptr) :
                                        DnsServiceRegister(&operation->request, nullptr);
        if (status != DNS_REQUEST_PENDING) {
            delete pending;
            if (!removing) result_.store({MdnsOutcome::SubmitFailed, status});
            state_.store(State::Inactive);
        }
    }

    std::unique_ptr<DNS_SERVICE_INSTANCE, decltype(&DnsServiceFreeInstance)> instance_;
    std::atomic<State> state_{State::Inactive};
    std::atomic<bool> retired_{false};
    std::atomic<MdnsResult> result_{};
};

void advertise_mdns(std::stop_token stop, const std::wstring &fqdn, std::uint16_t port, IP4_ADDRESS bound_ipv4,
                    const AudioLinkConfig::QuicDiagnosticSink &diagnostic)
{
    std::shared_ptr<MdnsAdvertisement> advertisement;
    std::optional<std::pair<NetworkAddress, MdnsResult>> last_report;
    const auto report = [&](NetworkAddress address, MdnsResult result) {
        if (result.outcome == MdnsOutcome::Pending) return;
        const auto current = std::pair{address, result};
        if (last_report && *last_report == current) return;
        last_report = current;
        report_diagnostic(diagnostic, result.outcome != MdnsOutcome::Registered,
                          "event=quic_mdns result={} interface_index={} status={}",
                          mdns_outcome_name(result.outcome), address.interface_index, result.status);
    };
    std::condition_variable_any wake;
    std::mutex mutex;
    std::unique_lock lock(mutex);
    while (!stop.stop_requested()) {
        const auto address = select_network_address(bound_ipv4);
        if (advertisement) {
            const bool inactive = advertisement->inactive();
            if (address && *address == advertisement->address) report(*address, advertisement->result());
            if (inactive) advertisement.reset();
        }
        if (!address) report({}, {MdnsOutcome::NoAddress});
        if (advertisement) {
            if (!address || *address != advertisement->address) advertisement->retire();
        } else if (address) {
            advertisement = std::make_shared<MdnsAdvertisement>(*address, fqdn, port);
            advertisement->start();
        }
        wake.wait_for(lock, stop, 1s, [] { return false; });
    }
    if (advertisement) advertisement->retire();
}

std::string device_key(const std::string &configured)
{
    if (!configured.empty()) return configured;
    char *raw = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&raw, &length, "VOICE_QUIC_DEVICE_KEY") != 0) return {};
    const std::unique_ptr<char, decltype(&std::free)> owner(raw, &std::free);
    if (!raw || length != VOICE_QUIC_AUTH_KEY_BYTES + 1) return {};
    std::string key(raw, length - 1);
    if (!std::all_of(key.begin(), key.end(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    })) return {};
    return key;
}
}

struct QuicVoiceLink::Impl
{
    quic_probe::Certificate certificate;
    quic_probe::Transport transport;
    std::mutex inbox_mutex;
    std::condition_variable notified;
    std::deque<std::vector<std::uint8_t>> inbox;
    std::uint64_t rx_audio_queue_drops = 0;
    Clock::time_point authorize_by{};
    // Only the serialized connection callbacks access the handshake timestamp.
    Clock::time_point authorization_started{};
    std::uint64_t connection_id = 0;
    std::atomic<bool> authorized{false};
    // One atomic snapshot tags the authenticated peer and its 48 kHz capability.
    static constexpr std::uint64_t playback_48k = 1;
    std::atomic<std::uint64_t> playback_peer{0};
    std::uint64_t next_playback_session = 0;
    std::string key;
    std::array<std::uint8_t, VOICE_QUIC_LIVE_MAX_FRAME> stream_buffer{};
    std::size_t filled = 0;
    // MsQuic serializes callbacks for the connection. Publish only a sealed archive.
    std::vector<std::uint8_t> archive_buffer;
    std::jthread advertiser;
    AudioLinkConfig::QuicDiagnosticSink diagnostic;

    template <typename... Args>
    void report(bool warning, std::format_string<Args...> format, Args &&...args) const noexcept
    {
        report_diagnostic(diagnostic, warning, format, std::forward<Args>(args)...);
    }

    void report_auth(std::string_view result) const
    {
        report(result != "ok", "event=quic_device_auth connection={} result={} elapsed_ms={}",
               connection_id, result, elapsed_ms(authorization_started));
    }

    bool finish_auth(std::string_view rejection = {})
    {
        {
            std::lock_guard lock(inbox_mutex);
            if (authorize_by == Clock::time_point{}) return false;
            if (Clock::now() >= authorize_by) rejection = "timeout";
            authorize_by = {};
            if (rejection.empty()) {
                playback_peer.store(++next_playback_session << 1);
                authorized.store(true);
            }
        }
        report_auth(rejection.empty() ? "ok" : rejection);
        return rejection.empty();
    }

    [[noreturn]] void invalid_control_frame()
    {
        if (authorized.load())
            report(true, "event=quic_shutdown connection={} stage=audio_link source=local reason=invalid_control_frame",
                   connection_id);
        else
            finish_auth("invalid_control_frame");
        throw std::runtime_error("Invalid QUIC control frame");
    }

    void enqueue(std::span<const std::uint8_t> frame)
    {
        std::lock_guard lock(inbox_mutex);
        if (inbox.size() == max_packets) {
            const auto audio = std::find_if(inbox.begin(), inbox.end(), [](const auto &old) {
                return old.size() >= VOICE_FRAME_HEADER_BYTES && voice_quic_frame_is_audio(old.data());
            });
            if (audio != inbox.end()) {
                inbox.erase(audio);
                ++rx_audio_queue_drops;
            } else if (voice_quic_frame_is_audio(frame.data())) {
                ++rx_audio_queue_drops;
                return;
            } else {
                throw std::runtime_error("QUIC receive queue exhausted");
            }
        }
        inbox.emplace_back(frame.begin(), frame.end());
        notified.notify_one();
    }

    void accept_control(std::span<const std::uint8_t> frame)
    {
        if (voice_quic_frame_is_audio(frame.data())) invalid_control_frame();
        const auto payload = frame.subspan(VOICE_FRAME_HEADER_BYTES);
        const std::string_view text(reinterpret_cast<const char *>(payload.data()), payload.size());
        if (authorized.load()) {
            if (voice_frame_type(frame.data()) == VOICE_FRAME_CONTROL && text == VOICE_QUIC_PLAYBACK_48K_CAPABILITY) {
                playback_peer.fetch_or(playback_48k);
                return;
            }
            enqueue(frame);
            return;
        }
        if (voice_frame_type(frame.data()) != VOICE_FRAME_CONTROL ||
            text.size() != auth_prefix.size() + key.size() || !text.starts_with(auth_prefix)) {
            finish_auth("authorization_required");
            throw std::runtime_error("QUIC device authorization required");
        }
        unsigned difference = 0;
        for (std::size_t i = 0; i < key.size(); ++i)
            difference |= static_cast<unsigned char>(text[auth_prefix.size() + i] ^ key[i]);
        if (difference != 0) {
            finish_auth("key_mismatch");
            throw std::runtime_error("QUIC device authorization failed");
        }
        if (!finish_auth()) throw std::runtime_error("QUIC device authorization deadline exceeded");
    }

    void accept_stream(std::span<const std::uint8_t> bytes)
    {
        while (!bytes.empty()) {
            const auto target = filled < VOICE_FRAME_HEADER_BYTES ? VOICE_FRAME_HEADER_BYTES :
                voice_quic_frame_size(stream_buffer.data(), filled);
            if (target == 0) invalid_control_frame();
            const auto count = std::min(target - filled, bytes.size());
            std::copy_n(bytes.begin(), count, stream_buffer.begin() + filled);
            filled += count;
            bytes = bytes.subspan(count);
            if (filled >= VOICE_FRAME_HEADER_BYTES) {
                const auto size = voice_quic_frame_size(stream_buffer.data(), filled);
                if (size == 0) invalid_control_frame();
                if (filled == size) {
                    accept_control(std::span(stream_buffer).first(size));
                    filled = 0;
                }
            }
        }
    }

    void accept_archive(std::span<const std::uint8_t> bytes)
    {
        if (!authorized.load() || bytes.size() > VOICE_QUIC_ARCHIVE_MAX_BYTES - archive_buffer.size())
            throw std::runtime_error("QUIC archive stream rejected");
        if (bytes.empty()) return;
        archive_buffer.reserve(VOICE_QUIC_ARCHIVE_MAX_BYTES);
        archive_buffer.insert(archive_buffer.end(), bytes.begin(), bytes.end());
    }

    void finish_archive(bool graceful, const ArchiveSink &sink)
    {
        const auto archive = std::exchange(archive_buffer, {});
        auto bytes = std::span(archive);
        if (!graceful || !authorized.load() || !sink || !complete_archive(bytes)) return;
        while (!bytes.empty()) sink(take_voice_frame(bytes));
    }
};

QuicVoiceLink::QuicVoiceLink() : impl_(std::make_unique<Impl>()) {}
QuicVoiceLink::~QuicVoiceLink() { stop(); }

bool QuicVoiceLink::start(const AudioLinkConfig &config, std::string &error, ArchiveSink archive_sink)
{
    impl_->diagnostic = config.quic_diagnostic;
    in_addr address{};
    const IP4_ADDRESS bound_ipv4 = InetPtonA(AF_INET, config.host.c_str(), &address) == 1 ? address.s_addr : 0;
    const auto listener_state = [&](bool ready, std::string_view stage) {
        impl_->report(!ready, "event=quic_listener result={} stage={} port={} bind_scope={}",
                      ready ? "ready" : "failed", stage, config.port, bound_ipv4 == 0 ? "wildcard" : "specific");
    };
    const auto &mdns_host = config.quic_mdns_host;
    if (mdns_host.empty() || mdns_host.size() > 63 ||
        !std::all_of(mdns_host.begin(), mdns_host.end(), [](char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                (ch >= '0' && ch <= '9') || ch == '-';
        }) || mdns_host.front() == '-' || mdns_host.back() == '-') {
        error = "audio.quic.mdns_host must be a valid single DNS label";
        listener_state(false, "configuration");
        return false;
    }
    impl_->key = device_key(config.quic_device_key);
    if (impl_->key.size() != VOICE_QUIC_AUTH_KEY_BYTES ||
        !std::all_of(impl_->key.begin(), impl_->key.end(), [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        })) {
        error = "audio.quic.device_key or VOICE_QUIC_DEVICE_KEY must be 64 lowercase hexadecimal characters";
        listener_state(false, "device_key");
        return false;
    }
    const auto fqdn = mdns_host + ".local";
    const auto &server_name = config.quic_server_name.empty() ? fqdn : config.quic_server_name;
    quic_probe::ServerCertificateInfo certificate_info;
    if (!impl_->certificate.load_personal_store(config.quic_certificate, error) ||
        !impl_->certificate.check_server_identity(server_name, certificate_info, error)) {
        impl_->report(true, "event=quic_certificate result=failed detail={}", error);
        listener_state(false, "certificate");
        return false;
    }
    impl_->report(certificate_info.expires_soon, "event=quic_certificate result={} expires_in_seconds={}",
                  certificate_info.expires_soon ? "expires_soon" : "ok", certificate_info.seconds_to_expiry);
    quic_probe::Transport::Handlers handlers;
    handlers.handshake_completed = [this](const quic_probe::Transport::Handshake &handshake) {
        impl_->authorization_started = Clock::now();
        {
            std::lock_guard lock(impl_->inbox_mutex);
            impl_->connection_id = handshake.connection_id;
            impl_->authorize_by = impl_->authorization_started + auth_timeout;
        }
        impl_->report(false, "event=quic_handshake connection={} result=ok elapsed_ms={} "
                             "wire=0x{:08x} tls_version={} cipher_suite=0x{:04x} tls_group=0x{:04x} alpn={} resumed={}",
                      handshake.connection_id, handshake.elapsed_ms, handshake.wire_version,
                      handshake.tls_version == msquic_tls_1_3 ? "1.3" : "unknown", handshake.cipher_suite,
                      handshake.tls_group, handshake.alpn, handshake.resumed);
    };
    handlers.shutdown_started = [this](const quic_probe::Transport::Shutdown &shutdown) {
        if (!impl_->diagnostic) return;
        const bool transport = shutdown.source == quic_probe::Transport::Shutdown::Source::transport;
        const char *stage = impl_->authorized.load() ? "audio_link" :
            impl_->connection_id == shutdown.connection_id ? "device_auth" : "tls_handshake";
        auto message = std::format("event=quic_shutdown connection={} stage={} source={} elapsed_ms={} "
                                   "status=0x{:08x} error_code=0x{:x}",
                                   shutdown.connection_id, stage, transport ? "transport" : "peer",
                                   shutdown.elapsed_ms, shutdown.status, shutdown.error_code);
        if (transport && shutdown.error_code >= 0x100 && shutdown.error_code <= 0x1ff)
            message += std::format(" tls_alert={}", shutdown.error_code - 0x100);
        impl_->diagnostic(true, message);
    };
    handlers.stream = [this](auto bytes) { impl_->accept_stream(bytes); };
    if (archive_sink) {
        handlers.unidirectional = [this](auto bytes) { impl_->accept_archive(bytes); };
        handlers.unidirectional_finished = [this, sink = std::move(archive_sink)](bool graceful) {
            impl_->finish_archive(graceful, sink);
        };
    }
    handlers.datagram = [this](auto bytes) {
        if (!impl_->authorized.load()) return;
        if (voice_quic_valid_audio_datagram(bytes.data(), bytes.size()) &&
            voice_frame_type(bytes.data()) == VOICE_FRAME_AUDIO_UP)
            impl_->enqueue(bytes);
    };
    handlers.disconnected = [this] {
        const bool was_authorized = impl_->authorized.exchange(false);
        impl_->playback_peer.store(0);
        impl_->filled = 0;
        impl_->archive_buffer.clear();
        std::lock_guard lock(impl_->inbox_mutex);
        impl_->authorize_by = {};
        impl_->connection_id = 0;
        if (was_authorized) {
            impl_->inbox.clear();
            impl_->inbox.emplace_back();
        }
        impl_->notified.notify_one();
    };
    if (!impl_->transport.start(config.host.c_str(), static_cast<std::uint16_t>(config.port),
                                impl_->certificate.native_handle(), std::move(handlers), error, VOICE_QUIC_LIVE_ALPN)) {
        listener_state(false, "bind");
        return false;
    }
    listener_state(true, "bind");
    // Keep the listener available across AP changes, including starting offline.
    impl_->advertiser = std::jthread([this, fqdn = std::wstring(fqdn.begin(), fqdn.end()),
                                     port = static_cast<std::uint16_t>(config.port), bound_ipv4](std::stop_token stop) {
        advertise_mdns(stop, fqdn, port, bound_ipv4, impl_->diagnostic);
    });
    return true;
}

void QuicVoiceLink::stop()
{
    if (impl_->advertiser.joinable()) {
        impl_->advertiser.request_stop();
        impl_->advertiser.join();
    }
    impl_->transport.stop();
}

std::optional<AudioPlaybackTarget> QuicVoiceLink::playback_target() const
{
    const auto peer = impl_->playback_peer.load();
    if (peer == 0 || !impl_->authorized.load()) return std::nullopt;
    return AudioPlaybackTarget{peer >> 1, (peer & Impl::playback_48k) != 0};
}

bool QuicVoiceLink::send(std::span<const std::uint8_t> frame, std::uint64_t playback_session)
{
    if (frame.size() < VOICE_FRAME_HEADER_BYTES ||
        voice_quic_frame_size(frame.data(), frame.size()) != frame.size()) return false;
    const bool playback_48k = voice_frame_type(frame.data()) == VOICE_FRAME_AUDIO_DOWN &&
        (voice_frame_flags(frame.data()) & VOICE_AUDIO_DOWN_48K_FLAG) != 0;
    const auto allow = [this, playback_session, playback_48k] {
        if (!impl_->authorized.load()) return false;
        if (playback_session == 0) return !playback_48k;
        const auto peer = impl_->playback_peer.load();
        return (peer >> 1) == playback_session && (!playback_48k || (peer & Impl::playback_48k) != 0);
    };
    return voice_quic_frame_is_audio(frame.data()) ?
        (frame.size() <= VOICE_QUIC_LIVE_MAX_DATAGRAM && impl_->transport.send_datagram(frame, allow)) :
        impl_->transport.send_control(frame, allow);
}

QuicLinkStatistics QuicVoiceLink::statistics() const
{
    std::lock_guard lock(impl_->inbox_mutex);
    const auto tx = impl_->transport.datagram_statistics();
    return {impl_->rx_audio_queue_drops, tx.acknowledged, tx.lost, tx.canceled, tx.smoothed_rtt_us};
}

std::optional<std::vector<std::uint8_t>> QuicVoiceLink::receive(std::chrono::milliseconds timeout)
{
    std::unique_lock lock(impl_->inbox_mutex);
    auto wake_at = Clock::now() + timeout;
    if (impl_->authorize_by != Clock::time_point{}) wake_at = std::min(wake_at, impl_->authorize_by);
    impl_->notified.wait_until(lock, wake_at, [this] { return !impl_->inbox.empty(); });
    if (!impl_->inbox.empty()) {
        auto frame = std::move(impl_->inbox.front());
        impl_->inbox.pop_front();
        return frame;
    }
    if (!impl_->authorized.load() && impl_->authorize_by != Clock::time_point{} &&
        Clock::now() >= impl_->authorize_by) {
        const auto deadline = impl_->authorize_by;
        std::uint64_t expired_connection = 0;
        lock.unlock();
        impl_->transport.disconnect([this, deadline, &expired_connection] {
            std::lock_guard guard(impl_->inbox_mutex);
            if (impl_->authorize_by != deadline || impl_->authorized.load()) return false;
            expired_connection = impl_->connection_id;
            impl_->authorize_by = {};
            return true;
        });
        if (expired_connection)
            impl_->report(true, "event=quic_device_auth connection={} result=timeout elapsed_ms={}",
                          expired_connection, elapsed_ms(deadline - auth_timeout));
    }
    return std::nullopt;
}
}
