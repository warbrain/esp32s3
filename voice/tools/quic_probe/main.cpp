#include "certificate.hpp"
#include "msquic_transport.hpp"
#include "udp_proxy.hpp"
#include "voice_quic_wire.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <charconv>
#include <chrono>
#include <csignal>
#include <deque>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <syncstream>
#include <thread>
#include <vector>

namespace quic_probe {
namespace {

using namespace std::chrono_literals;
using Bytes = std::span<const std::uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr std::uint32_t max_frames = 6000;
constexpr auto finish_grace = 120ms;

void require(bool valid, std::string_view error)
{
    if (!valid) {
        throw std::runtime_error(std::string(error));
    }
}

std::vector<std::uint8_t> message(std::uint8_t kind, std::uint32_t capture = 0,
                                  Bytes payload = {}, std::uint32_t sequence = 0)
{
    std::vector<std::uint8_t> data(VOICE_QUIC_HEADER_SIZE + payload.size());
    voice_quic_write_header(data.data(), kind, static_cast<std::uint16_t>(payload.size()), capture, sequence,
                            sequence * VOICE_QUIC_FRAME_MS);
    std::copy(payload.begin(), payload.end(), data.begin() + VOICE_QUIC_HEADER_SIZE);
    return data;
}

class ControlReader {
public:
    void feed(Bytes bytes, auto receive)
    {
        while (!bytes.empty()) {
            const auto count = std::min(bytes.size(), end_ - size_);
            std::copy_n(bytes.begin(), count, buffer_.begin() + size_);
            size_ += count;
            bytes = bytes.subspan(count);
            if (size_ < end_) {
                continue;
            }
            if (end_ == VOICE_QUIC_HEADER_SIZE) {
                require(voice_quic_read_header(buffer_.data(), &header_) && header_.kind != VOICE_QUIC_AUDIO &&
                            header_.sequence == 0 && header_.sample_ms == 0, "Invalid control header");
                end_ = VOICE_QUIC_HEADER_SIZE + header_.length;
            }
            if (size_ == end_) {
                receive(header_, Bytes(buffer_).subspan(VOICE_QUIC_HEADER_SIZE, header_.length));
                *this = ControlReader{};
            }
        }
    }

private:
    std::array<std::uint8_t, VOICE_QUIC_HEADER_SIZE + VOICE_QUIC_MAX_PAYLOAD> buffer_{};
    voice_quic_header_t header_{};
    std::size_t size_ = 0;
    std::size_t end_ = VOICE_QUIC_HEADER_SIZE;
};

class Receiver {
public:
    explicit Receiver(bool log) : log_(log) {}
    ~Receiver() { transport.stop(); }

    void open(const std::string &host, std::uint16_t port, const Certificate &certificate)
    {
        Transport::Handlers handlers{};
        handlers.connected = [this] {
            if (log_) {
                std::osyncstream(std::cout) << "QUIC handshake completed\n" << std::flush;
            }
        };
        handlers.stream = [this](Bytes data) {
            std::scoped_lock lock(mutex_);
            reader_.feed(data, [this](auto header, auto payload) { control(header, payload); });
        };
        handlers.datagram = [this](Bytes data) { audio(data); };
        handlers.disconnected = [this] {
            std::scoped_lock lock(mutex_);
            capture_ = {};
            ready_ = false;
            last_id_ = 0;
            reader_ = {};
        };
        handlers.transport_error = [this](std::uint32_t status) {
            if (log_) {
                std::osyncstream(std::cerr) << "QUIC transport closed (0x" << std::hex << status << ")\n";
            }
        };
        std::string error;
        if (!transport.start(host.c_str(), port, certificate.native_handle(), std::move(handlers), error)) {
            throw std::runtime_error(error);
        }
    }

    void expire()
    {
        std::scoped_lock lock(mutex_);
        if (capture_.offered && Clock::now() >= capture_.deadline) {
            finish();
        }
    }

    std::pair<std::uint32_t, std::uint32_t> audio_progress()
    {
        std::scoped_lock lock(mutex_);
        return {capture_.received, capture_.reordered};
    }

    Transport transport;

private:
    struct Capture {
        std::bitset<max_frames> seen;
        std::optional<std::uint32_t> offered;
        Clock::time_point deadline;
        std::uint32_t id = 0;
        std::uint32_t limit = 0;
        std::uint32_t received = 0;
        std::uint32_t reordered = 0;
    };

    void control(voice_quic_header_t header, Bytes payload)
    {
        switch (header.kind) {
        case VOICE_QUIC_HELLO:
            require(!ready_ && header.capture == 0 && std::ranges::equal(payload, VOICE_QUIC_FORMAT),
                    "Invalid Opus format");
            ready_ = true;
            break;
        case VOICE_QUIC_START:
            require(ready_ && capture_.id == 0 && header.capture > last_id_ && payload.empty(),
                    "Invalid capture start");
            last_id_ = capture_.id = header.capture;
            require(transport.send_control(message(VOICE_QUIC_GRANT, header.capture)), "Failed to grant capture");
            break;
        case VOICE_QUIC_FINISH: {
            require(capture_.id != 0 && capture_.id == header.capture && !capture_.offered && payload.size() == 4,
                    "Invalid capture finish");
            const auto offered = voice_quic_get_u32(payload.data());
            require(offered >= capture_.limit && offered <= max_frames, "Invalid offered frame count");
            capture_.offered = offered;
            capture_.deadline = Clock::now() + finish_grace;
            if (offered == capture_.received) {
                finish();
            }
            break;
        }
        default:
            throw std::runtime_error("Unexpected control record");
        }
    }

    void audio(Bytes data)
    {
        voice_quic_header_t header{};
        require(data.size() >= VOICE_QUIC_HEADER_SIZE && voice_quic_read_header(data.data(), &header) &&
                    header.kind == VOICE_QUIC_AUDIO && header.length != 0 &&
                    data.size() == VOICE_QUIC_HEADER_SIZE + static_cast<std::size_t>(header.length) &&
                    header.sequence < max_frames, "Invalid audio datagram");
        std::scoped_lock lock(mutex_);
        if (capture_.id == 0 || header.capture != capture_.id ||
            (capture_.offered && header.sequence >= *capture_.offered) || capture_.seen[header.sequence]) {
            return;
        }
        capture_.seen.set(header.sequence);
        if (header.sequence < capture_.limit) ++capture_.reordered;
        capture_.limit = std::max(capture_.limit, header.sequence + 1);
        ++capture_.received;
        if (capture_.offered == capture_.received) {
            finish();
        }
    }

    void finish()
    {
        std::array<std::uint8_t, VOICE_QUIC_FINISH_ACK_BYTES> counts{};
        const auto missing = *capture_.offered - capture_.received;
        voice_quic_put_u32(counts.data(), capture_.received);
        voice_quic_put_u32(counts.data() + 4, missing);
        const bool sent = transport.send_control(message(VOICE_QUIC_FINISH_ACK, capture_.id, counts));
        if (log_ && sent) {
            std::osyncstream(std::cout) << "Capture " << capture_.id << ": " << capture_.received
                                        << " frames received, " << missing << " missing\n" << std::flush;
        }
        capture_ = {};
    }

    bool log_;
    std::mutex mutex_;
    ControlReader reader_;
    Capture capture_{};
    std::uint32_t last_id_ = 0;
    bool ready_ = false;
};

class TestPeer {
public:
    ~TestPeer() { transport.stop(); }

    void open(std::uint16_t port, const Certificate &certificate)
    {
        Transport::Handlers handlers{};
        handlers.connected = [this] { ready_.store(true); };
        handlers.handshake_completed = [this](const Transport::Handshake &handshake) {
            wire_version_.store(handshake.wire_version);
        };
        handlers.stream = [this](Bytes data) {
            std::scoped_lock lock(mutex_);
            reader_.feed(data, [this](auto header, Bytes payload) {
                replies_.push_back({header, {payload.begin(), payload.end()}});
            });
        };
        handlers.transport_error = [this](std::uint32_t status) { error_.store(status); };
        std::string error;
        if (!transport.connect("127.0.0.1", port, "localhost", certificate.native_handle(),
                               std::move(handlers), error)) {
            throw std::runtime_error(error);
        }
        const auto until = Clock::now() + 4s;
        while (!ready_.load() && error_.load() == 0 && Clock::now() < until) {
            std::this_thread::sleep_for(2ms);
        }
        if (!ready_.load()) {
            throw std::runtime_error("Trusted QUIC handshake did not complete, status " + std::to_string(error_.load()));
        }
        require(wire_version_.load() == 0x6b3343cf, "Probe did not negotiate QUIC V2");
        require(transport.send_control(message(VOICE_QUIC_HELLO, 0, VOICE_QUIC_FORMAT)), "HELLO send failed");
    }

    void expect(Receiver &receiver, std::uint8_t kind, std::uint32_t id,
                std::uint32_t received = 0, std::uint32_t lost = 0)
    {
        const auto until = Clock::now() + 4s;
        while (Clock::now() < until && error_.load() == 0) {
            receiver.expire();
            {
                std::scoped_lock lock(mutex_);
                if (!replies_.empty()) {
                    auto [header, data] = std::move(replies_.front());
                    replies_.pop_front();
                    require(header.kind == kind && header.capture == id, "Unexpected QUIC control reply");
                    if (kind == VOICE_QUIC_FINISH_ACK) {
                        require(data.size() == VOICE_QUIC_FINISH_ACK_BYTES && voice_quic_get_u32(data.data()) == received &&
                                    voice_quic_get_u32(data.data() + 4) == lost, "Unexpected received/missing count");
                    }
                    return;
                }
            }
            std::this_thread::sleep_for(2ms);
        }
        throw std::runtime_error("Timed out waiting for QUIC control reply, status " + std::to_string(error_.load()));
    }

    void start(std::uint32_t id)
    {
        require(transport.send_control(message(VOICE_QUIC_START, id)), "START send failed");
    }

    void audio(std::uint32_t id, std::uint32_t sequence, Bytes payload = VOICE_QUIC_OPUS_SILENCE)
    {
        const auto frame = message(VOICE_QUIC_AUDIO, id, payload, sequence);
        require(transport.send_datagram(frame), "Opus datagram send failed");
    }

    void finish(std::uint32_t id, std::uint32_t count)
    {
        std::array<std::uint8_t, 4> payload{};
        voice_quic_put_u32(payload.data(), count);
        require(transport.send_control(message(VOICE_QUIC_FINISH, id, payload)), "FINISH send failed");
    }

    void expect_acknowledged_datagrams(std::uint32_t count) const
    {
        const auto until = Clock::now() + 4s;
        auto stats = transport.datagram_statistics();
        while (stats.acknowledged < count && error_.load() == 0 && Clock::now() < until) {
            std::this_thread::sleep_for(2ms);
            stats = transport.datagram_statistics();
        }
        require(stats.acknowledged == count && stats.lost == 0 && stats.canceled == 0,
                "Unexpected QUIC datagram send outcomes");
    }

private:
    struct Reply {
        voice_quic_header_t header;
        std::vector<std::uint8_t> payload;
    };

    Transport transport;
    std::atomic<bool> ready_{};
    std::atomic<std::uint32_t> wire_version_{};
    std::atomic<std::uint32_t> error_{};
    std::mutex mutex_;
    ControlReader reader_;
    std::deque<Reply> replies_;
};

void test_wire_format()
{
    constexpr std::uint8_t hello[] = {0x53, 0x56, 1, 1, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                      0, 0, 0xbb, 0x80, 2, 20};
    constexpr std::uint8_t frame[] = {0x53, 0x56, 1, 16, 0, 0, 0, 3, 1, 2, 3, 4, 0, 0, 0, 3, 0, 0, 0, 60,
                                      0xf8, 0xff, 0xfe};
    require(std::ranges::equal(message(VOICE_QUIC_HELLO, 0, VOICE_QUIC_FORMAT), hello) &&
                std::ranges::equal(message(VOICE_QUIC_AUDIO, 0x01020304, VOICE_QUIC_OPUS_SILENCE, 3), frame),
            "Wire format changed");
    ControlReader parser;
    auto bytes = std::vector<std::uint8_t>(std::begin(hello), std::end(hello));
    const auto start = message(VOICE_QUIC_START, 1);
    bytes.insert(bytes.end(), start.begin(), start.end());
    std::vector<int> kinds;
    auto collect = [&](auto header, Bytes) { kinds.push_back(header.kind); };
    parser.feed(Bytes(bytes).first(7), collect);
    require(kinds.empty(), "Partial header interpreted as a control message");
    parser.feed(Bytes(bytes).subspan(7), collect);
    require(kinds == std::vector<int>{VOICE_QUIC_HELLO, VOICE_QUIC_START}, "Control framing failed");
}

void test_server_certificate(const Certificate &certificate)
{
    std::string error;
    ServerCertificateInfo info;
    require(certificate.check_server_identity("LOCALHOST", info, error), "DNS SAN must match case-insensitively");
    require(info.expires_soon && info.seconds_to_expiry > 0, "Certificate should warn before expiry");
    require(certificate.check_server_identity("127.0.0.1", info, error), "IP SAN must match the encoded address");
    require(!certificate.check_server_identity("wrong.example", info, error) &&
                error.find("DNS SAN") != std::string::npos,
            "Certificate with a mismatched DNS SAN must be rejected");
    require(!certificate.check_server_identity("127.0.0.2", info, error) && error.find("IP SAN") != std::string::npos,
            "Certificate with a mismatched IP SAN must be rejected");
    require(!certificate.check_server_identity("127.0.0.1.", info, error),
            "A dotted DNS name must not match an IP SAN");

    Certificate fqdn;
    if (!fqdn.create_for_loopback(error, {.dns_name = L"voice.example.test"})) throw std::runtime_error(error);
    require(fqdn.check_server_identity("VOICE.example.test.", info, error),
            "A terminal DNS root dot must be accepted");
    require(!fqdn.check_server_identity("voice.example.test..", info, error),
            "A name with an empty DNS label must be rejected");

    Certificate wildcard;
    if (!wildcard.create_for_loopback(error, {.dns_name = L"*.example.test."})) throw std::runtime_error(error);
    require(wildcard.check_server_identity("voice.example.test", info, error),
            "A complete left-most wildcard must match one DNS label");
    require(!wildcard.check_server_identity("voice.dev.example.test", info, error),
            "A wildcard must not match multiple DNS labels");
    require(!wildcard.check_server_identity("XN--bcher-kva.example.test", info, error),
            "A wildcard must not match an IDNA A-label");

    Certificate broad_wildcard;
    if (!broad_wildcard.create_for_loopback(error, {.dns_name = L"*.local"})) throw std::runtime_error(error);
    require(!broad_wildcard.check_server_identity("voice.local", info, error),
            "A wildcard must have at least two DNS labels to its right");

    const auto expect_rejection = [&](LoopbackCertificateOptions options, std::string_view reason) {
        Certificate invalid;
        if (!invalid.create_for_loopback(error, options)) throw std::runtime_error(error);
        const bool rejected = !invalid.check_server_identity("localhost", info, error);
        require(rejected && error.find(reason) != std::string::npos,
                "Expected QUIC certificate rejection for " + std::string(reason) + ", got " + error);
    };
    expect_rejection({.start_offset_seconds = -3600, .end_offset_seconds = -300}, "expired");
    expect_rejection({.start_offset_seconds = 300, .end_offset_seconds = 3600}, "not yet valid");
    expect_rejection({.usage = LoopbackCertificateUsage::Client}, "server authentication");

    Certificate unrestricted;
    if (!unrestricted.create_for_loopback(error, {.end_offset_seconds = 40 * 24 * 60 * 60,
                                                  .usage = LoopbackCertificateUsage::Unrestricted}))
        throw std::runtime_error(error);
    require(unrestricted.check_server_identity("localhost", info, error) && !info.expires_soon,
            "A valid QUIC certificate without an EKU restriction permits server authentication");
    std::cout << "QUIC certificate preflight: DNS, IP, validity, EKU and renewal warning passed\n";
}

void self_test()
{
    test_wire_format();
    Certificate certificate;
    std::string error;
    if (!certificate.create_for_loopback(error)) {
        throw std::runtime_error(error);
    }
    test_server_certificate(certificate);
    {
        Receiver receiver(false);
        receiver.open("127.0.0.1", 0, certificate);
        TestPeer peer;
        peer.open(receiver.transport.local_port(), certificate);
        peer.start(1);
        peer.expect(receiver, VOICE_QUIC_GRANT, 1);
        for (std::uint32_t frame = 0; frame < 4; ++frame) {
            peer.audio(1, frame);
            std::this_thread::sleep_for(20ms);
        }
        peer.finish(1, 4);
        peer.expect(receiver, VOICE_QUIC_FINISH_ACK, 1, 4, 0);
        peer.expect_acknowledged_datagrams(4);
        std::cout << "QUIC loopback: 4/4 Opus datagrams, trusted TLS, reliable control\n";
    }

    Receiver receiver(false);
    receiver.open("127.0.0.1", 0, certificate);
    UdpProxy proxy;
    if (!proxy.start(receiver.transport.local_port(), error)) {
        throw std::runtime_error(error);
    }
    TestPeer peer;
    peer.open(proxy.local_port(), certificate);
    using Direction = UdpProxy::Direction;
    auto drop = [&](auto send) {
        std::this_thread::sleep_for(100ms);
        require(proxy.impair_next(Direction::ClientToServer, {1, std::nullopt}), "Could not arm UDP loss");
        send();
        const auto dropped_size = proxy.wait_for_impairment(Direction::ClientToServer, 1s);
        require(dropped_size.has_value(), "No encrypted UDP packet was dropped");
        return *dropped_size;
    };
    const auto start_loss = drop([&] { peer.start(1); });
    peer.expect(receiver, VOICE_QUIC_GRANT, 1);
    const auto audio_loss = drop([&] { peer.audio(1, 0); });
    peer.audio(1, 1);
    peer.audio(1, 1);
    peer.audio(1, 2);
    const auto finish_loss = drop([&] { peer.finish(1, 3); });
    peer.expect(receiver, VOICE_QUIC_FINISH_ACK, 1, 2, 1);
    peer.start(2);
    peer.expect(receiver, VOICE_QUIC_GRANT, 2);
    peer.audio(1, 0);
    peer.finish(2, 1);
    std::this_thread::sleep_for(30ms);
    peer.audio(2, 0);
    peer.expect(receiver, VOICE_QUIC_FINISH_ACK, 2, 1, 0);
    std::cout << "Wire loss: dropped start, audio and end UDP packets (" << start_loss << ", " << audio_loss
              << ", " << finish_loss << " bytes). Control recovered; audio 2/3; next capture 1/1.\n";

    peer.start(3);
    peer.expect(receiver, VOICE_QUIC_GRANT, 3);
    // One padded 20 ms Opus silence packet is large enough to distinguish it from ACK-only packets.
    constexpr std::array<std::uint8_t, 256> padded_silence{0xfb, 0x41, 251, 0xff, 0xfe};
    constexpr auto media_size = 256;
    const auto wait_for_audio = [&](unsigned count) {
        const auto deadline = Clock::now() + 1s;
        while (receiver.audio_progress().first < count && Clock::now() < deadline)
            std::this_thread::sleep_for(2ms);
        return receiver.audio_progress();
    };
    peer.audio(3, 0, padded_silence);
    require(wait_for_audio(1) == std::pair{1u, 0u}, "Initial audio frame did not reach the receiver");
    for (std::uint32_t frame = 1; frame <= 3; ++frame) {
        // Confirm each loss before sending the next frame so MsQuic cannot
        // coalesce multiple test datagrams into one encrypted UDP packet.
        require(proxy.impair_next(Direction::ClientToServer, {1, std::nullopt, media_size}), "Could not arm UDP burst loss");
        peer.audio(3, frame, padded_silence);
        require(proxy.wait_for_impairment(Direction::ClientToServer, 1s).has_value(), "UDP loss burst did not complete");
    }
    require(proxy.impair_next(Direction::ClientToServer, {1, 80ms, media_size}), "Could not arm UDP uplink jitter");
    peer.audio(3, 4, padded_silence);
    require(proxy.wait_for_impairment(Direction::ClientToServer, 1s).has_value(), "UDP uplink jitter was not applied");
    peer.audio(3, 5, padded_silence);

    const auto [received, reordered] = wait_for_audio(3);
    if (received != 3 || reordered != 1)
        throw std::runtime_error("UDP jitter expected 3 received and 1 reordered; received=" +
                                 std::to_string(received) + " reordered=" + std::to_string(reordered));
    require(proxy.impair_next(Direction::ServerToClient, {1, 45ms}), "Could not arm UDP downlink jitter");
    peer.finish(3, 6);
    peer.expect(receiver, VOICE_QUIC_FINISH_ACK, 3, 3, 3);
    require(proxy.wait_for_impairment(Direction::ServerToClient, 1s).has_value(), "UDP downlink jitter was not applied");
    std::cout << "Burst and jitter: three consecutive audio datagrams dropped; 3/6 received, one reordered; "
                 "80 ms uplink and 45 ms downlink delay applied; finish confirmed.\n";
}

volatile std::sig_atomic_t stop_requested = 0;

void stop_handler(int) { stop_requested = 1; }

void listen(int argc, char **argv)
{
    std::string host = "127.0.0.1";
    std::string thumbprint;
    std::string export_ca;
    std::uint16_t port = 5443;
    for (int arg = 2; arg < argc; arg += 2) {
        const std::string_view option = argv[arg];
        require(arg + 1 < argc, "Missing listen option value");
        const std::string_view value = argv[arg + 1];
        if (option == "--bind") {
            host = value;
        } else if (option == "--port") {
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), port);
            require(error == std::errc{} && end == value.data() + value.size() && port != 0, "Invalid UDP port");
        } else if (option == "--thumbprint") {
            thumbprint = value;
        } else if (option == "--export-ca") {
            export_ca = value;
        } else {
            throw std::runtime_error("Unknown listen option");
        }
    }
    require(!thumbprint.empty() || !export_ca.empty(), "Supply --thumbprint or --export-ca to create a test identity");
    Certificate certificate;
    std::string error;
    const bool loaded = thumbprint.empty() ? certificate.create_for_loopback(error)
                                            : certificate.load_personal_store(thumbprint, error);
    if (!loaded || (!export_ca.empty() && !certificate.export_public_pem(export_ca, error))) {
        throw std::runtime_error(error);
    }
    Receiver receiver(true);
    receiver.open(host, port, certificate);
    std::cout << "Listening for " VOICE_QUIC_ALPN " on " << host << ':' << receiver.transport.local_port()
              << (thumbprint.empty() ? " (test certificate name: localhost)" : "") << std::endl;
    std::signal(SIGINT, stop_handler);
    while (!stop_requested) {
        receiver.expire();
        std::this_thread::sleep_for(5ms);
    }
}

} // namespace
} // namespace quic_probe

int main(int argc, char **argv)
{
    try {
        const std::string_view command = argc >= 2 ? argv[1] : "";
        if (command == "self-test" && argc == 2) {
            quic_probe::self_test();
        } else if (command == "serve") {
            quic_probe::listen(argc, argv);
        } else {
            std::cerr << "Usage: quic_voice_probe self-test | serve [--bind IP] [--port PORT] "
                         "[--thumbprint SHA1] [--export-ca PEM]\n";
            return 2;
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
