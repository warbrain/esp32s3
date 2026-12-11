#include <winsock2.h>
#include <ws2tcpip.h>

#include "check.hpp"
#include "net/esp32_audio.hpp"
#include "net/opus_jitter_buffer.hpp"
#include "net/pcm16_uplink.hpp"
#include "voice_frame_wire.h"
#include "voice_quic_live.h"

#include <opus.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <future>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace hmi::net
{
struct Esp32AudioTestAccess
{
    static Esp32Audio with_uplink_control(Esp32Audio::UplinkClock clock,
                                        const std::function<bool(const std::string &)> &send)
    {
        return Esp32Audio(std::move(clock), send);
    }

    static bool initialize(Esp32Audio &audio, const AudioLinkConfig &config)
    {
        return audio.initialize_uplink(config, nullptr);
    }

    static void receive(Esp32Audio &audio, FrameHeader header, std::span<const std::uint8_t> payload,
                        const Esp32Audio::StereoMicSink &mic, const Esp32Audio::ControlSink &control)
    {
        audio.receive_uplink_frame(header, payload.data(), payload.size(), mic, control);
        tick(audio, mic, control);
    }

    static void tick(Esp32Audio &audio, const Esp32Audio::StereoMicSink &mic, const Esp32Audio::ControlSink &control)
    {
        audio.service_pending_uplink(mic, control);
    }

    static Esp32Audio::CaptureFinishResult finish_quic_vad(
        Esp32Audio &audio, std::uint32_t id, std::chrono::milliseconds wait,
        const std::function<bool(const std::string &)> &send)
    {
        return audio.finish_quic_vad_capture(id, wait, send);
    }

    static void enable_archive(Esp32Audio &audio, const std::function<bool(const std::string &)> &send)
    {
        audio.enable_capture_archive(send);
    }

    static void receive_archive(Esp32Audio &audio, FrameHeader header, std::span<const std::uint8_t> payload)
    {
        audio.receive_archive_frame(header, payload.data(), payload.size());
    }

    static Esp32Audio::CaptureArchiveRecovery recover(
        Esp32Audio &audio, std::uint32_t id, std::chrono::milliseconds wait, std::vector<float> &mono,
        bool force, const std::function<bool(const std::string &)> &send)
    {
        return audio.recover_quic_capture(id, wait, mono, force, send);
    }
};
} // namespace hmi::net

namespace
{
using hmi::net::FrameType;
using namespace std::chrono_literals;
constexpr std::uint8_t kScopedCapture = 0x01;

class LoopbackBoard
{
public:
    LoopbackBoard()
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
        initialized_ = true;
        reconnect();
    }

    bool reconnect()
    {
        if (socket_ != INVALID_SOCKET) return true;
        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) return false;
        const DWORD timeout = 2000;
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout));
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        local.sin_port = htons(static_cast<unsigned short>(port));
        int size = sizeof(local);
        if (bind(socket_, reinterpret_cast<sockaddr *>(&local), sizeof(local)) == 0 &&
            getsockname(socket_, reinterpret_cast<sockaddr *>(&local), &size) == 0)
        {
            port = ntohs(local.sin_port);
            return true;
        }
        disconnect();
        return false;
    }

    void disconnect()
    {
        if (socket_ != INVALID_SOCKET) closesocket(socket_);
        socket_ = INVALID_SOCKET;
    }

    ~LoopbackBoard()
    {
        disconnect();
        if (initialized_) WSACleanup();
    }

    bool receive_hello()
    {
        std::array<char, 128> buffer{};
        int size = sizeof(peer_);
        const int received = recvfrom(socket_, buffer.data(), static_cast<int>(buffer.size()), 0,
                                      reinterpret_cast<sockaddr *>(&peer_), &size);
        return received >= 12;
    }

    void send(FrameType type, std::uint8_t flags, std::uint16_t sequence, std::span<const std::uint8_t> payload,
              std::uint32_t timestamp_ms = 0)
    {
        std::vector<std::uint8_t> bytes(12 + payload.size());
        bytes[0] = 0xa5;
        bytes[1] = 0xc3;
        bytes[2] = static_cast<std::uint8_t>(type);
        bytes[3] = flags;
        bytes[4] = static_cast<std::uint8_t>(sequence);
        bytes[5] = static_cast<std::uint8_t>(sequence >> 8);
        bytes[6] = static_cast<std::uint8_t>(payload.size());
        bytes[7] = static_cast<std::uint8_t>(payload.size() >> 8);
        bytes[8] = static_cast<std::uint8_t>(timestamp_ms);
        bytes[9] = static_cast<std::uint8_t>(timestamp_ms >> 8);
        bytes[10] = static_cast<std::uint8_t>(timestamp_ms >> 16);
        bytes[11] = static_cast<std::uint8_t>(timestamp_ms >> 24);
        std::copy(payload.begin(), payload.end(), bytes.begin() + 12);
        CHECK(sendto(socket_, reinterpret_cast<const char *>(bytes.data()), static_cast<int>(bytes.size()),
                     0, reinterpret_cast<const sockaddr *>(&peer_), sizeof(peer_)) == static_cast<int>(bytes.size()));
    }

    void control(std::string_view command, std::uint8_t flags = 0, std::uint32_t timestamp_ms = 0)
    {
        send(FrameType::Control, flags, 0, {reinterpret_cast<const std::uint8_t *>(command.data()), command.size()},
             timestamp_ms);
    }

    void scoped_audio(std::uint32_t capture_id, std::uint16_t sequence, std::span<const std::uint8_t> opus,
                      std::uint8_t extra_flags = 0, std::uint32_t timestamp_ms = 0)
    {
        std::vector<std::uint8_t> payload{static_cast<std::uint8_t>(capture_id),
            static_cast<std::uint8_t>(capture_id >> 8), static_cast<std::uint8_t>(capture_id >> 16),
            static_cast<std::uint8_t>(capture_id >> 24)};
        payload.insert(payload.end(), opus.begin(), opus.end());
        const auto flags = static_cast<std::uint8_t>(kScopedCapture | 0x02 | extra_flags);
        send(FrameType::AudioUp, flags, sequence, payload, timestamp_ms);
    }

    bool receive_control(std::string_view expected, std::string *matched_prefix = nullptr,
                         std::uint8_t *flags = nullptr)
    {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        std::array<char, 1600> packet{};
        while (std::chrono::steady_clock::now() < deadline)
        {
            const int received = recv(socket_, packet.data(), static_cast<int>(packet.size()), 0);
            if (received < 0) return false;
            if (received < 12 || packet[2] != static_cast<char>(FrameType::Control)) continue;
            const std::string_view payload(packet.data() + 12, static_cast<std::size_t>(received) - 12);
            if (payload != expected && (!matched_prefix || !payload.starts_with(expected))) continue;
            if (matched_prefix) matched_prefix->assign(payload);
            if (flags) *flags = static_cast<std::uint8_t>(packet[3]);
            return true;
        }
        return false;
    }

    int receive_audio_down(std::span<std::uint8_t> packet)
    {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const int received = recv(socket_, reinterpret_cast<char *>(packet.data()), static_cast<int>(packet.size()), 0);
            if (received <= 0) return 0;
            if (received > 12 && packet[2] == static_cast<std::uint8_t>(FrameType::AudioDown)) return received;
        }
        return 0;
    }

    int port = 0;

private:
    bool initialized_ = false;
    SOCKET socket_ = INVALID_SOCKET;
    sockaddr_in peer_{};
};
} // namespace

HMI_TEST(board_voice_frame_preserves_wire_layout_with_partial_payload)
{
    const std::array<std::uint8_t, 12> expected{
        0xa5, 0xc3, 0x02, 0x11, 0x34, 0x12, 0x03, 0x00, 0xef, 0xcd, 0xab, 0x89
    };
    std::array<std::uint8_t, VOICE_FRAME_HEADER_BYTES> header{};
    voice_frame_write_header(header.data(), VOICE_FRAME_AUDIO_UP,
                             static_cast<std::uint8_t>(VOICE_CAPTURE_ID_FLAG) | VOICE_AUDIO_UP_FILTERED_STEREO_FLAG,
                             0x1234, 3, 0x89abcdef);
    CHECK(header == expected);
    CHECK(voice_frame_size(header.data(), header.size()) == 15);
    CHECK(voice_frame_size(header.data(), header.size() - 1) == 0);
    CHECK(voice_frame_type(header.data()) == VOICE_FRAME_AUDIO_UP);
    CHECK(voice_frame_flags(header.data()) == 0x11);
    CHECK(voice_frame_sequence(header.data()) == 0x1234);
    CHECK(voice_frame_timestamp_ms(header.data()) == 0x89abcdef);
    header[0] = 0;
    CHECK(voice_frame_size(header.data(), header.size()) == 0);
}

HMI_TEST(board_opus_jitter_keeps_the_clean_path_at_its_existing_deadlines)
{
    using hmi::net::detail::OpusJitterBuffer;
    OpusJitterBuffer jitter;
    const auto origin = OpusJitterBuffer::Clock::time_point{} + 1s;
    CHECK(jitter.wait(false) == 60ms);
    CHECK(jitter.wait(true) == 110ms);

    for (std::uint16_t sequence = 0; sequence < 120; ++sequence)
    {
        // The watch sends buffered pre-roll in bursts. Its send timestamps
        // differ from the 20 ms audio clock for these packets.
        const bool preroll = sequence < 20;
        const std::uint32_t sent_ms = preroll ? sequence / 4u : 20u * (sequence - 20u) + 5u;
        const auto arrival = origin + std::chrono::milliseconds(sent_ms) + 12ms +
                             std::chrono::milliseconds(preroll ? 0 : sequence % 3);
        CHECK(jitter.observe(sequence, sent_ms, arrival));
        CHECK(jitter.wait(false) == 60ms);
        CHECK(jitter.wait(true) == 110ms);
    }
    CHECK(jitter.sample_count() >= 100);
    CHECK(jitter.peak_delay_ms() <= 2);
}

HMI_TEST(board_opus_jitter_holds_late_originals_beyond_the_fixed_deadline)
{
    using hmi::net::detail::OpusJitterBuffer;
    const auto origin = OpusJitterBuffer::Clock::time_point{} + 1s;
    const auto exercise = [origin](std::chrono::milliseconds increased_delay) {
        OpusJitterBuffer jitter;
        for (std::uint16_t sequence = 0; sequence < 180; ++sequence)
        {
            const std::uint32_t sent_ms = 20u * sequence;
            const auto delay = sequence < 120 ? 12ms : 12ms + increased_delay;
            CHECK(jitter.observe(sequence, sent_ms, origin + std::chrono::milliseconds(sent_ms) + delay));
        }
        return std::array{jitter.wait(false), jitter.wait(true)};
    };

    const auto [ordinary_80, repair_80] = exercise(80ms);
    CHECK(ordinary_80 > 60ms);
    CHECK(repair_80 >= 110ms);
    const auto [ordinary_180, repair_180] = exercise(180ms);
    CHECK(ordinary_180 >= ordinary_80 && ordinary_180 <= 180ms);
    CHECK(repair_180 > 110ms && repair_180 <= 230ms);

    // These times are measured after a later packet exposes the gap. Count
    // originals that remain eligible when they arrive, without inventing PLC.
    constexpr std::array late_originals{80ms, 105ms, 125ms, 150ms, 175ms, 250ms};
    const auto eligible = [&](std::chrono::milliseconds wait) {
        return std::count_if(late_originals.begin(), late_originals.end(), [wait](auto arrival) { return arrival < wait; });
    };
    CHECK(eligible(110ms) == 2);
    CHECK(eligible(repair_180) > eligible(110ms));
    CHECK(eligible(repair_180) <= 5);

    OpusJitterBuffer next_capture;
    CHECK(next_capture.sample_count() == 0);
    CHECK(next_capture.observe(0, 73, origin + 5s));
    CHECK(next_capture.wait(false) == 60ms);
    CHECK(next_capture.wait(true) == 110ms);
}

HMI_TEST(board_opus_jitter_accepts_one_reordered_original_across_clock_wrap)
{
    using hmi::net::detail::OpusJitterBuffer;
    OpusJitterBuffer jitter;
    constexpr std::uint16_t first_sequence = 0xfff0;
    constexpr std::uint32_t first_sender_ms = 0xffffff00;
    const auto origin = OpusJitterBuffer::Clock::time_point{} + 1s;
    constexpr unsigned skipped_offset = 28;
    for (unsigned offset = 0; offset < 64; ++offset)
    {
        if (offset == skipped_offset) continue;
        const auto sequence = static_cast<std::uint16_t>(first_sequence + offset);
        const std::uint32_t sender_ms = first_sender_ms + 20u * offset;
        CHECK(jitter.observe(sequence, sender_ms, origin + 20ms * offset));
    }
    CHECK(jitter.wait(false) == 60ms);
    CHECK(jitter.peak_delay_ms() == 0);
    CHECK(jitter.sample_count() >= 60);

    const auto count = jitter.sample_count();
    const auto duplicate_sequence = static_cast<std::uint16_t>(first_sequence + 63);
    CHECK(!jitter.observe(duplicate_sequence, first_sender_ms + 20u * 63, origin + 4s));
    CHECK(jitter.sample_count() == count);
    CHECK(jitter.wait(true) == 110ms);

    const auto skipped = static_cast<std::uint16_t>(first_sequence + skipped_offset);
    const auto sent_ms = first_sender_ms + 20u * skipped_offset;
    CHECK(jitter.observe(skipped, sent_ms, origin + 1300ms));
    CHECK(jitter.sample_count() == count + 1);
    CHECK(jitter.peak_delay_ms() == 740);
    CHECK(!jitter.observe(skipped, sent_ms, origin + 1310ms));
    CHECK(!jitter.observe(static_cast<std::uint16_t>(first_sequence - 1), first_sender_ms - 20u, origin + 1320ms));
    CHECK(jitter.sample_count() == count + 1);
    CHECK(jitter.wait(false) <= 180ms && jitter.wait(true) <= 230ms);
}

HMI_TEST(board_quic_datagrams_require_exact_audio_frames_at_the_wire_limit)
{
    constexpr std::size_t maximum = 1100;
    std::array<std::uint8_t, maximum + 1> frame{};
    const auto write = [&](std::uint8_t type, std::size_t total) {
        voice_frame_write_header(frame.data(), type, 0, 0,
                                 static_cast<std::uint16_t>(total - VOICE_FRAME_HEADER_BYTES), 0);
    };

    write(VOICE_FRAME_AUDIO_UP, maximum);
    CHECK(voice_quic_valid_audio_datagram(frame.data(), maximum));
    CHECK(!voice_quic_valid_audio_datagram(frame.data(), maximum - 1));
    CHECK(!voice_quic_valid_audio_datagram(frame.data(), VOICE_FRAME_HEADER_BYTES - 1));

    write(VOICE_FRAME_AUDIO_DOWN, maximum - 1);
    CHECK(voice_quic_valid_audio_datagram(frame.data(), maximum - 1));
    CHECK(!voice_quic_valid_audio_datagram(frame.data(), maximum));

    write(VOICE_FRAME_AUDIO_UP, frame.size());
    CHECK(voice_quic_frame_size(frame.data(), frame.size()) == frame.size());
    CHECK(!voice_quic_valid_audio_datagram(frame.data(), frame.size()));

    write(VOICE_FRAME_CONTROL, maximum);
    CHECK(voice_quic_frame_size(frame.data(), maximum) == maximum);
    CHECK(!voice_quic_valid_audio_datagram(frame.data(), maximum));
}

HMI_TEST(board_ble_link_requires_the_local_relay_endpoint)
{
    hmi::net::AudioLink link;
    std::string error;
    CHECK(!link.open({"192.0.2.10", 5000}, &error));
    CHECK(error.find("127.0.0.1") != std::string::npos);
    CHECK(!link.open({"0.0.0.0", 5000}, &error));
    CHECK(!link.open({"127.0.0.1", 0}, &error));
    CHECK(!link.running());
}

HMI_TEST(board_transcript_result_uses_control_and_truncates_at_a_utf8_boundary)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    hmi::net::Esp32Audio audio;
    using Delivery = hmi::net::Esp32Audio::TranscriptDelivery;
    const bool started = audio.start({"127.0.0.1", board.port}, {}, {}, nullptr);
    CHECK(started);
    if (!started) return;
    const std::string text = "Hello: \xe4\xbd\xa0\xe5\xa5\xbd";
    CHECK(!audio.send_transcript_result(Delivery::Written, {}));
    CHECK(!audio.supports_transcript_results());
    CHECK(!audio.send_transcript_result(Delivery::Written, text, "@assistant.options", true));
    CHECK(audio.send_transcript_result(Delivery::Written, text));
    CHECK(board.receive_control("result:1:" + text));
    CHECK(audio.send_transcript_result(Delivery::Unconfirmed, text));
    CHECK(board.receive_control("result:2:" + text));
    CHECK(audio.send_transcript_result(Delivery::Written, text, "C:\\private\\folder/notepad.exe"));
    CHECK(board.receive_control("result2:1:11:notepad.exe" + text));
    const std::string application(63, 'a');
    CHECK(audio.send_transcript_result(Delivery::Unconfirmed, text, application + "\xe4\xbd\xa0"));
    CHECK(board.receive_control("result2:2:63:" + application + text));
    CHECK(audio.send_transcript_result(Delivery::NotWritten, text, "not\nepad.exe"));
    CHECK(board.receive_control("result:3:" + text));

    const std::string prefix(764, 'a');
    CHECK(audio.send_transcript_result(Delivery::NotWritten, prefix + "\xe4\xbd\xa0\xe5\xa5\xbd"));
    CHECK(board.receive_control("result:3:" + prefix + "..."));
    CHECK(audio.set_asr_processing(true));
    CHECK(board.receive_control("asr:1"));
    CHECK(audio.set_asr_processing(false));
    CHECK(board.receive_control("asr:0"));
}

HMI_TEST(board_transcript_chunks_retry_lost_ack_and_preserve_long_utf8_text)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<bool> advertised{false};
    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port}, {}, [&](const char *data, std::size_t bytes) {
        if (std::string_view(data, bytes) == "tts:0") advertised.store(true);
    }, nullptr);
    CHECK(started);
    if (!started) return;
    CHECK(board.receive_hello());
    constexpr std::array<std::uint8_t, 5> heartbeat{'t', 't', 's', ':', '0'};
    board.send(FrameType::Control, 0x20, 0, heartbeat);
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!advertised.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    CHECK(advertised.load());
    if (!advertised.load()) return;
    CHECK(audio.supports_transcript_results());

    std::string text(767, 'x');
    text.append("\xe4\xbd\xa0"); // This character straddles a chunk boundary.
    text.resize(32764, 'x');
    const auto expected = text + "...";
    text.append("\xe4\xbd\xa0\xe5\xa5\xbd"); // This character straddles the truncation boundary.
    using Delivery = hmi::net::Esp32Audio::TranscriptDelivery;
    CHECK(!audio.send_transcript_result(Delivery::Written, text, "@assistant.options", true));
    CHECK(audio.send_transcript_result(Delivery::Written, text, "C:\\private\\notepad.exe"));
    constexpr std::string_view prefix = "result3:";
    std::string first;
    CHECK(board.receive_control(prefix, &first) && first.size() > prefix.size() + 8);
    if (first.size() <= prefix.size() + 8) return;
    const std::string_view id_bytes(first.data() + prefix.size(), 8);
    std::uint64_t id = 0;
    for (unsigned i = 0; i < 8; ++i)
        id |= static_cast<std::uint64_t>(static_cast<unsigned char>(id_bytes[i])) << (8 * i);
    CHECK(id != 0);
    const std::string ack = "result_ack3:" + std::to_string(id) + ":";

    for (std::size_t offset = 0; offset < expected.size(); offset += 768)
    {
        const auto count = std::min<std::size_t>(768, expected.size() - offset);
        const std::string_view app = offset == 0 ? "notepad.exe" : "";
        const std::array<char, 6> header{
            static_cast<char>(expected.size()), static_cast<char>(expected.size() >> 8),
            static_cast<char>(offset), static_cast<char>(offset >> 8), 1, static_cast<char>(app.size())};
        std::string packet(prefix);
        packet.append(id_bytes).append(header.data(), header.size()).append(app).append(expected, offset, count);
        const bool received = offset == 0 ? first == packet : board.receive_control(packet);
        CHECK(received);
        if (!received) return;
        if (offset == 0)
        {
            // ACKing a different offset cannot allow the next block to proceed.
            board.control(ack + "1");
            CHECK(board.receive_control(packet));
        }
        board.control(ack + std::to_string(offset + count));
    }
}

HMI_TEST(board_assistant_results_confirm_the_final_chunk_and_fail_on_missing_ack)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (!board.port) return;
    using Delivery = hmi::net::Esp32Audio::TranscriptDelivery;
    hmi::net::Esp32Audio audio;
    std::atomic<bool> advertised{false};
    std::atomic<unsigned> accepted_acks{0};
    const bool started = audio.start({"127.0.0.1", board.port}, {}, [&](const char *data, std::size_t bytes) {
        const std::string_view command(data, bytes);
        if (command == "tts:0") advertised.store(true);
        if (command.starts_with("result_ack3:")) ++accepted_acks;
    }, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;
    constexpr std::array<std::uint8_t, 5> heartbeat{'t', 't', 's', ':', '0'};
    board.send(FrameType::Control, 0x60, 0, heartbeat);
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!advertised.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    CHECK(advertised.load());
    if (!advertised.load()) return;
    CHECK(audio.set_assistant_ready(true));
    CHECK(board.receive_control("assistant_ready:2"));
    CHECK(!audio.supports_online_assistant());
    CHECK(audio.set_assistant_ready(true, true));
    CHECK(board.receive_control("assistant_ready:0"));
    CHECK(audio.acknowledge_assistant_control(15, true));
    CHECK(board.receive_control("assistant_ack2:15:1"));

    const auto current = [] { return true; };
    CHECK(!audio.send_assistant_draft("draft", current));
    board.control("assistant_streaming:1");
    const auto streaming_deadline = std::chrono::steady_clock::now() + 1s;
    bool draft_queued = false;
    while (std::chrono::steady_clock::now() < streaming_deadline)
    {
        draft_queued = audio.send_assistant_draft("draft", current);
        if (draft_queued) break;
        std::this_thread::sleep_for(1ms);
    }
    CHECK(draft_queued);
    if (!draft_queued) return;
    std::string packet;
    const auto result_id = [](std::string_view payload) {
        std::uint64_t id = 0;
        for (unsigned i = 0; i < 8; ++i)
            id |= static_cast<std::uint64_t>(static_cast<unsigned char>(payload[8 + i])) << (8 * i);
        return id;
    };
    const bool got_draft = board.receive_control("result3:", &packet);
    CHECK(got_draft && packet.size() >= 22 && std::string_view(packet).substr(22) == "@assistant.partialdraft");
    if (!got_draft || packet.size() < 22) return;
    board.control("result_ack3:" + std::to_string(result_id(packet)) + ":5");

    const auto send = [&] {
        return audio.send_confirmed_transcript_result(Delivery::Written, "answer", "@assistant", current);
    };
    auto missing = std::async(std::launch::async, send);
    for (unsigned i = 0; i < 4; ++i) CHECK(board.receive_control("result3:", &packet));
    CHECK(!missing.get());

    auto delivered = std::async(std::launch::async, send);
    const bool got_chunk = board.receive_control("result3:", &packet);
    CHECK(got_chunk && packet.size() >= 22);
    if (!got_chunk || packet.size() < 22) return;
    CHECK(delivered.wait_for(0ms) == std::future_status::timeout);
    const auto ack = "result_ack3:" + std::to_string(result_id(packet)) + ":";
    board.control("result_ack3:0:6");
    board.control(ack + "bad");
    board.control(ack + "5");
    board.control(ack + "6");
    board.control(ack + "6");
    CHECK(delivered.get());
    advertised.store(false);
    board.control("tts:0");
    const auto ack_deadline = std::chrono::steady_clock::now() + 1s;
    while (!advertised.load() && std::chrono::steady_clock::now() < ack_deadline) std::this_thread::sleep_for(1ms);
    CHECK(advertised.load() && accepted_acks.load() == 2);
}

HMI_TEST(board_online_assistant_requires_explicit_capability_and_keeps_capture_ids)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (!board.port) return;
    hmi::net::Esp32Audio audio;
    std::atomic<bool> advertised{false};
    std::atomic<unsigned> starts{0};
    const bool started = audio.start({"127.0.0.1", board.port}, {}, [&](const char *data, std::size_t bytes) {
        const std::string_view command(data, bytes);
        if (command == "tts:0") advertised.store(true);
        if (command == "online_assistant_start:47")
        {
            ++starts;
            audio.reply_vad_capture(47, true);
        }
    }, nullptr);
    CHECK(started);
    if (!started || !board.receive_hello()) return;
    constexpr std::array<std::uint8_t, 5> heartbeat{'t', 't', 's', ':', '0'};
    board.send(FrameType::Control, 0xe0, 0, heartbeat);
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!advertised.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
    CHECK(advertised.load());
    CHECK(audio.supports_online_assistant());
    CHECK(audio.set_assistant_ready(true, true));
    CHECK(board.receive_control("assistant_ready:3"));
    board.control("online_assistant_start:47");
    CHECK(board.receive_control("vad_capture_start:47"));
    CHECK(starts.load() == 1);
}

HMI_TEST(board_uplink_counts_gaps_at_each_capture_boundary_and_preserves_legacy_frames)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<unsigned> endings = 0;
    std::atomic<std::size_t> samples = 0;
    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            const std::string_view command(message, size);
            if (command == "ptt_up" || command.starts_with("vad_end:")) ++endings;
        }, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    auto wait_for_end = [&](unsigned capture) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (endings.load() < capture && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(2ms);
        CHECK(endings.load() == capture);
    };

    const std::array<std::uint8_t, 3> silence{0xf8, 0xff, 0xfe};
    const std::array<std::uint8_t, 1> wrong_duration{0};
    const std::array<std::uint8_t, 4> status{5, 0, 7, 0};
    board.control("vad_audio_repair:1"); // An unnegotiated peer cannot enable Wi-Fi repair.
    board.control("vad_start:17");
    board.send(FrameType::AudioUp, 0x06, 0, silence, 0x123);
    board.control("tts:0"); // The control sequence does not count as an audio frame.
    board.send(FrameType::AudioUp, 0x06, 2, silence, 0);
    board.send(FrameType::AudioUp, 0x02, 2, silence);
    board.send(FrameType::AudioUp, 0x02, 1, silence);
    board.send(FrameType::AudioUp, 0x02, 3, wrong_duration);
    board.send(FrameType::Status, 0x02, 0, status);
    board.send(FrameType::Status, 0x02, 0, status);
    board.control("vad_end:17");
    wait_for_end(1);
    const auto indexed = audio.capture_statistics();
    CHECK(indexed.indexed && indexed.have_final_status);
    CHECK(indexed.frames_offered == 5);
    CHECK(indexed.frames_received == 3 && indexed.frames_missing == 2);
    CHECK(indexed.decode_errors == 1 && indexed.dma_overflows == 7);
    CHECK(indexed.frames_concealed == 3 && indexed.late_or_duplicate == 2);
    CHECK(indexed.frames_fec_decode_output == 0 && indexed.frames_plc_concealed == 3);
    CHECK(indexed.frames_reordered == 0 && indexed.reorder_timeouts == 0);
    CHECK(indexed.repair_requests == 0 && indexed.frames_retransmitted == 0);
    CHECK(indexed.first_frame_age_ms == 0x123u);
    CHECK(indexed.stereo_samples == 2 * 320);
    CHECK(samples.load() == 5 * 320);

    board.control("ptt_down");
    board.send(FrameType::AudioUp, 0, 99, silence);
    board.send(FrameType::AudioUp, 0, 121, silence);
    board.send(FrameType::Status, 0, 122, status);
    board.control("ptt_up");
    wait_for_end(2);
    const auto legacy = audio.capture_statistics();
    CHECK(!legacy.indexed && !legacy.have_final_status);
    CHECK(legacy.frames_offered == 0);
    CHECK(!audio.statistics().quic);
    CHECK(legacy.frames_received == 2 && legacy.frames_missing == 0 && legacy.frames_concealed == 0);
    CHECK(!legacy.first_frame_age_ms);
    CHECK(legacy.stereo_samples == 2 * 320);
    CHECK(samples.load() == 7 * 320);

    board.control("vad_start:18");
    board.send(FrameType::AudioUp, 0x06, 0, silence, 3201);
    const std::array<std::uint16_t, 3> wrapping_indexes{0x8000, 0xffff, 0};
    for (std::uint16_t sequence : wrapping_indexes)
        board.send(FrameType::AudioUp, 0x06, sequence, silence, 0);
    const std::array<std::uint8_t, 4> wrapped_status{1, 0, 0, 0};
    board.send(FrameType::Status, 0x02, 0, wrapped_status);
    board.control("vad_end:18");
    wait_for_end(3);
    const auto wrapped = audio.capture_statistics();
    CHECK(wrapped.indexed && wrapped.have_final_status);
    CHECK(wrapped.frames_received == 4 && wrapped.frames_missing == 65533);
    CHECK(wrapped.frames_concealed == 0 && samples.load() == 11 * 320);
    CHECK(!wrapped.first_frame_age_ms);

    board.control("vad_start:19");
    board.send(FrameType::AudioUp, 0x06, 0, silence, 0);
    board.send(FrameType::Status, 0x02, 0, wrapped_status);
    board.control("vad_end:19");
    wait_for_end(4);
    CHECK(audio.capture_statistics().first_frame_age_ms == 0u);
}

HMI_TEST(board_wifi_retries_start_and_acknowledges_end_without_replaying_capture)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<unsigned> grants = 0;
    std::atomic<unsigned> endings = 0;
    std::atomic<std::size_t> samples = 0;
    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            const std::string_view command(message, size);
            if (command == "assistant_start:1" && audio.reply_vad_capture(1, true)) ++grants;
            else if (command == "vad_end:1" || command == "vad_end:2") ++endings;
        }, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    const std::array<std::uint8_t, 3> silence{0xf8, 0xff, 0xfe};
    const std::array<std::uint8_t, 8> report1{3, 0, 0, 0, 1, 0, 0, 0};
    const std::array<std::uint8_t, 8> report2{1, 0, 0, 0, 2, 0, 0, 0};
    CHECK(!audio.retry_indexed_vad_grant(1).has_value());
    CHECK(audio.set_assistant_ready(true));
    CHECK(board.receive_control("assistant_ready:1"));
    // An Assistant onset also carries the capability if the initial Hello was lost.
    constexpr std::string_view begin = "assistant_start:1";
    board.send(FrameType::Control, 0x10, 0,
               {reinterpret_cast<const std::uint8_t *>(begin.data()), begin.size()});
    CHECK(board.receive_control("vad_capture_start2:1"));
    CHECK(audio.retry_indexed_vad_grant(1) == true);
    CHECK(board.receive_control("vad_capture_start2:1"));
    board.control("barge_start:99");
    CHECK(board.receive_control("vad_capture_reject:99"));
    board.send(FrameType::AudioUp, 0x06, 0, silence, 2500);
    CHECK(board.receive_control("vad_audio_ack:1"));
    // Simulate losing the first grant and retrying while a capture is active.
    board.control(begin);
    CHECK(board.receive_control("vad_capture_start2:1"));
    board.send(FrameType::AudioUp, 0x02, 2, silence);
    board.send(FrameType::Status, 0x12, 0, report1);
    // A late datagram still counts if the reported tail is waiting for it.
    board.send(FrameType::AudioUp, 0x02, 1, silence);
    CHECK(board.receive_control("vad_end_ack:1"));
    const auto reordered = audio.capture_statistics();
    CHECK(reordered.first_frame_age_ms == 2500u);
    CHECK(reordered.frames_received == 3 && reordered.frames_missing == 0 && reordered.frames_reordered == 1);
    // When an end acknowledgement is lost the report is safe to resend.
    board.send(FrameType::Status, 0x12, 0, report1);
    CHECK(board.receive_control("vad_end_ack:1"));

    board.control(begin); // A delayed start for the finished clip.
    board.control("assistant_barge_start:2");
    board.send(FrameType::AudioUp, 0x02, 0, silence);
    // The prior report still needs an acknowledgement, without closing clip 2.
    board.send(FrameType::Status, 0x12, 0, report1);
    CHECK(board.receive_control("vad_end_ack:1"));
    CHECK(endings.load() == 1);
    board.send(FrameType::Status, 0x12, 0, report2);
    CHECK(board.receive_control("vad_end_ack:2"));
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (endings.load() < 2 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(2ms);
    CHECK(endings.load() == 2);
    CHECK(grants.load() == 2);
    CHECK(samples.load() == 4 * 320);
    const auto stats = audio.capture_statistics();
    CHECK(stats.have_final_status && stats.frames_received == 1 && stats.frames_missing == 0);
}

HMI_TEST(board_wifi_reconnects_after_endpoint_outage_and_discards_stale_uplink)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    constexpr std::string_view diagnostics = "wifi_diag:uptime_ms=1000";
    std::atomic<unsigned> handshakes = 0;
    std::atomic<unsigned> reports = 0;
    std::atomic<std::size_t> samples = 0;
    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port, 200},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *text, std::size_t size) {
            const std::string_view command(text, size);
            if (command == "link_ready") ++handshakes;
            else if (command == "vad_start:77") audio.reply_vad_capture(77, true);
            else if (command == "vad_start:3") audio.reply_vad_capture(3, true);
            else if (command == diagnostics) ++reports;
        }, nullptr);
    CHECK(started);
    if (!started) return;
    CHECK(board.receive_hello());
    CHECK(board.receive_control("ping"));
    board.send(FrameType::Hello, 0x10, 0, {});
    board.control("vad_start:77");
    const bool first_grant = board.receive_control("vad_capture_start2:77");
    CHECK(first_grant);
    if (!first_grant) return;

    const std::array<std::uint8_t, 3> silence{0xf8, 0xff, 0xfe};
    board.send(FrameType::AudioUp, 0x02, 0, silence);
    CHECK(board.receive_control("vad_audio_ack:77"));
    CHECK(samples.load() == 320);

    // Close the endpoint before sending the finish report, then bind it again.
    board.disconnect();
    std::this_thread::sleep_for(450ms);
    const bool reopened = board.reconnect();
    CHECK(reopened);
    if (!reopened) return;
    CHECK(board.receive_control("ping"));
    CHECK(audio.running());

    board.send(FrameType::Hello, 0x10, 0, {});
    board.send(FrameType::AudioUp, 0x02, 1, silence); // Late frame from the interrupted capture.
    board.control(diagnostics);
    board.control("vad_start:3");
    CHECK(board.receive_control("vad_capture_start2:3"));
    CHECK(handshakes.load() == 2 && reports.load() == 1);
    CHECK(samples.load() == 320);
    CHECK(audio.request_wifi_diagnostics());
    CHECK(board.receive_control("wifi_diag_request"));

    const std::array<std::uint8_t, 8> report{1, 0, 0, 0, 3, 0, 0, 0};
    board.send(FrameType::AudioUp, 0x02, 0, silence);
    board.send(FrameType::Status, 0x12, 0, report);
    CHECK(board.receive_control("vad_end_ack:3"));
    const auto stats = audio.capture_statistics();
    CHECK(samples.load() == 640 && stats.frames_received == 1 && stats.frames_missing == 0 && stats.have_final_status);
}

HMI_TEST(board_wifi_reorder_deadline_closes_report_when_the_tail_is_missing)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<std::size_t> samples = 0;
    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            if (std::string_view(message, size) == "vad_start:32") audio.reply_vad_capture(32, true);
        }, nullptr);
    CHECK(started);
    if (!started || !board.receive_hello()) return;

    constexpr std::string_view begin = "vad_start:32";
    board.send(FrameType::Control, 0x10, 0,
               {reinterpret_cast<const std::uint8_t *>(begin.data()), begin.size()});
    CHECK(board.receive_control("vad_capture_start2:32"));
    const std::array<std::uint8_t, 3> silence{0xf8, 0xff, 0xfe};
    board.send(FrameType::AudioUp, 0x02, 0, silence);
    CHECK(board.receive_control("vad_audio_ack:32"));
    board.send(FrameType::AudioUp, 0x02, 2, silence);
    board.send(FrameType::AudioUp, 0x02, 2, silence);
    const std::array<std::uint8_t, 8> report{4, 0, 1, 0, 32, 0, 0, 0};
    board.send(FrameType::Status, 0x12, 0, report);
    CHECK(board.receive_control("vad_end_ack:32"));

    const auto stats = audio.capture_statistics();
    CHECK(stats.have_final_status && stats.frames_received == 2 && stats.frames_missing == 2);
    CHECK(stats.late_or_duplicate == 1 && stats.reorder_timeouts >= 1 && stats.dma_overflows == 1);
    CHECK(stats.frames_fec_decode_output == 0 && stats.frames_plc_concealed == 2);
    CHECK(samples.load() == 4 * 320);
}

HMI_TEST(board_wifi_repair_recovers_two_batch_burst_and_report_tail)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<std::size_t> samples = 0;
    constexpr std::string_view advance_clock = "advance_fixture_clock";
    auto now = std::chrono::steady_clock::time_point{};
    hmi::net::Esp32Audio audio([&] { return now; });
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            const std::string_view command(message, size);
            if (command == "vad_start:34") audio.reply_vad_capture(34, true);
            if (command == advance_clock) now += 21ms;
        }, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    board.send(FrameType::Hello, 0x10, 0, {});
    board.control("vad_audio_repair:1");
    board.control("vad_start:34");
    CHECK(board.receive_control("vad_capture_start2:34"));
    const std::array<std::uint8_t, 3> silence{0xf8, 0xff, 0xfe};
    board.send(FrameType::AudioUp, 0x02, 0, silence);
    CHECK(board.receive_control("vad_audio_ack:34"));
    board.send(FrameType::AudioUp, 0x02, 26, silence);
    // Advance the receive clock after the gap packet, past the NACK grace.
    board.control(advance_clock);
    const bool prefix_requested = board.receive_control("vad_audio_nack:34:1:24");
    CHECK(prefix_requested);
    if (!prefix_requested) return;
    board.send(FrameType::AudioUp, 0x82, 25, silence); // The suffix has not been requested yet.
    for (std::uint16_t sequence = 1; sequence <= 24; ++sequence)
        board.send(FrameType::AudioUp, 0x82, sequence, silence);
    const bool suffix_requested = board.receive_control("vad_audio_nack:34:25:1");
    CHECK(suffix_requested);
    if (!suffix_requested)
    {
        const auto stats = audio.capture_statistics();
        std::fprintf(stderr, "Repair burst: received=%" PRIu64 " replayed=%" PRIu64 " missing=%" PRIu64
                     " late=%" PRIu64 " timeouts=%" PRIu64 " requests=%" PRIu64 "\n",
                     stats.frames_received, stats.frames_retransmitted, stats.frames_missing,
                     stats.late_or_duplicate, stats.reorder_timeouts, stats.repair_requests);
        return;
    }
    board.send(FrameType::AudioUp, 0x82, 25, silence);

    const std::array<std::uint8_t, 8> report{28, 0, 0, 0, 34, 0, 0, 0};
    board.send(FrameType::Status, 0x12, 0, report);
    board.control(advance_clock);
    CHECK(board.receive_control("vad_audio_nack:34:27:1"));
    board.send(FrameType::AudioUp, 0x82, 27, silence);
    CHECK(board.receive_control("vad_end_ack:34"));

    const auto stats = audio.capture_statistics();
    CHECK(stats.have_final_status && stats.frames_received == 28 && stats.frames_missing == 0);
    CHECK(stats.frames_retransmitted == 26 && stats.repair_requests >= 3 && stats.repair_requests <= 6);
    CHECK(stats.frames_reordered == 1 && stats.reorder_timeouts == 0 && stats.late_or_duplicate == 1);
    CHECK(samples.load() == 28 * 320);
}

HMI_TEST(board_wifi_full_reorder_queue_preserves_the_incoming_opus_frame)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<std::size_t> samples = 0;
    hmi::net::Esp32Audio audio([] { return std::chrono::steady_clock::time_point{}; });
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            if (std::string_view(message, size) == "vad_start:35") audio.reply_vad_capture(35, true);
        }, nullptr);
    CHECK(started);
    if (!started || !board.receive_hello()) return;

    board.send(FrameType::Hello, 0x10, 0, {});
    board.control("vad_audio_repair:1");
    board.control("vad_start:35");
    CHECK(board.receive_control("vad_capture_start2:35"));
    const std::array<std::uint8_t, 3> silence{0xf8, 0xff, 0xfe};
    board.send(FrameType::AudioUp, 0x02, 0, silence);
    CHECK(board.receive_control("vad_audio_ack:35"));

    // Fill the 24 pending slots, then deliver sequence 2 before sequence 1.
    for (std::uint16_t sequence = 3; sequence <= 26; ++sequence)
        board.send(FrameType::AudioUp, 0x02, sequence, silence);
    board.send(FrameType::AudioUp, 0x02, 2, silence);
    const std::array<std::uint8_t, 8> report{27, 0, 0, 0, 35, 0, 0, 0};
    board.send(FrameType::Status, 0x12, 0, report);
    CHECK(board.receive_control("vad_end_ack:35"));

    const auto stats = audio.capture_statistics();
    CHECK(stats.have_final_status && stats.frames_offered == 27 && stats.frames_received == 26);
    CHECK(stats.frames_missing == 1 && stats.frames_plc_concealed == 1 && stats.frames_unrecovered == 0);
    CHECK(stats.late_or_duplicate == 0 && samples.load() == 27 * 320);
}

HMI_TEST(board_wifi_repair_preserves_stereo_samples_and_positions)
{
    constexpr int input_rate = 48000;
    constexpr int input_frames = 960;
    constexpr int output_frames = 320;
    constexpr std::uint8_t raw = 0x08;
    constexpr std::uint8_t replay = 0x80;
    std::array<std::vector<std::uint8_t>, 8> packets;
    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(input_rate, 2, OPUS_APPLICATION_VOIP, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_FORCE_CHANNELS(2)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(48000)) == OPUS_OK);
    for (std::size_t packet = 0; packet < packets.size(); ++packet)
    {
        std::array<float, input_frames * 2> input{};
        const double envelope = 0.1 + 0.03 * static_cast<double>(packet);
        for (int frame = 0; frame < input_frames; ++frame)
        {
            const double phase = 2.0 * std::numbers::pi * frame / input_rate;
            input[2 * frame] = static_cast<float>(envelope * std::sin(650.0 * phase));
            input[2 * frame + 1] = static_cast<float>(envelope * std::cos(850.0 * phase));
        }
        std::array<std::uint8_t, 512> buffer{};
        const auto size = opus_encode_float(encoder.get(), input.data(), input_frames, buffer.data(),
                                            static_cast<opus_int32>(buffer.size()));
        CHECK(size > 0);
        if (size <= 0) return;
        packets[packet].assign(buffer.begin(), buffer.begin() + size);
    }

    auto capture = [&](bool impaired) {
        std::vector<float> mono;
        std::vector<float> stereo;
        std::vector<std::int64_t> positions;
        LoopbackBoard board;
        hmi::net::Esp32Audio audio;
        CHECK(audio.set_direction_diagnostics(impaired));
        hmi::net::AudioLinkConfig config{"127.0.0.1", board.port};
        config.quic_adaptive_opus_jitter = true;
        const bool started = board.port != 0 && audio.start_with_stereo(config,
            [&](const float *samples, const float *interleaved, std::size_t frames, std::int64_t position) {
                positions.push_back(position);
                mono.insert(mono.end(), samples, samples + frames);
                stereo.insert(stereo.end(), interleaved, interleaved + frames * 2);
            }, [&](const char *command, std::size_t size) {
                if (std::string_view(command, size) == "vad_start:37") audio.reply_vad_capture(37, true);
            }, nullptr);
        const bool reached = started && board.receive_hello();
        CHECK(reached);
        if (!reached) return std::pair<std::vector<float>, std::vector<float>>{};
        board.send(FrameType::Hello, 0x10, 0, {});
        board.control("vad_audio_repair:1");
        board.control("vad_start:37", kScopedCapture, 37);
        const bool granted = board.receive_control("vad_capture_start2:37");
        CHECK(granted);
        if (!granted) return std::pair<std::vector<float>, std::vector<float>>{};
        auto send = [&](std::uint16_t sequence, std::uint8_t flags = 0) {
            board.scoped_audio(37, sequence, packets[sequence], static_cast<std::uint8_t>(raw | flags));
        };
        constexpr std::array<std::uint8_t, 8> report{8, 0, 0, 0, 37, 0, 0, 0};
        if (impaired)
        {
            send(0);
            send(5);
            send(4); // Arrives before any retransmission of the preceding three lost frames.
            const bool burst_requested = board.receive_control("vad_audio_nack:37:1:3");
            CHECK(burst_requested);
            if (!burst_requested) return std::pair<std::vector<float>, std::vector<float>>{};
            for (std::uint16_t i = 1; i <= 3; ++i) send(i, replay);
            send(6);
            board.send(FrameType::Status, 0x12, 0, report);
            const bool tail_requested = board.receive_control("vad_audio_nack:37:7:1");
            CHECK(tail_requested);
            if (!tail_requested) return std::pair<std::vector<float>, std::vector<float>>{};
            send(7, replay);
        }
        else
        {
            for (std::uint16_t i = 0; i < packets.size(); ++i) send(i);
            board.send(FrameType::Status, 0x12, 0, report);
        }
        CHECK(board.receive_control("vad_end_ack:37"));
        audio.stop(); // Join the audio callback before reading its output.
        const auto stats = audio.capture_statistics();
        CHECK(stats.have_final_status && stats.frames_received == packets.size() && stats.frames_missing == 0);
        CHECK(stats.frames_offered == packets.size());
        CHECK(stats.frames_retransmitted == (impaired ? 4u : 0u) && stats.frames_concealed == 0);
        CHECK(stats.decode_errors == 0 && stats.frames_unrecovered == 0);
        CHECK(stats.adaptive_jitter_samples == 0 && stats.adaptive_jitter_wait_max_ms == 0);
        CHECK(stats.raw_stereo_coded_samples == packets.size() * output_frames);
        CHECK(mono.size() == packets.size() * output_frames);
        CHECK(stereo.size() == packets.size() * output_frames * 2);
        CHECK(positions.size() == packets.size());
        for (std::size_t i = 0; i < positions.size(); ++i)
            CHECK(positions[i] == static_cast<std::int64_t>(i * output_frames));
        return std::pair{std::move(mono), std::move(stereo)};
    };

    const auto baseline = capture(false);
    const auto repaired = capture(true);
    CHECK(!baseline.first.empty() && !baseline.second.empty() && baseline == repaired);
}

HMI_TEST(board_scoped_uplink_rejects_old_live_and_repaired_audio_before_reorder)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<std::size_t> samples = 0;
    std::atomic<unsigned> endings = 0;
    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            const std::string_view command(message, size);
            if (command == "vad_start:35") audio.reply_vad_capture(35, true);
            if (command == "vad_start:36") audio.reply_vad_capture(36, true);
            if (command.starts_with("vad_end:")) ++endings;
        }, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    const std::array<std::uint8_t, 3> opus{0xf8, 0xff, 0xfe};
    const std::array<std::uint8_t, 8> first_report{1, 0, 0, 0, 35, 0, 0, 0};
    const std::array<std::uint8_t, 8> next_report{3, 0, 0, 0, 36, 0, 0, 0};
    board.send(FrameType::Hello, 0x10, 0, {});
    board.control("vad_audio_repair:1");
    board.control("vad_start:35", kScopedCapture, 35);
    CHECK(board.receive_control("vad_capture_start2:35"));
    board.scoped_audio(35, 0, opus);
    board.send(FrameType::Status, 0x12, 0, first_report);
    CHECK(board.receive_control("vad_end_ack:35"));

    board.control("vad_start:36", kScopedCapture, 36);
    CHECK(board.receive_control("vad_capture_start2:36"));
    board.send(FrameType::AudioUp, 0x02, 0, opus); // Untagged packet during the scoped capture.
    board.scoped_audio(35, 0, opus); // A delayed packet with the next capture's sequence.
    board.scoped_audio(36, 0, opus, 0x04, 137);
    CHECK(board.receive_control("vad_audio_ack:36"));
    board.scoped_audio(36, 2, opus);
    CHECK(board.receive_control("vad_audio_nack:36:1:1"));
    board.scoped_audio(35, 1, opus, 0x80); // Even a requested sequence must match the capture.
    board.scoped_audio(35, 1, opus);
    board.control("vad_end:35", kScopedCapture, 35);
    board.scoped_audio(36, 1, opus, 0x80);
    board.send(FrameType::Status, 0x12, 0, next_report);
    CHECK(board.receive_control("vad_end_ack:36"));

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (endings.load() < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
    const auto stats = audio.capture_statistics();
    CHECK(endings.load() == 2);
    CHECK(stats.have_final_status && stats.frames_received == 3 && stats.frames_missing == 0);
    CHECK(stats.frames_retransmitted == 1 && stats.frames_reordered == 1);
    CHECK(stats.late_or_duplicate == 4 && stats.first_frame_age_ms == 137);
    CHECK(samples.load() == 4 * 320);
}

HMI_TEST(board_pcm16_parts_assemble_in_order_without_overwriting_a_duplicate)
{
    using hmi::net::detail::Pcm16UplinkFrame;
    std::array<std::uint8_t, VOICE_PCM16_UP_FRAME_BYTES> frame{};
    std::array<std::uint8_t, VOICE_PCM16_UP_PART_INDEX_BYTES + VOICE_PCM16_UP_PART_BYTES> part{};
    Pcm16UplinkFrame assembler;
    CHECK(!assembler.append(frame, std::span(part).first(part.size() - 1)));
    part.front() = VOICE_PCM16_UP_PARTS;
    CHECK(!assembler.append(frame, part));
    for (const auto index : std::array<std::uint8_t, 4>{2, 0, 3, 1})
    {
        part.fill(index + 1);
        part.front() = index;
        CHECK(assembler.append(frame, part));
        CHECK(assembler.complete() == (index == 1));
        part.back() = 255;
        CHECK(!assembler.append(frame, part));
    }
    for (std::size_t i = 0; i < frame.size(); ++i)
        CHECK(frame[i] == i / VOICE_PCM16_UP_PART_BYTES + 1);
}

HMI_TEST(board_ble_never_requests_or_accepts_pcm16_uplink)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    hmi::net::AudioLinkConfig config;
    config.port = board.port;
    config.quic_pcm16_uplink = true;
    hmi::net::Esp32Audio audio;
    std::atomic<std::size_t> samples = 0;
    std::atomic<unsigned> probe_calls = 0;
    std::atomic<unsigned> starts = 0;
    std::atomic<bool> ended = false;
    CHECK(audio.set_uplink_probe_sink([&](const float *, std::size_t frames) {
        CHECK(frames == 960);
        ++probe_calls;
    }));
    const bool started = audio.start(config,
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            const std::string_view command(message, size);
            if (command == "ptt_down") ++starts;
            if (command == "ptt_up") ended.store(true);
        }, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;
    std::uint8_t ping_flags = 0;
    CHECK(board.receive_control("ping", nullptr, &ping_flags));
    CHECK((ping_flags & VOICE_PING_PCM16_UP_FLAG) == 0);

    const std::array<std::uint8_t, 3> opus{0xf8, 0xff, 0xfe};
    const std::array<std::uint8_t, VOICE_PCM16_UP_PART_INDEX_BYTES + VOICE_PCM16_UP_PART_BYTES> part{};
    constexpr auto pcm_flags = static_cast<std::uint8_t>(VOICE_AUDIO_UP_PCM16_FLAG) | VOICE_AUDIO_UP_FILTERED_STEREO_FLAG;
    board.control("ptt_down", kScopedCapture | VOICE_CAPTURE_PCM16_FLAG, 42);
    board.scoped_audio(42, 0, part, pcm_flags);
    board.control("ptt_down", kScopedCapture, 42);
    board.scoped_audio(42, 0, part, pcm_flags);
    board.scoped_audio(42, 0, opus);
    const std::array<std::uint8_t, 4> delivery{1, 0, 0, 0};
    board.send(FrameType::Status, kScopedCapture | 0x02, 0, delivery, 42);
    board.control("ptt_up", kScopedCapture, 42);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ended.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
    const auto stats = audio.capture_statistics();
    CHECK(ended.load() && starts.load() == 1 && samples.load() == 320);
    CHECK(probe_calls.load() == 1); // The incomplete PCM16 parts never reach the probe.
    CHECK(stats.have_final_status && stats.frames_received == 1 && stats.frames_missing == 0);
    CHECK(!stats.pcm16_uplink && stats.decode_errors == 1);
}

HMI_TEST(board_scoped_manual_start_settles_old_tail_and_ignores_delayed_status_and_end)
{
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<std::size_t> samples = 0;
    std::atomic<unsigned> endings = 0;
    std::atomic<unsigned> unexpected_controls = 0;
    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            const std::string_view command(message, size);
            if (command == "vad_start:4294967295") audio.reply_vad_capture(0xffffffffu, true);
            if (command == "vad_end:4294967295" || command == "ptt_up") ++endings;
            if (command == "capture_begin" || command == "ptt_down") ++unexpected_controls;
        }, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    constexpr std::uint32_t first_id = 0xffffffffu;
    const std::array<std::uint8_t, 3> opus{0xf8, 0xff, 0xfe};
    const std::array<std::uint8_t, 8> prior_report{2, 0, 0, 0, 0xff, 0xff, 0xff, 0xff};
    const std::array<std::uint8_t, 4> late_status{3, 0, 7, 0};
    const std::array<std::uint8_t, 4> sent_status{2, 0, 1, 0};
    board.send(FrameType::Hello, 0x10, 0, {});
    board.control("vad_start:4294967295", kScopedCapture, first_id);
    CHECK(board.receive_control("vad_capture_start2:4294967295"));
    board.scoped_audio(first_id, 0, opus);
    board.send(FrameType::Status, 0x12, 0, prior_report);
    board.control("capture_begin", kScopedCapture, 0); // A one-shot host capture after the ID wraps.
    CHECK(board.receive_control("vad_end_ack:4294967295"));

    board.control("ptt_down", kScopedCapture, first_id);
    board.scoped_audio(0, 0, opus);
    board.scoped_audio(first_id, 1, opus);
    board.send(FrameType::Status, kScopedCapture | 0x02, 0, late_status, first_id);
    board.control("ptt_up", kScopedCapture, first_id);
    board.send(FrameType::Status, 0x02, 0, late_status);
    board.control("ptt_up");
    board.scoped_audio(0, 1, opus);
    board.send(FrameType::Status, kScopedCapture | 0x02, 0, sent_status, 0);
    board.control("ptt_up", kScopedCapture, 0);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (endings.load() < 2 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
    const auto stats = audio.capture_statistics();
    CHECK(endings.load() == 2 && unexpected_controls.load() == 0);
    CHECK(stats.have_final_status && stats.frames_received == 2 && stats.frames_missing == 0);
    CHECK(stats.dma_overflows == 1 && stats.late_or_duplicate == 1);
    CHECK(samples.load() == 4 * 320); // The first turn had one concealed frame.
}

HMI_TEST(board_quic_manual_opus_waits_for_late_tail_and_respects_its_deadline)
{
    using hmi::net::Esp32Audio;
    using hmi::net::Esp32AudioTestAccess;
    using hmi::net::FrameHeader;
    auto now = std::chrono::steady_clock::time_point{};
    Esp32Audio audio([&] { return now; });
    hmi::net::AudioLinkConfig config;
    config.quic = true;
    const bool initialized = Esp32AudioTestAccess::initialize(audio, config);
    CHECK(initialized);
    if (!initialized) return;

    std::vector<std::int64_t> positions;
    unsigned endings = 0;
    const Esp32Audio::StereoMicSink mic = [&](const float *, const float *, std::size_t frames, std::int64_t start) {
        CHECK(frames == 320);
        positions.push_back(start);
    };
    const Esp32Audio::ControlSink control = [&](const char *message, std::size_t size) {
        if (std::string_view(message, size) == "ptt_up") ++endings;
    };
    const auto push = [&](FrameHeader header, std::span<const std::uint8_t> payload) {
        Esp32AudioTestAccess::receive(audio, header, payload, mic, control);
    };
    const auto push_control = [&](std::uint32_t capture, std::string_view command) {
        push({FrameType::Control, kScopedCapture, 0, capture},
             {reinterpret_cast<const std::uint8_t *>(command.data()), command.size()});
    };
    constexpr std::uint8_t indexed_scoped = kScopedCapture | 0x02;
    const auto push_opus = [&](std::uint32_t capture, std::uint16_t sequence) {
        std::array<std::uint8_t, VOICE_CAPTURE_ID_BYTES + 3> payload{0, 0, 0, 0, 0xf8, 0xff, 0xfe};
        voice_capture_write_id(payload.data(), capture);
        push({FrameType::AudioUp, indexed_scoped, sequence}, payload);
    };
    const auto push_status = [&](std::uint32_t capture, const std::array<std::uint8_t, 4> &payload) {
        push({FrameType::Status, indexed_scoped, 0, capture}, payload);
    };

    push_control(37, "ptt_down");
    push_opus(37, 0);
    push_status(37, {3, 0, 2, 0});
    push_control(37, "ptt_up");
    CHECK(endings == 0 && !audio.capture_statistics().have_final_status);
    push_opus(37, 3); // Outside the reported capture.
    push_opus(37, 2);
    push_opus(37, 1);
    auto stats = audio.capture_statistics();
    CHECK(endings == 1 && stats.have_final_status && stats.frames_offered == 3 && stats.frames_received == 3);
    CHECK(stats.frames_missing == 0 && stats.late_or_duplicate == 1 && stats.dma_overflows == 2);
    CHECK((positions == std::vector<std::int64_t>{0, 320, 640}));

    push_control(38, "ptt_down");
    push_opus(38, 0);
    push_status(38, {2, 0, 0, 0});
    push_control(38, "ptt_up");
    now += 59ms;
    Esp32AudioTestAccess::tick(audio, mic, control);
    CHECK(endings == 1 && !audio.capture_statistics().have_final_status);
    now += 1ms;
    Esp32AudioTestAccess::tick(audio, mic, control);
    stats = audio.capture_statistics();
    CHECK(endings == 2 && stats.have_final_status && stats.frames_offered == 2 && stats.frames_received == 1);
    CHECK(stats.frames_missing == 1 && stats.frames_plc_concealed == 1 && stats.frames_unrecovered == 0);
    CHECK((positions == std::vector<std::int64_t>{0, 320, 640, 960, 1280}));
}

HMI_TEST(board_quic_vad_finish_waits_for_scoped_report_and_ordered_tail)
{
    using hmi::net::Esp32Audio;
    using hmi::net::Esp32AudioTestAccess;
    using hmi::net::FrameHeader;
    using Result = Esp32Audio::CaptureFinishResult;
    auto now = std::chrono::steady_clock::time_point{};
    Esp32Audio audio([&] { return now; });
    hmi::net::AudioLinkConfig config;
    config.quic = true;
    const bool initialized = Esp32AudioTestAccess::initialize(audio, config);
    CHECK(initialized);
    if (!initialized) return;

    unsigned endings = 0;
    const Esp32Audio::ControlSink control = [&](const char *message, std::size_t size) {
        if (std::string_view(message, size) == "vad_end:7") ++endings;
    };
    const auto push = [&](FrameHeader header, std::span<const std::uint8_t> payload) {
        Esp32AudioTestAccess::receive(audio, header, payload, {}, control);
    };
    const auto push_control = [&](std::string_view command, std::optional<std::uint32_t> id = std::nullopt) {
        push({FrameType::Control, static_cast<std::uint8_t>(id ? kScopedCapture : 0), 0, id.value_or(0)},
             {reinterpret_cast<const std::uint8_t *>(command.data()), command.size()});
    };
    constexpr std::uint8_t indexed_scoped = kScopedCapture | 0x02;
    const auto push_opus = [&](std::uint16_t sequence) {
        std::array<std::uint8_t, VOICE_CAPTURE_ID_BYTES + 3> payload{0, 0, 0, 0, 0xf8, 0xff, 0xfe};
        voice_capture_write_id(payload.data(), 7);
        push({FrameType::AudioUp, indexed_scoped, sequence}, payload);
    };

    push({FrameType::Hello, 0x10, 0}, {});
    push_control("vad_start:7", 7);
    unsigned premature_sends = 0;
    const auto count = [&](const std::string &) { ++premature_sends; return true; };
    CHECK(Esp32AudioTestAccess::finish_quic_vad(audio, 7, 0ms, count) == Result::Unsupported);
    push_control("vad_capture_finish_v1");
    CHECK(Esp32AudioTestAccess::finish_quic_vad(audio, 6, 0ms, count) == Result::Interrupted);
    CHECK(premature_sends == 0);

    std::promise<std::string> command;
    auto sent = command.get_future();
    auto result = std::async(std::launch::async, [&] {
        bool first = true;
        return Esp32AudioTestAccess::finish_quic_vad(audio, 7, 1s, [&](const std::string &text) {
            if (first) command.set_value(text);
            first = false;
            return true;
        });
    });
    CHECK(sent.wait_for(1s) == std::future_status::ready);
    if (sent.wait_for(0ms) != std::future_status::ready) return;
    CHECK(sent.get() == "vad_capture_finish:7");
    push_opus(0);
    const std::array<std::uint8_t, 8> report{3, 0, 2, 0, 7, 0, 0, 0};
    push({FrameType::Status, 0x12, 0}, report);
    push_opus(2);
    CHECK(result.wait_for(0ms) == std::future_status::timeout);
    CHECK(!audio.capture_statistics().have_final_status);
    push_opus(1);
    CHECK(result.get() == Result::Reported);
    const auto stats = audio.capture_statistics();
    CHECK(endings == 1 && stats.have_final_status && stats.frames_received == 3 && stats.frames_offered == 3);
    CHECK(stats.frames_missing == 0 && stats.dma_overflows == 2);

    push_control("vad_start:8", 8);
    unsigned timed_out_sends = 0;
    CHECK(Esp32AudioTestAccess::finish_quic_vad(audio, 8, 0ms, [&](const std::string &text) {
        CHECK(text == "vad_capture_finish:8");
        ++timed_out_sends;
        return true;
    }) == Result::TimedOut);
    CHECK(timed_out_sends == 2);
    // A replacement session can reuse a capture ID but must not receive the old retry.
    unsigned interrupted_sends = 0;
    CHECK(Esp32AudioTestAccess::finish_quic_vad(audio, 8, 0ms, [&](const std::string &) {
        ++interrupted_sends;
        push({FrameType::Hello, 0x10, 0}, {});
        push_control("vad_capture_finish_v1");
        push_control("vad_start:8", 8);
        return false;
    }) == Result::Interrupted);
    CHECK(interrupted_sends == 1);
}

HMI_TEST(board_quic_archive_requests_only_missing_originals_and_preserves_live_audio)
{
    using hmi::net::Esp32Audio;
    using hmi::net::Esp32AudioTestAccess;
    using hmi::net::FrameHeader;
    using Result = Esp32Audio::CaptureArchiveResult;
    constexpr std::uint8_t flags = kScopedCapture | 0x02 | VOICE_AUDIO_UP_FILTERED_STEREO_FLAG;
    constexpr std::size_t samples_per_frame = 320;
    constexpr std::uint16_t frame_count = 3;
    auto now = std::chrono::steady_clock::time_point{};
    std::vector<std::string> controls;
    auto audio = Esp32AudioTestAccess::with_uplink_control([&] { return now; }, [&](const std::string &command) {
        controls.push_back(command);
        return true;
    });
    hmi::net::AudioLinkConfig config;
    config.quic = true;
    const bool initialized = Esp32AudioTestAccess::initialize(audio, config);
    CHECK(initialized);
    if (!initialized) return;

    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(44000)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_VBR(0)) == OPUS_OK);
    std::array<std::vector<std::uint8_t>, frame_count> packets;
    for (std::size_t frame = 0; frame < frame_count; ++frame)
    {
        std::array<float, 960 * 2> pcm{};
        for (std::size_t sample = 0; sample < pcm.size() / 2; ++sample)
        {
            const float value = static_cast<float>(0.25 * std::sin((960 * frame + sample) * 0.064));
            pcm[sample * 2] = pcm[sample * 2 + 1] = value;
        }
        auto &packet = packets[frame];
        packet.resize(512);
        const int bytes = opus_encode_float(encoder.get(), pcm.data(), 960, packet.data() + VOICE_CAPTURE_ID_BYTES,
            static_cast<opus_int32>(packet.size() - VOICE_CAPTURE_ID_BYTES));
        CHECK(bytes > 0);
        if (bytes <= 0) return;
        packet.resize(VOICE_CAPTURE_ID_BYTES + bytes);
    }

    std::vector<float> live;
    const Esp32Audio::StereoMicSink mic = [&](const float *mono, const float *, std::size_t frames, std::int64_t) {
        live.insert(live.end(), mono, mono + frames);
    };
    const auto bytes = [](std::string_view text) -> std::span<const std::uint8_t> {
        return {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()};
    };
    const auto push = [&](FrameHeader header, std::span<const std::uint8_t> payload) {
        Esp32AudioTestAccess::receive(audio, header, payload, mic, {});
    };
    const auto start = [&](std::uint32_t id) {
        live.clear();
        for (auto &packet : packets) voice_capture_write_id(packet.data(), id);
        push({FrameType::Control, kScopedCapture, 0, id}, bytes("vad_start:" + std::to_string(id)));
    };
    const auto end = [&](std::uint32_t id, std::uint16_t offered) {
        std::array<std::uint8_t, 8> report{static_cast<std::uint8_t>(offered),
            static_cast<std::uint8_t>(offered >> 8), 0, 0};
        voice_capture_write_id(report.data() + 4, id);
        push({FrameType::Status, 0x12, 0}, report);
        now += 1s;
        Esp32AudioTestAccess::tick(audio, mic, {});
        CHECK(audio.capture_statistics().have_final_status);
    };
    const auto archive_control = [&](std::string_view command) {
        Esp32AudioTestAccess::receive_archive(audio, {FrameType::Control}, bytes(command));
    };

    push({FrameType::Hello, 0x10, 0}, {});
    unsigned enable_attempts = 0;
    const auto enable = [&](const std::string &request) {
        CHECK(request == "archive_enable:1");
        ++enable_attempts;
        return true;
    };
    Esp32AudioTestAccess::enable_archive(audio, enable);
    Esp32AudioTestAccess::enable_archive(audio, enable);
    CHECK(enable_attempts == 1);

    start(41);
    for (std::uint16_t seq = 0; seq < frame_count; ++seq) push({FrameType::AudioUp, flags, seq}, packets[seq]);
    end(41, frame_count);
    const auto reference = live;
    CHECK(reference.size() == frame_count * samples_per_frame);
    std::vector<float> repaired;
    const auto unexpected_request = [](const std::string &) { CHECK(false); return false; };
    const auto complete = Esp32AudioTestAccess::recover(audio, 41, 0ms, repaired, false, unexpected_request);
    CHECK(complete.result == Result::NotNeeded && complete.reason == "live_complete");
    CHECK(Esp32AudioTestAccess::recover(audio, 41, 0ms, repaired, true, unexpected_request).result == Result::Recovered);
    CHECK(repaired == reference);

    push({FrameType::Hello, 0x10, 0}, {});
    Esp32AudioTestAccess::enable_archive(audio, enable);
    start(42);
    push({FrameType::AudioUp, flags, 0}, packets[0]);
    end(42, frame_count);
    CHECK(audio.capture_statistics().frames_missing == 2);
    CHECK(audio.capture_statistics().longest_opus_gap_frames == 2);
    CHECK(audio.capture_statistics().longest_opus_gap_start_sequence == 1);
    CHECK(audio.capture_statistics().plc_decode_attempts == 2);
    CHECK(audio.capture_statistics().fec_decode_attempts == 0);
    push({FrameType::AudioUp, flags, 2}, packets[2]);
    const auto concealed = live;
    const auto short_recovery = Esp32AudioTestAccess::recover(audio, 42, 0ms, repaired, false, [&](const std::string &request) {
        CHECK(request == "archive_request:42:2" + std::string(449, '0'));
        archive_control("archive_begin:0000000042:0003");
        Esp32AudioTestAccess::receive_archive(audio, {FrameType::AudioUp, flags, 1}, packets[1]);
        archive_control("archive_end:42");
        return true;
    });
    CHECK(short_recovery.result == Result::Recovered);
    CHECK(repaired == reference);
    CHECK(live == concealed && live != reference);
    CHECK(audio.capture_statistics().frames_missing == 2);
    CHECK(short_recovery.archive_frames_requested == 1 && short_recovery.archive_frames_restored == 1);
    CHECK(short_recovery.archive_live_replay_frames_reused == 0);

    start(43);
    push({FrameType::AudioUp, flags, 0}, packets[0]);
    end(43, frame_count);
    repaired = {0.5f};
    const auto timeout = Esp32AudioTestAccess::recover(audio, 43, 0ms, repaired, false, [&](const std::string &) {
        archive_control("archive_begin:43:3");
        Esp32AudioTestAccess::receive_archive(audio, {FrameType::AudioUp, flags, 1}, packets[1]);
        return true;
    });
    CHECK(timeout.result == Result::TimedOut && timeout.reason == "archive_deadline");
    CHECK(repaired == std::vector<float>{0.5f});
    CHECK(timeout.archive_frames_requested == 2 && timeout.archive_frames_restored == 0);

    constexpr std::uint16_t long_capture_frames = 1751;
    constexpr std::size_t dropped_frames = 217;
    constexpr std::uint16_t late_frame = 2;
    std::array<bool, long_capture_frames> missing{};
    for (std::size_t packet = 0; packet < dropped_frames; ++packet) missing[3 + 8 * packet] = true;
    const auto push_long_capture = [&](bool with_loss) {
        for (std::uint16_t seq = 0; seq < long_capture_frames; ++seq)
        {
            now += 20ms;
            if (!with_loss || (!missing[seq] && seq != late_frame))
                push({FrameType::AudioUp, flags, seq}, packets[seq % packets.size()]);
        }
    };
    const auto prime_codec = [&] {
        push({FrameType::Hello, 0x10, 0}, {});
        Esp32AudioTestAccess::enable_archive(audio, enable);
        start(43);
        for (std::uint16_t seq = 0; seq < frame_count; ++seq) push({FrameType::AudioUp, flags, seq}, packets[seq]);
        end(43, frame_count);
    };
    prime_codec();
    start(44);
    push_long_capture(false);
    end(44, long_capture_frames);
    const auto long_reference = live;
    CHECK(long_reference.size() == long_capture_frames * samples_per_frame);

    prime_codec();
    start(45);
    push_long_capture(true);
    end(45, long_capture_frames);
    push({FrameType::AudioUp, flags, late_frame}, packets[late_frame % packets.size()]);
    const auto long_recovery = Esp32AudioTestAccess::recover(audio, 45, 0ms, repaired, true, [&](const std::string &request) {
        const std::string_view prefix = "archive_request:45:";
        CHECK(request.starts_with(prefix));
        const auto mask = std::string_view(request).substr(prefix.size());
        CHECK(mask.size() == VOICE_QUIC_ARCHIVE_MASK_DIGITS);
        if (mask.size() != VOICE_QUIC_ARCHIVE_MASK_DIGITS) return false;
        archive_control("archive_begin:0000000045:1751");
        for (std::uint16_t seq = 0; seq < long_capture_frames; ++seq)
        {
            const char digit = mask[seq / 4];
            const int bits = digit <= '9' ? digit - '0' : digit - 'a' + 10;
            CHECK(((bits & (1 << (seq % 4))) != 0) == missing[seq]);
            if (missing[seq])
                Esp32AudioTestAccess::receive_archive(audio, {FrameType::AudioUp, flags, seq}, packets[seq % packets.size()]);
        }
        archive_control("archive_end:45");
        return true;
    });
    CHECK(long_recovery.result == Result::Recovered);
    CHECK(repaired == long_reference);
    CHECK(repaired.size() == 560320); // 35.02 s of 16 kHz audio.
    CHECK(audio.capture_statistics().frames_missing == dropped_frames + 1);
    CHECK(long_recovery.archive_frames_requested == dropped_frames);
    CHECK(long_recovery.archive_frames_restored == dropped_frames);

    constexpr std::uint16_t replay_capture_frames = 5;
    prime_codec();
    start(46);
    for (std::uint16_t seq = 0; seq < replay_capture_frames; ++seq)
        push({FrameType::AudioUp, flags, seq}, packets[seq % packets.size()]);
    end(46, replay_capture_frames);
    const auto replay_reference = live;
    CHECK(replay_reference.size() == replay_capture_frames * samples_per_frame);

    prime_codec();
    start(47);
    push({FrameType::Control}, bytes("vad_audio_repair:1"));
    CHECK(audio.reply_vad_capture(47, true));
    push({FrameType::AudioUp, flags, 0}, packets[0]);
    push({FrameType::AudioUp, flags, 3}, packets[0]);
    constexpr std::uint8_t replay_flags = flags | 0x80;
    push({FrameType::AudioUp, replay_flags, 1}, packets[0]); // No NACK has been sent yet.
    now += 21ms;
    Esp32AudioTestAccess::tick(audio, mic, {});
    CHECK((controls == std::vector<std::string>{"vad_capture_start2:47", "vad_audio_nack:47:1:2"}));

    auto stale = packets[0];
    voice_capture_write_id(stale.data(), 46);
    push({FrameType::AudioUp, replay_flags, 1}, stale);
    push({FrameType::AudioUp, replay_flags, 4}, packets[0]); // Outside the active NACK range.
    push({FrameType::AudioUp, replay_flags, 1}, packets[1]);
    push({FrameType::AudioUp, replay_flags, 1}, packets[0]); // Duplicate with different Opus bytes.
    // Two 10 ms CELT frames advertised by the TOC, with no VBR frame length.
    std::array<std::uint8_t, VOICE_CAPTURE_ID_BYTES + 1> malformed{};
    voice_capture_write_id(malformed.data(), 47);
    malformed.back() = 0xf6;
    push({FrameType::AudioUp, replay_flags, 2}, malformed);
    end(47, replay_capture_frames);
    const auto live_with_replay = live;
    CHECK(audio.capture_statistics().frames_retransmitted == 1);
    CHECK(audio.capture_statistics().frames_missing == 1);
    CHECK(audio.capture_statistics().decode_errors == 1);
    const auto replay_recovery = Esp32AudioTestAccess::recover(audio, 47, 0ms, repaired, false, [&](const std::string &request) {
        CHECK(request == "archive_request:47:41" + std::string(VOICE_QUIC_ARCHIVE_MASK_DIGITS - 2, '0'));
        archive_control("archive_begin:47:5");
        Esp32AudioTestAccess::receive_archive(audio, {FrameType::AudioUp, flags, 2}, packets[2]);
        Esp32AudioTestAccess::receive_archive(audio, {FrameType::AudioUp, flags, 4}, packets[1]);
        archive_control("archive_end:47");
        return true;
    });
    CHECK(replay_recovery.result == Result::Recovered);
    CHECK(repaired == replay_reference);
    CHECK(live == live_with_replay && live != replay_reference);

    // The runtime can log this outcome after a newer onset resets the live statistics.
    start(48);
    CHECK(audio.capture_statistics().frames_offered == 0);
    CHECK(!audio.capture_statistics(47));
    CHECK(audio.capture_statistics(48).has_value());
    CHECK(audio.capture_statistics(std::nullopt).has_value());
    CHECK(replay_recovery.source_frames == replay_capture_frames && replay_recovery.live_missing == 1);
    CHECK(replay_recovery.archive_live_replay_frames_reused == 1);
    CHECK(replay_recovery.archive_frames_requested == 2 && replay_recovery.archive_frames_restored == 2);

    end(48, frame_count);
    const auto invalid = Esp32AudioTestAccess::recover(audio, 48, 0ms, repaired, false, [&](const std::string &) {
        archive_control("archive_begin:48:4");
        return true;
    });
    CHECK(invalid.result == Result::Invalid && invalid.reason == "invalid_reply");

    start(49);
    push({FrameType::AudioUp, flags, 0}, packets[0]);
    constexpr auto over_limit = static_cast<std::uint16_t>(VOICE_QUIC_ARCHIVE_MAX_FRAMES + 1);
    end(49, over_limit);
    const auto long_tail = audio.capture_statistics(49);
    CHECK(long_tail && long_tail->longest_opus_gap_frames == over_limit - 1 &&
        long_tail->longest_opus_gap_start_sequence == 1);
    const auto overlong = Esp32AudioTestAccess::recover(audio, 49, 0ms, repaired, true, unexpected_request);
    CHECK(overlong.result == Result::Invalid && overlong.reason == "frame_limit");
    CHECK(overlong.archive_limit_frames == VOICE_QUIC_ARCHIVE_MAX_FRAMES && overlong.source_frames == over_limit);
    CHECK(repaired == replay_reference);
    push({FrameType::Hello, 0x10, 0}, {});
    CHECK(!audio.capture_statistics(49));
}

HMI_TEST(board_quic_long_gap_recovers_one_real_opus_fec_frame_without_plc)
{
    using hmi::net::Esp32Audio;
    using hmi::net::Esp32AudioTestAccess;
    constexpr int rate = 16000;
    constexpr std::uint8_t indexed_scoped = kScopedCapture | 0x02;
    constexpr std::uint32_t id = 29;
    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(rate, 1, OPUS_APPLICATION_VOIP, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(20000)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_INBAND_FEC(1)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_PACKET_LOSS_PERC(30)) == OPUS_OK);
    std::vector<std::uint8_t> first;
    std::vector<std::uint8_t> with_fec;
    std::uint16_t next_sequence = 0;
    for (std::size_t sequence = 0; sequence < 40 && with_fec.empty(); ++sequence)
    {
        std::array<float, 320> pcm{};
        for (std::size_t sample = 0; sample < pcm.size(); ++sample)
        {
            const double time = (sequence * pcm.size() + sample) / static_cast<double>(rate);
            const double phase = 2.0 * std::numbers::pi * 137.0 * time;
            pcm[sample] = static_cast<float>(0.3 * std::sin(phase) + 0.1 * std::sin(4.0 * phase));
        }
        std::array<std::uint8_t, 512> packet{};
        voice_capture_write_id(packet.data(), id);
        const auto bytes = opus_encode_float(encoder.get(), pcm.data(), static_cast<int>(pcm.size()),
            packet.data() + VOICE_CAPTURE_ID_BYTES, static_cast<opus_int32>(packet.size() - VOICE_CAPTURE_ID_BYTES));
        CHECK(bytes > 0);
        if (bytes <= 0) return;
        const int lbrr = opus_packet_has_lbrr(packet.data() + VOICE_CAPTURE_ID_BYTES, bytes);
        if (sequence == 0)
        {
            CHECK(lbrr == 0);
            first.assign(packet.begin(), packet.begin() + VOICE_CAPTURE_ID_BYTES + bytes);
        }
        if (sequence >= 5 && lbrr == 1)
        {
            next_sequence = static_cast<std::uint16_t>(sequence);
            with_fec.assign(packet.begin(), packet.begin() + VOICE_CAPTURE_ID_BYTES + bytes);
        }
    }
    CHECK(!with_fec.empty());
    if (with_fec.empty()) return;

    const auto exercise = [&](bool quic, bool warm, std::span<const std::uint8_t> next, bool expected_fec) {
        Esp32Audio audio;
        hmi::net::AudioLinkConfig config;
        config.quic = quic;
        const bool initialized = Esp32AudioTestAccess::initialize(audio, config);
        CHECK(initialized);
        if (!initialized) return;
        std::vector<std::int64_t> positions;
        std::vector<double> energy;
        const Esp32Audio::StereoMicSink mic = [&](const float *mono, const float *, std::size_t frames, std::int64_t start) {
            CHECK(frames == 320);
            positions.push_back(start);
            double sum = 0.0;
            for (std::size_t i = 0; i < frames; ++i) sum += mono[i] * mono[i];
            energy.push_back(sum);
        };
        constexpr std::string_view command = "ptt_down";
        Esp32AudioTestAccess::receive(audio, {FrameType::Control, kScopedCapture, 0, id},
            {reinterpret_cast<const std::uint8_t *>(command.data()), command.size()}, mic, {});
        if (warm) Esp32AudioTestAccess::receive(audio, {FrameType::AudioUp, indexed_scoped, 0}, first, mic, {});
        Esp32AudioTestAccess::receive(audio, {FrameType::AudioUp, indexed_scoped, next_sequence}, next, mic, {});

        std::vector<std::int64_t> expected;
        if (warm) expected.push_back(0);
        if (expected_fec) expected.push_back((next_sequence - 1) * 320);
        expected.push_back(next_sequence * 320);
        CHECK(positions == expected);
        if (expected_fec && energy.size() == 3) CHECK(energy[1] > 0.001);
        const auto stats = audio.capture_statistics();
        const unsigned lost = next_sequence - static_cast<unsigned>(warm);
        CHECK(stats.decode_errors == 0 && stats.frames_missing == lost);
        CHECK(stats.longest_opus_gap_frames == lost);
        CHECK(stats.longest_opus_gap_start_sequence == static_cast<unsigned>(warm));
        CHECK(stats.frames_unrecovered == lost - static_cast<unsigned>(expected_fec));
        CHECK(stats.frames_fec_decode_output == static_cast<unsigned>(expected_fec));
        CHECK(stats.fec_decode_attempts == static_cast<unsigned>(expected_fec));
        CHECK(stats.frames_plc_concealed == 0 && stats.plc_decode_attempts == 0);
    };
    exercise(true, true, with_fec, true);
    exercise(true, true, first, false);
    exercise(true, false, with_fec, false);
    exercise(false, true, with_fec, false);
}

HMI_TEST(board_fullband_opus_filters_before_16khz_sink_and_preserves_frame_positions)
{
    constexpr int input_rate = 48000;
    constexpr int input_frames = 960;
    constexpr int output_rate = 16000;
    constexpr int output_frames = 320;
    constexpr std::uint16_t packet_count = 10;
    constexpr std::uint8_t indexed_unfiltered = 0x0a;

    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(input_rate, 2, OPUS_APPLICATION_AUDIO, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    const std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> reference(
        opus_decoder_create(input_rate, 2, &error), opus_decoder_destroy);
    CHECK(reference && error == OPUS_OK);
    if (!reference) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(128000)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_FORCE_CHANNELS(2)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND)) == OPUS_OK);

    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    std::atomic<bool> ended = false;
    std::vector<float> mono;
    std::vector<float> stereo;
    std::vector<float> probed;
    std::vector<float> expected((packet_count + 1) * input_frames * 2);
    std::vector<std::pair<std::int64_t, std::size_t>> callbacks;
    hmi::net::Esp32Audio audio;
    CHECK(audio.set_uplink_probe_sink([&](const float *samples, std::size_t frames) {
        CHECK(frames == input_frames);
        probed.insert(probed.end(), samples, samples + frames * 2);
    }));
    const bool started = audio.start_with_stereo({"127.0.0.1", board.port},
        [&](const float *samples, const float *interleaved, std::size_t frames, std::int64_t position) {
            mono.insert(mono.end(), samples, samples + frames);
            stereo.insert(stereo.end(), interleaved, interleaved + frames * 2);
            callbacks.emplace_back(position, frames);
        },
        [&](const char *message, std::size_t size) {
            if (std::string_view(message, size) == "vad_end:30") ended = true;
        }, nullptr);
    CHECK(started);
    if (!started) return;
    CHECK(!audio.set_uplink_probe_sink({}));
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    // Left carries a speech-band tone. Right's 12 kHz would fold to 4 kHz
    // if the three-to-one conversion failed to remove upper frequencies.
    std::array<float, input_frames * 2> input{};
    for (int frame = 0; frame < input_frames; ++frame)
    {
        const double phase = 2.0 * std::numbers::pi * frame / input_rate;
        input[2 * frame] = static_cast<float>(0.35 * std::sin(1000.0 * phase));
        input[2 * frame + 1] = static_cast<float>(0.35 * std::sin(12000.0 * phase));
    }
    board.control("vad_start:30");
    for (std::uint16_t sequence = 0; sequence < packet_count; ++sequence)
    {
        std::array<std::uint8_t, 512> packet{};
        const int bytes = opus_encode_float(encoder.get(), input.data(), input_frames, packet.data(),
                                           static_cast<opus_int32>(packet.size()));
        CHECK(bytes > 0);
        if (bytes <= 0) return;
        CHECK(opus_packet_get_bandwidth(packet.data()) == OPUS_BANDWIDTH_FULLBAND);
        CHECK(opus_packet_get_nb_channels(packet.data()) == 2);
        const bool received = sequence != 3;
        CHECK(opus_decode_float(reference.get(), received ? packet.data() : nullptr, received ? bytes : 0,
                                expected.data() + sequence * input_frames * 2, input_frames, 0) == input_frames);
        if (received)
            board.send(FrameType::AudioUp, indexed_unfiltered, sequence,
                       {packet.data(), static_cast<std::size_t>(bytes)});
    }
    CHECK(opus_decode_float(reference.get(), nullptr, 0, expected.data() + packet_count * input_frames * 2,
                            input_frames, 0) == input_frames);
    const std::array<std::uint8_t, 4> status{packet_count + 1, 0, 0, 0};
    board.send(FrameType::Status, 0x02, 0, status);
    board.control("vad_end:30");

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ended.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(ended.load());
    if (!ended.load()) return;
    audio.stop();
    CHECK(audio.set_uplink_probe_sink({}));

    const auto statistics = audio.capture_statistics();
    CHECK(statistics.frames_received == packet_count - 1);
    CHECK(statistics.frames_missing == 2 && statistics.frames_concealed == 2 && statistics.decode_errors == 0);
    CHECK(statistics.stereo_samples == (packet_count - 1) * output_frames);
    CHECK(statistics.raw_stereo_uplink && statistics.spatial_fallback_blocks > 0);
    CHECK(statistics.spatial_synthetic_blocks == 2);
    CHECK(callbacks.size() == packet_count + 1);
    CHECK(mono.size() == (packet_count + 1) * output_frames);
    CHECK(stereo.size() == mono.size() * 2);
    CHECK(probed == expected); // Includes the concealed middle frame and tail, with left/right order intact.
    if (stereo.size() != mono.size() * 2) return;
    for (std::size_t i = 0; i < callbacks.size(); ++i)
    {
        CHECK(callbacks[i].first == static_cast<std::int64_t>(i * output_frames));
        CHECK(callbacks[i].second == output_frames);
    }

    double left_sum_squares = 0.0, right_sum_squares = 0.0, sum_products = 0.0;
    for (std::size_t i = 0; i < mono.size(); ++i)
    {
        const double left = stereo[2 * i];
        const double right = stereo[2 * i + 1];
        const auto packet = i / output_frames;
        if (packet == 3 || packet == packet_count) continue; // Concealed gap and concealed tail.
        left_sum_squares += left * left;
        right_sum_squares += right * right;
        sum_products += left * right;
    }
    CHECK(std::abs(statistics.left_sum_squares - left_sum_squares) < 1e-8);
    CHECK(std::abs(statistics.right_sum_squares - right_sum_squares) < 1e-8);
    CHECK(std::abs(statistics.stereo_sum_products - sum_products) < 1e-8);

    const auto magnitude = [&](double frequency, std::span<const float> samples, std::size_t stride) {
        double real = 0.0, imaginary = 0.0;
        constexpr std::size_t begin = 6 * output_frames;
        constexpr std::size_t end = 9 * output_frames;
        if (samples.size() / stride < end) return 0.0;
        for (std::size_t i = begin; i < end; ++i)
        {
            const double phase = 2.0 * std::numbers::pi * frequency * static_cast<double>(i) / output_rate;
            real += samples[i * stride] * std::cos(phase);
            imaginary += samples[i * stride] * std::sin(phase);
        }
        return 2.0 * std::hypot(real, imaginary) / (end - begin);
    };
    // After resampling, the right channel is a weak reference. The guarded
    // beamformer retains the usable left speech band without halving it.
    const double left_speech = magnitude(1000.0, stereo, 2);
    CHECK(left_speech > 0.20);
    CHECK(magnitude(1000.0, mono, 1) > 0.9 * left_speech);
    CHECK(magnitude(4000.0, mono, 1) < 0.015);
}

HMI_TEST(board_filtered_stereo_uplink_calibrates_and_preserves_antiphase_speech)
{
    constexpr int input_frames = 960;
    constexpr std::size_t output_frames = 320;
    constexpr std::uint16_t packet_count = 8;
    constexpr std::uint8_t indexed_filtered = 0x12;
    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(128000)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_FORCE_CHANNELS(2)) == OPUS_OK);

    LoopbackBoard board;
    std::atomic<bool> ended = false;
    std::atomic<std::size_t> delivered_frames = 0;
    hmi::net::Esp32Audio audio;
    std::array<hmi::audio::MicrophoneCalibration, 2> microphones{};
    microphones[0].gain = 1.5f;
    CHECK(audio.set_microphone_calibration(microphones));
    const bool started = board.port != 0 && audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { delivered_frames += frames; },
        [&](const char *message, std::size_t size) {
            if (std::string_view(message, size) == "vad_end:34") ended = true;
        }, nullptr);
    const bool reached = started && board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    std::array<float, input_frames * 2> input{};
    for (int i = 0; i < input_frames; ++i)
    {
        const float speech = static_cast<float>(0.2 * std::sin(2.0 * std::numbers::pi * i / 48.0));
        input[2 * i] = speech;
        input[2 * i + 1] = -speech;
    }
    board.control("vad_start:34");
    for (std::uint16_t sequence = 0; sequence < packet_count; ++sequence)
    {
        std::array<std::uint8_t, 512> packet{};
        const int bytes = opus_encode_float(encoder.get(), input.data(), input_frames, packet.data(),
                                           static_cast<opus_int32>(packet.size()));
        CHECK(bytes > 0);
        if (bytes <= 0) return;
        CHECK(opus_packet_get_nb_channels(packet.data()) == 2);
        board.send(FrameType::AudioUp, indexed_filtered, sequence, {packet.data(), static_cast<std::size_t>(bytes)});
    }
    board.control("vad_end:34");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ended.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(ended.load());
    if (!ended.load()) return;

    const auto statistics = audio.capture_statistics();
    CHECK(delivered_frames.load() == packet_count * output_frames);
    CHECK(statistics.board_filtered_stereo_uplink && !statistics.raw_stereo_uplink);
    CHECK(statistics.spatial_fallback_blocks > 0 && statistics.spatial_noise_blocks == 0);
    CHECK(statistics.spatial_input_sum_squares < 0.1 * statistics.spatial_output_sum_squares);
    CHECK(statistics.spatial_output_sum_squares > 1.5 * statistics.left_sum_squares);
}

HMI_TEST(board_direction_diagnostics_wait_for_real_stereo_after_concealment)
{
    constexpr int input_rate = 48000;
    constexpr int input_frames = 960;
    constexpr std::size_t output_frames = 320;
    constexpr std::uint16_t packet_count = 7;
    constexpr std::uint16_t missing_packet = 3;
    constexpr std::uint8_t indexed_raw = 0x0a;

    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(input_rate, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(128000)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_FORCE_CHANNELS(2)) == OPUS_OK);

    LoopbackBoard board;
    std::atomic<bool> ended = false;
    std::vector<std::pair<std::int64_t, std::size_t>> callbacks;
    hmi::net::Esp32Audio audio;
    CHECK(audio.set_direction_diagnostics(true));
    const bool started = board.port != 0 && audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t position) {
            callbacks.emplace_back(position, frames);
        }, [&](const char *message, std::size_t size) {
            if (std::string_view(message, size) == "vad_end:32") ended = true;
        }, nullptr);
    const bool reached = started && board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    std::uint32_t generator = 19;
    board.control("vad_start:32");
    for (std::uint16_t sequence = 0; sequence < packet_count; ++sequence)
    {
        std::array<float, input_frames * 2> stereo{};
        for (int i = 0; i < input_frames; ++i)
        {
            generator = generator * 1664525u + 1013904223u;
            const float sample = (static_cast<float>(generator >> 16) / 65536.0f - 0.5f) * 0.2f;
            stereo[2 * i] = stereo[2 * i + 1] = sample;
        }
        std::array<std::uint8_t, 512> packet{};
        const int bytes = opus_encode_float(encoder.get(), stereo.data(), input_frames, packet.data(),
                                           static_cast<opus_int32>(packet.size()));
        CHECK(bytes > 0);
        if (bytes <= 0) return;
        if (sequence != missing_packet)
            board.send(FrameType::AudioUp, indexed_raw, sequence, {packet.data(), static_cast<std::size_t>(bytes)});
    }
    board.control("vad_end:32");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ended.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(ended.load());
    audio.stop();

    const auto stats = audio.capture_statistics();
    CHECK(stats.frames_missing == 1 && stats.frames_plc_concealed == 1);
    // Exclude the first packet, the synthetic block and the first packet after it.
    CHECK(stats.direction_blocks == packet_count - 3);
    CHECK(std::abs(stats.direction_lag_sum) < 0.1);
    CHECK(callbacks.size() == packet_count);
    for (std::size_t i = 0; i < callbacks.size(); ++i)
    {
        CHECK(callbacks[i].first == static_cast<std::int64_t>(i * output_frames));
        CHECK(callbacks[i].second == output_frames);
    }
}

HMI_TEST(board_directional_mix_preserves_stereo_and_matches_quic_archive)
{
    using hmi::net::Esp32Audio;
    using hmi::net::Esp32AudioTestAccess;
    using hmi::net::FrameHeader;
    constexpr int input_rate = 48000;
    constexpr int input_frames = 960;
    constexpr int output_frames = 320;
    constexpr std::uint16_t packet_count = 12;
    constexpr std::uint16_t dropped_sequence = 6;
    constexpr std::uint32_t capture_id = 32;
    constexpr std::uint8_t capture_report = 0x10;
    constexpr std::uint8_t flags = 0x02 | VOICE_AUDIO_UP_FILTERED_STEREO_FLAG;

    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(input_rate, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(128000)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_FORCE_CHANNELS(2)) == OPUS_OK);

    std::array<std::vector<std::uint8_t>, packet_count> packets;
    std::array<float, 6> delay{}; // Two samples in the downsampled PCM.
    std::size_t delay_position = 0;
    std::uint32_t generator = 19;
    for (auto &packet : packets)
    {
        std::array<float, input_frames * 2> stereo{};
        for (int sample = 0; sample < input_frames; ++sample)
        {
            generator = generator * 1664525u + 1013904223u;
            const float left = (static_cast<float>(generator >> 16) / 65536.0f - 0.5f) * 0.4f;
            stereo[2 * sample] = left;
            stereo[2 * sample + 1] = 0.85f * delay[delay_position];
            delay[delay_position] = left;
            delay_position = (delay_position + 1) % delay.size();
        }
        packet.resize(512);
        voice_capture_write_id(packet.data(), capture_id);
        const int bytes = opus_encode_float(encoder.get(), stereo.data(), input_frames,
            packet.data() + VOICE_CAPTURE_ID_BYTES, static_cast<opus_int32>(packet.size() - VOICE_CAPTURE_ID_BYTES));
        CHECK(bytes > 0);
        if (bytes <= 0) return;
        packet.resize(VOICE_CAPTURE_ID_BYTES + bytes);
    }

    struct Waveform
    {
        std::vector<float> mono;
        std::vector<float> stereo;
        std::array<bool, packet_count> mixed{};
    };
    const auto receive = [&](bool quic, bool enabled, Waveform &waveform, const Waveform *lossless = nullptr) {
        auto now = std::chrono::steady_clock::time_point{};
        Esp32Audio audio([&] { return now; });
        const bool drop_original = lossless != nullptr;
        std::uint64_t last_mix_blocks = 0;
        if (enabled) CHECK(audio.set_directional_mix(hmi::audio::DirectionalMixCalibration{2.0f, -2.0f, 0.60f}));
        hmi::net::AudioLinkConfig config;
        config.quic = quic;
        const bool initialized = Esp32AudioTestAccess::initialize(audio, config);
        CHECK(initialized);
        if (!initialized) return;
        if (quic) Esp32AudioTestAccess::enable_archive(audio, [](const auto &) { return true; });
        const auto scoped = static_cast<std::uint8_t>(quic ? kScopedCapture : 0);
        const auto start_flags = static_cast<std::uint8_t>(quic ? scoped | capture_report : 0);
        const Esp32Audio::StereoMicSink mic = [&](const float *mono, const float *stereo, std::size_t frames,
                                                 std::int64_t position) {
            CHECK(position == static_cast<std::int64_t>(waveform.mono.size()));
            const auto block = waveform.mono.size() / output_frames;
            const auto mix_blocks = audio.capture_statistics().directional_mix_blocks;
            CHECK(frames == output_frames && block < waveform.mixed.size());
            if (block < waveform.mixed.size()) waveform.mixed[block] = mix_blocks > last_mix_blocks;
            last_mix_blocks = mix_blocks;
            waveform.mono.insert(waveform.mono.end(), mono, mono + frames);
            waveform.stereo.insert(waveform.stereo.end(), stereo, stereo + frames * 2);
        };
        const auto push = [&](FrameHeader header, std::span<const std::uint8_t> payload) {
            Esp32AudioTestAccess::receive(audio, header, payload, mic, {});
        };
        constexpr std::string_view start = "vad_start:32";
        push({FrameType::Control, start_flags, 0, capture_id},
             {reinterpret_cast<const std::uint8_t *>(start.data()), start.size()});
        for (std::uint16_t seq = 0; seq < packet_count; ++seq)
        {
            now += 20ms;
            if (drop_original && seq == dropped_sequence) continue;
            const auto payload = std::span(packets[seq]).subspan(quic ? 0 : VOICE_CAPTURE_ID_BYTES);
            push({FrameType::AudioUp, static_cast<std::uint8_t>(flags | scoped), seq}, payload);
        }
        if (quic)
        {
            std::array<std::uint8_t, 8> report{static_cast<std::uint8_t>(packet_count), 0, 0, 0};
            voice_capture_write_id(report.data() + 4, capture_id);
            push({FrameType::Status, 0x02 | capture_report, 0}, report);
            now += 1s;
            Esp32AudioTestAccess::tick(audio, mic, {});
            CHECK(audio.capture_statistics().have_final_status);
        }
        const auto stats = audio.capture_statistics();
        const std::uint64_t missing = drop_original ? 1 : 0;
        CHECK(stats.frames_received == packet_count - missing && stats.frames_missing == missing);
        CHECK(stats.frames_plc_concealed == missing);
        CHECK(waveform.mono.size() == packet_count * output_frames);
        CHECK(waveform.stereo.size() == waveform.mono.size() * 2);
        if (enabled)
        {
            CHECK(stats.directional_mix_blocks > 0 && stats.directional_mix_blocks <= packet_count - 3);
            CHECK(stats.direction_blocks > stats.directional_mix_blocks && stats.direction_blocks < packet_count);
        }
        else CHECK(stats.directional_mix_blocks == 0 && stats.direction_blocks == 0);

        if (!quic) return;
        if (drop_original)
        {
            // PLC, the FIR warm-up, and two direction votes precede the next mixed block.
            CHECK(waveform.mixed[dropped_sequence - 1]);
            CHECK(std::none_of(waveform.mixed.begin() + dropped_sequence,
                               waveform.mixed.begin() + dropped_sequence + 4, [](bool mixed) { return mixed; }));
            CHECK(waveform.mixed[dropped_sequence + 4]);
        }
        std::vector<float> recovered;
        const auto recovery = Esp32AudioTestAccess::recover(audio, capture_id, 0ms, recovered, !drop_original,
            [&](const std::string &request) {
                CHECK(drop_original);
                if (!drop_original) return false;
                CHECK(request == "archive_request:32:04" + std::string(VOICE_QUIC_ARCHIVE_MASK_DIGITS - 2, '0'));
                const auto control = [&](std::string_view text) {
                    Esp32AudioTestAccess::receive_archive(audio, {FrameType::Control},
                        {reinterpret_cast<const std::uint8_t *>(text.data()), text.size()});
                };
                control("archive_begin:32:12");
                Esp32AudioTestAccess::receive_archive(audio, {FrameType::AudioUp, flags | kScopedCapture, dropped_sequence},
                                                     packets[dropped_sequence]);
                control("archive_end:32");
                return true;
            });
        CHECK(recovery.result == Esp32Audio::CaptureArchiveResult::Recovered);
        const auto &expected = lossless ? *lossless : waveform;
        CHECK(recovered == expected.mono);
        CHECK(recovery.archive_frames_requested == missing && recovery.archive_frames_restored == missing);
        CHECK(recovery.archive_directional_mix_blocks ==
              static_cast<std::uint64_t>(std::count(expected.mixed.begin(), expected.mixed.end(), true)));
    };

    Waveform baseline, ble, quic, lossy_quic;
    receive(false, false, baseline);
    receive(false, true, ble);
    receive(true, true, quic);
    receive(true, true, lossy_quic, &quic);
    CHECK(ble.stereo == baseline.stereo && quic.stereo == baseline.stereo);
    CHECK(ble.mono == quic.mono && ble.mono != baseline.mono);
}

HMI_TEST(board_uplink_keeps_dtx_on_the_timeline_without_training_spatial_filter)
{
    constexpr int input_rate = 48000;
    constexpr int input_frames = 960;
    constexpr int output_frames = 320;
    constexpr std::uint8_t indexed_raw = 0x0a;

    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder(
        opus_encoder_create(input_rate, 2, OPUS_APPLICATION_VOIP, &error), opus_encoder_destroy);
    CHECK(encoder && error == OPUS_OK);
    if (!encoder) return;
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_DTX(1)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(24000)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_FORCE_CHANNELS(2)) == OPUS_OK);
    CHECK(opus_encoder_ctl(encoder.get(), OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND)) == OPUS_OK);

    const std::array<float, input_frames * 2> silence{};
    std::vector<std::vector<std::uint8_t>> packets;
    for (int i = 0; i < 50; ++i)
    {
        std::array<std::uint8_t, 512> packet{};
        const int bytes = opus_encode_float(encoder.get(), silence.data(), input_frames, packet.data(),
                                            static_cast<opus_int32>(packet.size()));
        CHECK(bytes > 0);
        if (bytes <= 0) return;
        packets.emplace_back(packet.begin(), packet.begin() + bytes);
        if (bytes <= 2) break;
    }
    const bool generated_dtx = packets.size() >= 3 && packets.back().size() <= 2;
    CHECK(generated_dtx);
    if (!generated_dtx) return;

    // Also exercise the padded Opus framing format with the same encoder DTX.
    auto padded_dtx = packets.back();
    const auto dtx_bytes = static_cast<opus_int32>(padded_dtx.size());
    padded_dtx.resize(32);
    const int pad_result = opus_packet_pad(padded_dtx.data(), dtx_bytes, 32);
    CHECK(pad_result == OPUS_OK);
    if (pad_result != OPUS_OK) return;
    const auto gap = packets.size() - 2;
    packets.push_back(std::move(padded_dtx));

    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;
    std::atomic<bool> ended = false;
    std::atomic<std::size_t> samples = 0;
    hmi::net::Esp32Audio audio;
    CHECK(audio.set_direction_diagnostics(true));
    const bool started = audio.start({"127.0.0.1", board.port},
        [&](const float *, std::size_t frames, std::int64_t) { samples += frames; },
        [&](const char *message, std::size_t size) {
            if (std::string_view(message, size) == "vad_end:31") ended = true;
        },
        nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    board.control("vad_start:31");
    for (std::size_t sequence = 0; sequence < packets.size(); ++sequence)
        if (sequence != gap)
            board.send(FrameType::AudioUp, indexed_raw, static_cast<std::uint16_t>(sequence), packets[sequence]);
    board.control("vad_end:31");

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!ended.load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
    CHECK(ended.load());
    if (!ended.load()) return;

    const auto statistics = audio.capture_statistics();
    CHECK(statistics.raw_stereo_uplink && statistics.decode_errors == 0);
    CHECK(statistics.frames_received == packets.size() - 1 && statistics.frames_missing == 1);
    CHECK(statistics.frames_plc_concealed == 1 && statistics.frames_fec_decode_output == 0);
    CHECK(statistics.spatial_synthetic_blocks == 3);
    CHECK(statistics.direction_blocks == 0);
    CHECK(statistics.stereo_samples == (packets.size() - 3) * output_frames);
    CHECK(samples.load() == packets.size() * output_frames);
}

HMI_TEST(board_downlink_preserves_partial_and_short_tts_segments)
{
    constexpr int rate = 16000;
    constexpr int frame_samples = 320;
    constexpr int header_bytes = 12;
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    hmi::net::Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port}, {}, {}, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;
    CHECK(audio.refresh_readback_pending());
    CHECK(board.receive_control("readback_pending"));

    const std::array<float, frame_samples + 161> segment{};
    const std::array<float, 79> short_segment{};
    unsigned cancellation_checks = 0;
    CHECK(!audio.play(segment.data(), segment.size(), rate, nullptr, std::nullopt,
        [&] { return ++cancellation_checks == 2; }));
    CHECK(cancellation_checks == 2);
    CHECK(audio.play(segment.data(), segment.size(), rate));
    CHECK(audio.play(short_segment.data(), short_segment.size(), rate));

    // One full frame plus the first segment's tail, then one frame for the
    // entire short segment. Each packet remains a 20 ms downlink frame.
    for (int i = 0; i < 3; ++i)
    {
        std::array<std::uint8_t, 512> packet{};
        const int bytes = board.receive_audio_down(packet);
        CHECK(bytes > header_bytes);
        if (bytes <= header_bytes) return;
        CHECK((voice_frame_flags(packet.data()) & VOICE_AUDIO_DOWN_48K_FLAG) == 0);
        CHECK(opus_packet_get_nb_samples(packet.data() + header_bytes, bytes - header_bytes, rate) == frame_samples);
    }
    audio.flush_playback();
    CHECK(audio.statistics().frames_sent == 3);
    CHECK(audio.statistics().send_errors == 0);

    constexpr int source_rate = 48000;
    std::array<float, frame_samples * 3 * 8> source{};
    const auto play_tone = [&](double frequency) {
        for (std::size_t i = 0; i < source.size(); ++i)
            source[i] = static_cast<float>(0.5 * std::sin(2.0 * std::numbers::pi * frequency * i / source_rate));
        hmi::net::Esp32Audio::PlaybackLevelStatistics levels;
        CHECK(audio.play(source.data(), source.size(), source_rate, &levels, 0.0));
        CHECK(levels.transport_sample_rate == rate);
        CHECK(levels.transport_frames == source.size() / 3);
        return levels.pre_gain_rms_dbfs;
    };
    const double outside_band = play_tone(12000);
    const double voice_band = play_tone(1000);
    CHECK(outside_band < -34.0);
    CHECK(voice_band > -10.0 && voice_band < -8.0);
    audio.flush_playback();
    CHECK(audio.statistics().frames_sent == 19);
    CHECK(audio.statistics().send_errors == 0);
}

HMI_TEST(board_downlink_supports_fixed_gain_and_attenuation_and_limits_peaks)
{
    using hmi::net::Esp32Audio;
    constexpr int rate = 16000;
    constexpr int frame_samples = 320;
    constexpr int header_bytes = 12;
    LoopbackBoard board;
    CHECK(board.port != 0);
    if (board.port == 0) return;

    Esp32Audio audio;
    const bool started = audio.start({"127.0.0.1", board.port}, {}, {}, nullptr);
    CHECK(started);
    if (!started) return;
    const bool reached = board.receive_hello();
    CHECK(reached);
    if (!reached) return;

    std::array<float, frame_samples> pcm{};
    const auto submit_tone = [&](float amplitude, double gain_db) {
        for (std::size_t i = 0; i < pcm.size(); ++i)
            pcm[i] = amplitude * static_cast<float>(std::sin(2.0 * std::numbers::pi * 500.0 * i / rate));
        Esp32Audio::PlaybackLevelStatistics levels;
        CHECK(audio.play(pcm.data(), pcm.size(), rate, &levels, gain_db));
        return levels;
    };
    const auto original = submit_tone(0.08f, 0.0);
    const auto attenuated = submit_tone(0.08f, -6.0);
    const auto quiet = submit_tone(0.08f, 9.0);
    const auto loud = submit_tone(0.7f, 9.0);
    const auto recovering = submit_tone(0.08f, 9.0);
    const auto silence = submit_tone(0.0f, 9.0);
    CHECK(std::abs(attenuated.post_gain_rms_dbfs - original.post_gain_rms_dbfs + 6.0) < 0.02);
    CHECK(attenuated.limited_samples == 0 && attenuated.clipped_samples == 0);
    CHECK(!audio.play(pcm.data(), pcm.size(), rate, nullptr, Esp32Audio::min_stream_gain_db - 0.1));
    CHECK(std::abs(quiet.post_gain_rms_dbfs - original.post_gain_rms_dbfs - 9.0) < 0.02);
    CHECK(quiet.gain_db == loud.gain_db);
    CHECK(quiet.limited_samples == 0);
    CHECK(loud.limited_samples > 0 && loud.clipped_samples == 0);
    CHECK(loud.post_gain_peak_dbfs <= -1.0);
    CHECK(recovering.post_gain_rms_dbfs < quiet.post_gain_rms_dbfs && recovering.limited_samples > 0);
    CHECK(silence.post_gain_rms_dbfs == -120.0 && silence.limited_samples == 0);

    for (int i = 0; i < 6; ++i)
    {
        std::array<std::uint8_t, 512> packet{};
        const int bytes = board.receive_audio_down(packet);
        CHECK(bytes > header_bytes);
        if (bytes <= header_bytes) return;
        CHECK(opus_packet_get_nb_samples(packet.data() + header_bytes, bytes - header_bytes, rate) == frame_samples);
    }
    audio.flush_playback();
    CHECK(audio.statistics().frames_sent == 6 && audio.statistics().send_errors == 0);
}
