#include "msquic_transport.hpp"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#include <wininet.h>
#include <ws2tcpip.h>
#include <msquic.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

namespace quic_probe {
namespace {

constexpr std::uint64_t application_error = 0x100;
using Clock = std::chrono::steady_clock;

struct SendBuffer {
    explicit SendBuffer(std::span<const std::uint8_t> source)
        : bytes(source.begin(), source.end()), buffer{static_cast<std::uint32_t>(bytes.size()), bytes.data()}
    {
    }

    std::vector<std::uint8_t> bytes;
    QUIC_BUFFER buffer;
};

bool status_ok(QUIC_STATUS status, const char *operation, std::string &error)
{
    if (QUIC_SUCCEEDED(status)) {
        return true;
    }
    std::ostringstream message;
    message << operation << " failed (0x" << std::hex << static_cast<std::uint32_t>(status) << ')';
    error = message.str();
    return false;
}

bool parse_address(const char *host, std::uint16_t port, QUIC_ADDR &address)
{
    if (host == nullptr || *host == '\0' || std::strcmp(host, "*") == 0) {
        QuicAddrSetFamily(&address, QUIC_ADDRESS_FAMILY_UNSPEC);
    } else if (InetPtonA(AF_INET, host, &address.Ipv4.sin_addr) == 1) {
        QuicAddrSetFamily(&address, QUIC_ADDRESS_FAMILY_INET);
    } else if (InetPtonA(AF_INET6, host, &address.Ipv6.sin6_addr) == 1) {
        QuicAddrSetFamily(&address, QUIC_ADDRESS_FAMILY_INET6);
    } else {
        return false;
    }
    QuicAddrSetPort(&address, port);
    return true;
}

} // namespace

struct Transport::Impl {
    HMODULE module = nullptr;
    const QUIC_API_TABLE *api = nullptr;
    MsQuicCloseFn close_api = nullptr;
    HQUIC registration = nullptr;
    HQUIC configuration = nullptr;
    HQUIC listener = nullptr;

    // Handle state shared by send callers and the MsQuic worker.
    std::mutex mutex;
    HQUIC connection = nullptr;
    HQUIC control = nullptr;
    bool control_opened = false;
    Clock::time_point connection_started{};
    std::uint64_t connection_id = 0;
    // The server's peer-initiated receive-only stream is owned by the connection worker.
    HQUIC unidirectional = nullptr;
    bool unidirectional_fin = false;
    bool unidirectional_failed = false;
    std::atomic<std::uint64_t> datagrams_acknowledged{0};
    std::atomic<std::uint64_t> datagrams_lost{0};
    std::atomic<std::uint64_t> datagrams_canceled{0};
    std::atomic<std::uint32_t> smoothed_rtt_us{0};
    std::chrono::steady_clock::time_point rtt_sample_due{};

    Handlers callbacks;
    std::atomic<bool> stopping{false};
    bool client = false;
    std::wstring server_name;
    std::vector<std::uint8_t> trusted_peer;
    std::vector<std::uint8_t> protocol_name;
    QUIC_BUFFER alpn{};

    bool initialize(bool client_mode, PCCERT_CONTEXT certificate, Handlers handlers, std::string &error,
                    std::string_view protocol)
    {
        if (certificate == nullptr || certificate->pbCertEncoded == nullptr || certificate->cbCertEncoded == 0) {
            error = "a Windows certificate context is required";
            return false;
        }
        if (protocol.empty() || protocol.size() > 255) {
            error = "invalid QUIC application protocol";
            return false;
        }
        protocol_name.assign(protocol.begin(), protocol.end());
        alpn = {static_cast<std::uint32_t>(protocol_name.size()), protocol_name.data()};
        client = client_mode;
        callbacks = std::move(handlers);
        stopping.store(false);
        module = LoadLibraryExW(L"msquic.dll", nullptr,
                               LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module == nullptr) {
            error = "msquic.dll could not be loaded from the application folder or System32";
            return false;
        }
        const auto open_api = reinterpret_cast<MsQuicOpenVersionFn>(GetProcAddress(module, "MsQuicOpenVersion"));
        close_api = reinterpret_cast<MsQuicCloseFn>(GetProcAddress(module, "MsQuicClose"));
        if (open_api == nullptr || close_api == nullptr) {
            error = "msquic.dll does not export the required Version 2 API";
            return false;
        }
        const void *table = nullptr;
        if (!status_ok(open_api(QUIC_API_VERSION_2, &table), "MsQuicOpenVersion", error)) {
            return false;
        }
        api = static_cast<const QUIC_API_TABLE *>(table);
        const QUIC_REGISTRATION_CONFIG config{"s3voice", QUIC_EXECUTION_PROFILE_LOW_LATENCY};
        if (!status_ok(api->RegistrationOpen(&config, &registration), "RegistrationOpen", error)) {
            return false;
        }
        QUIC_SETTINGS settings{};
        settings.IsSet.HandshakeIdleTimeoutMs = TRUE;
        settings.HandshakeIdleTimeoutMs = 5000;
        settings.IsSet.IdleTimeoutMs = TRUE;
        settings.IdleTimeoutMs = 8000;
        settings.IsSet.DisconnectTimeoutMs = TRUE;
        settings.DisconnectTimeoutMs = 3000;
        settings.IsSet.DatagramReceiveEnabled = TRUE;
        settings.DatagramReceiveEnabled = TRUE;
        settings.IsSet.PeerBidiStreamCount = TRUE;
        settings.PeerBidiStreamCount = client ? 0 : 1;
        settings.IsSet.PeerUnidiStreamCount = TRUE;
        settings.PeerUnidiStreamCount = !client && callbacks.unidirectional ? 1 : 0;
        if (!status_ok(api->ConfigurationOpen(registration, &alpn, 1, &settings, sizeof(settings),
                                              nullptr, &configuration), "ConfigurationOpen", error)) {
            return false;
        }
        QUIC_CREDENTIAL_CONFIG credential{};
        if (client) {
            trusted_peer.assign(certificate->pbCertEncoded, certificate->pbCertEncoded + certificate->cbCertEncoded);
            credential.Type = QUIC_CREDENTIAL_TYPE_NONE;
            credential.Flags = QUIC_CREDENTIAL_FLAG_CLIENT |
                               QUIC_CREDENTIAL_FLAG_INDICATE_CERTIFICATE_RECEIVED |
                               QUIC_CREDENTIAL_FLAG_DEFER_CERTIFICATE_VALIDATION |
                               QUIC_CREDENTIAL_FLAG_USE_PORTABLE_CERTIFICATES |
                               QUIC_CREDENTIAL_FLAG_CACHE_ONLY_URL_RETRIEVAL;
        } else {
            credential.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_CONTEXT;
            credential.CertificateContext = const_cast<CERT_CONTEXT *>(certificate);
        }
        return status_ok(api->ConfigurationLoadCredential(configuration, &credential),
                         "ConfigurationLoadCredential", error);
    }

    bool verify_certificate(const QUIC_CONNECTION_EVENT &event) const
    {
        const auto &peer = event.PEER_CERTIFICATE_RECEIVED;
        const auto portable = static_cast<const QUIC_BUFFER *>(peer.Certificate);
        if (portable == nullptr || portable->Length != trusted_peer.size() ||
            std::memcmp(portable->Buffer, trusted_peer.data(), trusted_peer.size()) != 0) {
            return false;
        }
        const std::unique_ptr<const CERT_CONTEXT, decltype(&CertFreeCertificateContext)> cert(
            CertCreateCertificateContext(X509_ASN_ENCODING, portable->Buffer, portable->Length),
            CertFreeCertificateContext);
        if (!cert || CertVerifyTimeValidity(nullptr, cert->pCertInfo) != 0) {
            return false;
        }
        if (QUIC_SUCCEEDED(peer.DeferredStatus)) {
            return true;
        }
        CERT_CHAIN_PARA chain_parameters{};
        chain_parameters.cbSize = sizeof(chain_parameters);
        PCCERT_CHAIN_CONTEXT raw_chain = nullptr;
        if (!CertGetCertificateChain(nullptr, cert.get(), nullptr, nullptr, &chain_parameters,
                                     CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL, nullptr, &raw_chain)) {
            return false;
        }
        const std::unique_ptr<const CERT_CHAIN_CONTEXT, decltype(&CertFreeCertificateChain)> chain(
            raw_chain, CertFreeCertificateChain);
        // Accept the pinned self-signed leaf while keeping the SSL name and
        // usage policy. Other certificates cannot reach this policy check.
        SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl_policy{};
        ssl_policy.cbSize = sizeof(ssl_policy);
        ssl_policy.dwAuthType = AUTHTYPE_SERVER;
        ssl_policy.fdwChecks = SECURITY_FLAG_IGNORE_UNKNOWN_CA;
        ssl_policy.pwszServerName = const_cast<wchar_t *>(server_name.c_str());
        CERT_CHAIN_POLICY_PARA parameters{sizeof(parameters), CERT_CHAIN_POLICY_ALLOW_UNKNOWN_CA_FLAG, &ssl_policy};
        CERT_CHAIN_POLICY_STATUS status{sizeof(status)};
        return CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain.get(), &parameters, &status)
               && status.dwError == 0;
    }

    static QUIC_STATUS QUIC_API listener_callback(HQUIC, void *context, QUIC_LISTENER_EVENT *event) noexcept
    {
        auto &self = *static_cast<Impl *>(context);
        if (event->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION) {
            return QUIC_STATUS_SUCCESS;
        }
        HQUIC peer = event->NEW_CONNECTION.Connection;
        {
            std::scoped_lock lock(self.mutex);
            if (self.connection != nullptr || self.stopping.load()) {
                return QUIC_STATUS_CONNECTION_REFUSED;
            }
            self.connection = peer;
            self.connection_started = Clock::now();
            ++self.connection_id;
        }
        self.api->SetCallbackHandler(peer, reinterpret_cast<void *>(connection_callback), &self);
        const QUIC_STATUS result = self.api->ConnectionSetConfiguration(peer, self.configuration);
        if (QUIC_FAILED(result)) {
            std::scoped_lock lock(self.mutex);
            self.connection = nullptr;
        }
        return result;
    }

    static QUIC_STATUS QUIC_API connection_callback(HQUIC handle, void *context,
                                                    QUIC_CONNECTION_EVENT *event) noexcept
    {
        auto &self = *static_cast<Impl *>(context);
        try {
            return self.on_connection(handle, *event);
        } catch (...) {
            self.api->ConnectionShutdown(handle, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, application_error);
            return QUIC_STATUS_SUCCESS;
        }
    }

    void clear_rtt() noexcept
    {
        smoothed_rtt_us.store(0, std::memory_order_relaxed);
        rtt_sample_due = {};
    }

    void sample_rtt(HQUIC handle) noexcept
    {
        // Run on the connection worker so GetParam is inline. Receive callers
        // can use a lock-free snapshot without waiting on the worker.
        const auto now = std::chrono::steady_clock::now();
        if (now < rtt_sample_due) return;
        rtt_sample_due = now + std::chrono::milliseconds(250);
        QUIC_STATISTICS_V2 statistics{};
        std::uint32_t size = sizeof(statistics);
        const bool measured = QUIC_SUCCEEDED(api->GetParam(handle, QUIC_PARAM_CONN_STATISTICS_V2, &size, &statistics)) &&
            statistics.MinRtt != 0 && statistics.MinRtt != UINT32_MAX;
        smoothed_rtt_us.store(measured ? statistics.Rtt : 0, std::memory_order_relaxed);
    }

    struct ConnectionTiming {
        std::uint64_t id;
        std::uint64_t elapsed_ms;
    };

    ConnectionTiming connection_timing()
    {
        const auto now = Clock::now();
        std::scoped_lock lock(mutex);
        return {connection_id, static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - connection_started).count())};
    }

    void report_handshake(HQUIC handle, const QUIC_CONNECTION_EVENT &event) noexcept
    {
        if (!callbacks.handshake_completed || stopping.load()) return;
        try {
            const auto timing = connection_timing();
            Handshake result;
            result.connection_id = timing.id;
            result.elapsed_ms = timing.elapsed_ms;
            result.resumed = event.CONNECTED.SessionResumed != FALSE;
            if (event.CONNECTED.NegotiatedAlpn && event.CONNECTED.NegotiatedAlpnLength != 0) {
                result.alpn = {reinterpret_cast<const char *>(event.CONNECTED.NegotiatedAlpn),
                               event.CONNECTED.NegotiatedAlpnLength};
            }
            auto version_size = static_cast<std::uint32_t>(sizeof(result.wire_version));
            api->GetParam(handle, QUIC_PARAM_CONN_QUIC_VERSION, &version_size, &result.wire_version);
            QUIC_HANDSHAKE_INFO info{};
            std::uint32_t size = sizeof(info);
            if (QUIC_SUCCEEDED(api->GetParam(handle, QUIC_PARAM_TLS_HANDSHAKE_INFO, &size, &info)) &&
                size >= offsetof(QUIC_HANDSHAKE_INFO, CipherSuite) + sizeof(info.CipherSuite)) {
                result.tls_version = static_cast<std::uint32_t>(info.TlsProtocolVersion);
                result.cipher_suite = static_cast<std::uint32_t>(info.CipherSuite);
                if (size >= offsetof(QUIC_HANDSHAKE_INFO, TlsGroup) + sizeof(info.TlsGroup)) {
                    result.tls_group = static_cast<std::uint32_t>(info.TlsGroup);
                }
            }
            callbacks.handshake_completed(result);
        } catch (...) {
            // A diagnostic sink failure must not close the connection.
        }
    }

    void report_shutdown(Shutdown::Source source, std::uint32_t status, std::uint64_t error_code) noexcept
    {
        if (!callbacks.shutdown_started || stopping.load()) return;
        try {
            const auto timing = connection_timing();
            callbacks.shutdown_started({source, status, error_code, timing.id, timing.elapsed_ms});
        } catch (...) {
            // Keep processing shutdown even if the diagnostic sink fails.
        }
    }

    QUIC_STATUS on_connection(HQUIC handle, QUIC_CONNECTION_EVENT &event)
    {
        switch (event.Type) {
        case QUIC_CONNECTION_EVENT_PEER_CERTIFICATE_RECEIVED:
            return verify_certificate(event) ? QUIC_STATUS_SUCCESS : QUIC_STATUS_ABORTED;
        case QUIC_CONNECTION_EVENT_CONNECTED:
            clear_rtt();
            report_handshake(handle, event);
            if (client) {
                HQUIC stream = nullptr;
                auto result = api->StreamOpen(handle, QUIC_STREAM_OPEN_FLAG_NONE, stream_callback, this, &stream);
                if (QUIC_SUCCEEDED(result)) {
                    {
                        std::scoped_lock lock(mutex);
                        control = stream;
                        control_opened = true;
                    }
                    result = api->StreamStart(stream, QUIC_STREAM_START_FLAG_FAIL_BLOCKED);
                    if (QUIC_FAILED(result)) {
                        {
                            std::scoped_lock lock(mutex);
                            control = nullptr;
                        }
                        api->StreamClose(stream);
                    }
                }
                if (QUIC_FAILED(result)) {
                    api->ConnectionShutdown(handle, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, application_error);
                    return result;
                }
            }
            if (callbacks.connected) {
                callbacks.connected();
            }
            break;
        case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
            HQUIC stream = event.PEER_STREAM_STARTED.Stream;
            if (!client && callbacks.unidirectional && unidirectional == nullptr &&
                (event.PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) != 0) {
                unidirectional = stream;
                unidirectional_fin = false;
                unidirectional_failed = false;
                api->SetCallbackHandler(stream, reinterpret_cast<void *>(unidirectional_callback), this);
                break;
            }
            bool accepted = false;
            {
                std::scoped_lock lock(mutex);
                if (!client && !control_opened &&
                    (event.PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) == 0) {
                    control = stream;
                    control_opened = true;
                    accepted = true;
                }
            }
            if (accepted) {
                api->SetCallbackHandler(stream, reinterpret_cast<void *>(stream_callback), this);
            } else {
                api->StreamClose(stream);
                api->ConnectionShutdown(handle, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, application_error);
            }
            break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED:
            if (callbacks.datagram) {
                sample_rtt(handle);
                const auto &buffer = *event.DATAGRAM_RECEIVED.Buffer;
                callbacks.datagram({buffer.Buffer, buffer.Length});
            }
            break;
        case QUIC_CONNECTION_EVENT_LOCAL_ADDRESS_CHANGED:
        case QUIC_CONNECTION_EVENT_PEER_ADDRESS_CHANGED:
            clear_rtt();
            break;
        case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED: {
            const auto state = event.DATAGRAM_SEND_STATE_CHANGED.State;
            if (QUIC_DATAGRAM_SEND_STATE_IS_FINAL(state)) {
                switch (state) {
                case QUIC_DATAGRAM_SEND_ACKNOWLEDGED:
                case QUIC_DATAGRAM_SEND_ACKNOWLEDGED_SPURIOUS:
                    datagrams_acknowledged.fetch_add(1, std::memory_order_relaxed);
                    break;
                case QUIC_DATAGRAM_SEND_LOST_DISCARDED:
                    datagrams_lost.fetch_add(1, std::memory_order_relaxed);
                    break;
                case QUIC_DATAGRAM_SEND_CANCELED:
                    datagrams_canceled.fetch_add(1, std::memory_order_relaxed);
                    break;
                default:
                    break;
                }
                delete static_cast<SendBuffer *>(event.DATAGRAM_SEND_STATE_CHANGED.ClientContext);
            }
            break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
            report_shutdown(Shutdown::Source::transport,
                            static_cast<std::uint32_t>(event.SHUTDOWN_INITIATED_BY_TRANSPORT.Status),
                            event.SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode);
            if (callbacks.transport_error && !stopping.load()) {
                callbacks.transport_error(static_cast<std::uint32_t>(event.SHUTDOWN_INITIATED_BY_TRANSPORT.Status));
            }
            break;
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
            report_shutdown(Shutdown::Source::peer, 0, event.SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
            break;
        case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
            clear_rtt();
            if (callbacks.disconnected) {
                // Keep the peer slot reserved until its application cleanup ends.
                try {
                    callbacks.disconnected();
                } catch (...) {
                }
            }
            {
                std::scoped_lock lock(mutex);
                connection = nullptr;
                control_opened = false;
            }
            api->ConnectionClose(handle);
            break;
        default:
            break;
        }
        return QUIC_STATUS_SUCCESS;
    }

    static QUIC_STATUS QUIC_API stream_callback(HQUIC stream, void *context, QUIC_STREAM_EVENT *event) noexcept
    {
        auto &self = *static_cast<Impl *>(context);
        switch (event->Type) {
        case QUIC_STREAM_EVENT_START_COMPLETE:
            if (QUIC_FAILED(event->START_COMPLETE.Status)) {
                self.disconnect();
            }
            break;
        case QUIC_STREAM_EVENT_RECEIVE:
            if (self.callbacks.stream) {
                try {
                    for (std::uint32_t i = 0; i < event->RECEIVE.BufferCount; ++i) {
                        const auto &buffer = event->RECEIVE.Buffers[i];
                        self.callbacks.stream({buffer.Buffer, buffer.Length});
                    }
                } catch (...) {
                    self.disconnect();
                }
            }
            break;
        case QUIC_STREAM_EVENT_SEND_COMPLETE:
            delete static_cast<SendBuffer *>(event->SEND_COMPLETE.ClientContext);
            break;
        case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
            {
                std::scoped_lock lock(self.mutex);
                if (self.control == stream) {
                    self.control = nullptr;
                }
            }
            self.api->StreamClose(stream);
            break;
        default:
            break;
        }
        return QUIC_STATUS_SUCCESS;
    }

    static QUIC_STATUS QUIC_API unidirectional_callback(HQUIC stream, void *context,
                                                       QUIC_STREAM_EVENT *event) noexcept
    {
        auto &self = *static_cast<Impl *>(context);
        switch (event->Type) {
        case QUIC_STREAM_EVENT_RECEIVE:
            if (!self.unidirectional_failed) {
                try {
                    for (std::uint32_t i = 0; i < event->RECEIVE.BufferCount; ++i) {
                        const auto &buffer = event->RECEIVE.Buffers[i];
                        self.callbacks.unidirectional({buffer.Buffer, buffer.Length});
                    }
                } catch (...) {
                    self.unidirectional_failed = true;
                    self.api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT_RECEIVE, application_error);
                }
            }
            break;
        case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
            self.unidirectional_fin = true;
            break;
        case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
            const bool graceful = self.unidirectional_fin && !self.unidirectional_failed && !self.stopping.load();
            if (self.callbacks.unidirectional_finished) {
                try {
                    self.callbacks.unidirectional_finished(graceful);
                } catch (...) {
                }
            }
            self.unidirectional = nullptr;
            self.api->StreamClose(stream);
            break;
        }
        default:
            break;
        }
        return QUIC_STATUS_SUCCESS;
    }

    bool send(std::span<const std::uint8_t> bytes, bool datagram, const Allow &allow)
    {
        if (bytes.empty() || bytes.size() > UINT32_MAX) {
            return false;
        }
        auto buffer = std::make_unique<SendBuffer>(bytes);
        std::scoped_lock lock(mutex);
        if (stopping.load() || (allow && !allow()) ||
            (datagram ? connection == nullptr : control == nullptr)) {
            return false;
        }
        // The send APIs are non-blocking and report completion separately.
        // DatagramSend validates the negotiated size even if no state callback was delivered.
        auto *send_context = buffer.release();
        const auto status = datagram
                                ? api->DatagramSend(connection, &send_context->buffer, 1,
                                                    QUIC_SEND_FLAG_NONE, send_context)
                                : api->StreamSend(control, &send_context->buffer, 1, QUIC_SEND_FLAG_NONE, send_context);
        if (QUIC_FAILED(status)) {
            delete send_context;
            return false;
        }
        return true;
    }

    void disconnect(const Allow &allow = {})
    {
        std::scoped_lock lock(mutex);
        if (connection != nullptr && !stopping.load() && (!allow || allow())) {
            api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, application_error);
        }
    }
};

Transport::Transport() : impl_(std::make_unique<Impl>()) {}

Transport::~Transport()
{
    stop();
}

bool Transport::start(const char *bind_host, std::uint16_t port, const void *certificate,
                      Handlers handlers, std::string &error, std::string_view protocol)
{
    stop();
    QUIC_ADDR local{};
    if (!parse_address(bind_host, port, local)) {
        error = "listener address must be a numeric IP address or *";
        return false;
    }
    if (!impl_->initialize(false, static_cast<PCCERT_CONTEXT>(certificate), std::move(handlers), error, protocol) ||
        !status_ok(impl_->api->ListenerOpen(impl_->registration, Impl::listener_callback, impl_.get(),
                                            &impl_->listener), "ListenerOpen", error) ||
        !status_ok(impl_->api->ListenerStart(impl_->listener, &impl_->alpn, 1, &local), "ListenerStart", error)) {
        stop();
        return false;
    }
    return true;
}

bool Transport::connect(const char *remote_host, std::uint16_t port, const char *name,
                        const void *certificate, Handlers handlers, std::string &error, std::string_view protocol)
{
    stop();
    QUIC_ADDR remote{};
    if (name == nullptr || *name == '\0' || port == 0 || !parse_address(remote_host, port, remote) ||
        QuicAddrGetFamily(&remote) == QUIC_ADDRESS_FAMILY_UNSPEC) {
        error = "client requires a numeric IP, port and certificate server name";
        return false;
    }
    const int name_size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, nullptr, 0);
    if (name_size < 2 || name_size > 254) {
        error = "invalid TLS server name";
        return false;
    }
    impl_->server_name.resize(static_cast<std::size_t>(name_size));
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, impl_->server_name.data(), name_size);
    impl_->server_name.pop_back();
    if (!impl_->initialize(true, static_cast<PCCERT_CONTEXT>(certificate), std::move(handlers), error, protocol) ||
        !status_ok(impl_->api->ConnectionOpen(impl_->registration, Impl::connection_callback, impl_.get(),
                                              &impl_->connection), "ConnectionOpen", error)) {
        stop();
        return false;
    }
    const HQUIC peer = impl_->connection;
    {
        std::scoped_lock lock(impl_->mutex);
        impl_->connection_started = Clock::now();
        ++impl_->connection_id;
    }
#ifdef QUIC_API_ENABLE_PREVIEW_FEATURES
    // The standalone probe initiates V2 while its listener uses the same defaults as Voice.
    constexpr std::uint32_t version = 0x6b3343cf;
    const QUIC_VERSION_SETTINGS versions{&version, &version, &version, 1, 1, 1};
    const bool version_ready = status_ok(impl_->api->SetParam(peer, QUIC_PARAM_CONN_VERSION_SETTINGS,
        sizeof(versions), &versions), "setting QUIC V2 for the probe client", error);
#else
    constexpr bool version_ready = true;
#endif
    if (!version_ready ||
        !status_ok(impl_->api->SetParam(peer, QUIC_PARAM_CONN_REMOTE_ADDRESS, sizeof(remote), &remote),
                   "setting remote address", error) ||
        !status_ok(impl_->api->ConnectionStart(peer, impl_->configuration, QuicAddrGetFamily(&remote), name, port),
                   "ConnectionStart", error)) {
        impl_->api->ConnectionClose(peer);
        impl_->connection = nullptr;
        stop();
        return false;
    }
    return true;
}

std::uint16_t Transport::local_port() const
{
    if (impl_->listener == nullptr) {
        return 0;
    }
    QUIC_ADDR address{};
    std::uint32_t size = sizeof(address);
    return QUIC_SUCCEEDED(impl_->api->GetParam(impl_->listener, QUIC_PARAM_LISTENER_LOCAL_ADDRESS, &size, &address))
               ? QuicAddrGetPort(&address)
               : 0;
}

bool Transport::send_control(std::span<const std::uint8_t> bytes, const Allow &allow)
{
    return impl_->send(bytes, false, allow);
}

bool Transport::send_datagram(std::span<const std::uint8_t> bytes, const Allow &allow)
{
    return impl_->send(bytes, true, allow);
}

Transport::DatagramStatistics Transport::datagram_statistics() const noexcept
{
    return {impl_->datagrams_acknowledged.load(std::memory_order_relaxed),
            impl_->datagrams_lost.load(std::memory_order_relaxed),
            impl_->datagrams_canceled.load(std::memory_order_relaxed),
            impl_->smoothed_rtt_us.load(std::memory_order_relaxed)};
}

void Transport::disconnect(const Allow &allow)
{
    impl_->disconnect(allow);
}

void Transport::stop()
{
    auto &state = *impl_;
    state.stopping.store(true);
    if (state.listener != nullptr) {
        state.api->ListenerClose(std::exchange(state.listener, nullptr));
    }
    if (state.registration != nullptr) {
        state.api->RegistrationShutdown(state.registration, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
    }
    if (state.configuration != nullptr) {
        state.api->ConfigurationClose(std::exchange(state.configuration, nullptr));
    }
    if (state.registration != nullptr) {
        state.api->RegistrationClose(std::exchange(state.registration, nullptr));
    }
    if (state.api != nullptr) {
        state.close_api(std::exchange(state.api, nullptr));
    }
    if (state.module != nullptr) {
        FreeLibrary(std::exchange(state.module, nullptr));
    }
    state.callbacks = {};
    state.trusted_peer.clear();
    state.server_name.clear();
}

} // namespace quic_probe
