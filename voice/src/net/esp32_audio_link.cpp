#include "net/esp32_audio.hpp"
#include "net/opus_jitter_buffer.hpp"
#include "net/pcm16_uplink.hpp"
#include "voice_frame_wire.h"
#include "voice_quic_live.h"

#include <windows.h>
#include <opus.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <numbers>
#include <optional>
#include <ratio>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace hmi::net
{
namespace
{
void wait_for_playback_deadline(HANDLE timer, std::chrono::steady_clock::time_point deadline)
{
    using TimerTicks = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;
    const auto remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero()) return;
    LARGE_INTEGER due{};
    due.QuadPart = -std::chrono::ceil<TimerTicks>(remaining).count();
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) &&
        WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0) return;
    std::this_thread::sleep_until(deadline);
}

constexpr int kFrameMs = 20;
constexpr int kUplinkRate = 48000;
constexpr int kMicSinkRate = 16000;
constexpr int kPlaybackRate = 16000;
constexpr int kFullPlaybackRate = 48000;
constexpr int kUplinkFrameSamples = kUplinkRate * kFrameMs / 1000;
constexpr int kSinkFrameSamples = kMicSinkRate * kFrameMs / 1000;
constexpr int kFullPlaybackFrameSamples = kFullPlaybackRate * kFrameMs / 1000;
constexpr int kDownsampleRatio = kUplinkRate / kMicSinkRate;
constexpr int kBoardChannels = 2;   // both microphones
constexpr int kPlaybackBitrate = 24000;
constexpr int kFullPlaybackBitrate = 48000;
constexpr std::uint8_t kIndexedUplink = 0x02;
constexpr std::uint8_t kFirstFrameAge = 0x04;
constexpr std::uint8_t kCaptureReport = 0x10;
constexpr std::uint8_t kTranscriptResult = 0x20;
constexpr std::uint8_t kAssistantControls = 0x40;
constexpr std::uint8_t kAssistantOnline = 0x80;
constexpr std::uint8_t kReplayedAudio = 0x80; // AudioUp only.
constexpr std::uint8_t kAssistantCapabilities = kAssistantControls | kAssistantOnline;
enum class UplinkStereo { Legacy, Raw, BoardFiltered };
constexpr std::uint32_t kMaxFirstFrameAgeMs = 3200;
constexpr unsigned kMaxConcealedFrames = 3;
using ReceiveClock = std::chrono::steady_clock;
constexpr std::size_t kReorderFrames = 3;
constexpr auto kReorderWait = std::chrono::milliseconds(kReorderFrames * kFrameMs);
constexpr unsigned kRepairMaxFrames = 24;
constexpr std::size_t kRepairQueueFrames = 24;
constexpr auto kRepairWindowFrames = kRepairMaxFrames + kRepairQueueFrames - 1;
constexpr auto kRepairWait = std::chrono::milliseconds(110);
constexpr auto kRepairReorderGrace = std::chrono::milliseconds(20);
constexpr auto kRepairRetryDelay = std::chrono::milliseconds(40);
constexpr auto kQuicRepairMargin = std::chrono::milliseconds(10);
constexpr std::size_t kMaxQueuedOpusBytes = 2048; // Fits the receive datagram buffer.
static_assert(VOICE_PCM16_UP_FRAME_BYTES == kUplinkFrameSamples * kBoardChannels * sizeof(std::int16_t));
static_assert(kReorderWait == detail::OpusJitterBuffer::reorder_floor &&
              kRepairWait == detail::OpusJitterBuffer::repair_floor);
constexpr std::string_view kVadStart = "vad_start:";
constexpr std::string_view kAssistantStart = "assistant_start:";
constexpr std::string_view kBargeStart = "barge_start:";
constexpr std::string_view kAssistantBargeStart = "assistant_barge_start:";
constexpr std::string_view kOnlineAssistantStart = "online_assistant_start:";
constexpr std::string_view kOnlineAssistantBargeStart = "online_assistant_barge_start:";
constexpr std::string_view kVadEnd = "vad_end:";
constexpr std::string_view kCaptureBegin = "capture_begin";
constexpr std::string_view kArchiveUnavailable = "archive_unavailable:";
constexpr std::string_view kResultChunk = "result3:";
constexpr std::string_view kResultAck = "result_ack3:";
constexpr std::size_t kResultChunkBytes = 768;
constexpr std::size_t kResultTextBytes = 32 * 1024;
constexpr std::size_t kResultAppBytes = 64;
constexpr std::string_view kResultEllipsis = "...";

// Blackman-windowed 7 kHz low-pass at 48 kHz. Its 1.33 ms group delay
// requires only retained samples, so it introduces no frame buffering.
constexpr int kMicFilterTaps = 129;
constexpr int kMicFilterHistory = kMicFilterTaps - 1;
const auto kMicLowPass = [] {
    std::array<float, kMicFilterTaps> weights{};
    constexpr int center = kMicFilterHistory / 2;
    constexpr double cutoff = 7000.0 / kUplinkRate;
    double sum = 0.0;
    for (int tap = 0; tap < kMicFilterTaps; ++tap)
    {
        const int offset = tap - center;
        const double phase = std::numbers::pi * offset;
        const double window = 0.42 + 0.5 * std::cos(phase / center) + 0.08 * std::cos(2.0 * phase / center);
        const double sinc = offset == 0 ? 2.0 * cutoff : std::sin(2.0 * cutoff * phase) / phase;
        const float weight = static_cast<float>(sinc * window);
        weights[tap] = weight;
        sum += weight;
    }
    for (float &weight : weights) weight /= static_cast<float>(sum);
    return weights;
}();

static_assert(kUplinkRate == kDownsampleRatio * kMicSinkRate);

using MicFilterInput = std::array<std::array<float, kMicFilterHistory + kUplinkFrameSamples>, kBoardChannels>;

void downsample_microphones(const float *decoded, int decoded_frames, MicFilterInput &filter,
                            float *stereo) noexcept
{
    for (int channel = 0; channel < kBoardChannels; ++channel)
        for (int frame = 0; frame < decoded_frames; ++frame)
            filter[channel][kMicFilterHistory + frame] = decoded[kBoardChannels * frame + channel];

    const int frames = decoded_frames / kDownsampleRatio;
    for (int frame = 0; frame < frames; ++frame)
    {
        const int offset = (frame + 1) * kDownsampleRatio - 1;
        std::array<float, kBoardChannels> sample{};
        for (int tap = 0; tap < kMicFilterTaps; ++tap)
        {
            sample[0] += kMicLowPass[tap] * filter[0][offset + tap];
            sample[1] += kMicLowPass[tap] * filter[1][offset + tap];
        }
        stereo[2 * frame] = sample[0];
        stereo[2 * frame + 1] = sample[1];
    }
    for (auto &input : filter)
        std::copy(input.begin() + decoded_frames, input.begin() + decoded_frames + kMicFilterHistory, input.begin());
}

std::optional<std::uint32_t> archive_number(std::string_view text)
{
    if (text.empty()) return std::nullopt;
    std::uint32_t value = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end ? std::optional(value) : std::nullopt;
}

bool archive_audio_header(FrameHeader header, bool live_replay = false)
{
    constexpr unsigned required = VOICE_CAPTURE_ID_FLAG | kIndexedUplink | VOICE_AUDIO_UP_FILTERED_STEREO_FLAG;
    constexpr unsigned relevant = required | VOICE_AUDIO_UP_RAW_STEREO_FLAG | VOICE_AUDIO_UP_PCM16_FLAG | kReplayedAudio;
    return (header.flags & relevant) == (required | (live_replay ? kReplayedAudio : 0));
}

std::uint16_t read_u16(const std::uint8_t *data)
{
    return static_cast<std::uint16_t>(data[0] | (data[1] << 8));
}

struct OpusFrameContent
{
    bool first_frame_coded = false;
    bool all_frames_coded = false;
};

OpusFrameContent opus_frame_content(const std::uint8_t *packet, opus_int32 bytes)
{
    // The decoder uses PLC/DTX for internal frames with at most one byte.
    // The common unpadded, single-frame format only has a one-byte TOC.
    if (bytes <= 2) return {};
    if ((packet[0] & 0x03) == 0) return {true, true};

    std::array<opus_int16, 48> sizes;
    const int count = opus_packet_parse(packet, bytes, nullptr, nullptr, sizes.data(), nullptr);
    if (count <= 0) return {};
    return {sizes[0] > 1, std::all_of(sizes.begin(), sizes.begin() + count,
                                     [](opus_int16 size) { return size > 1; })};
}

std::int16_t to_pcm16(float sample)
{
    const float clamped = std::max(-1.0f, std::min(1.0f, sample));
    return static_cast<std::int16_t>(clamped * 32767.0f);
}

double dbfs(double amplitude)
{
    return amplitude > 0.0 ? 20.0 * std::log10(amplitude) : -120.0;
}

constexpr double kPlaybackPeakLimit = 0.89125; // -1 dBFS
constexpr double kPlaybackLimiterReleaseSeconds = 0.012;

struct PlaybackDsp
{
    std::array<float, kMicFilterHistory> downsample_history{};
    double limiter_gain = 1.0;
    std::uint64_t peer_session = 0;
    int rate = 0;
};

float playback_gain(const float *samples, std::size_t frames, std::size_t frame_samples,
                    Esp32Audio::PlaybackLevelStatistics *levels, std::optional<double> stream_gain_db)
{
    constexpr double rms_gate = 0.01;    // -40 dBFS
    constexpr double target_rms = 0.1995; // -14 dBFS
    constexpr double maximum_gain = 4.0;  // +12 dB
    double peak = 0.0;
    double total_power = 0.0;
    std::size_t valid_samples = 0;
    double active_power = 0.0;
    std::size_t active_frames = 0;
    for (std::size_t offset = 0; offset < frames;)
    {
        const auto count = std::min(frame_samples, frames - offset);
        double power = 0.0;
        for (std::size_t i = 0; i < count; ++i)
        {
            const double sample = samples[offset + i];
            if (!std::isfinite(sample)) continue;
            peak = std::max(peak, std::abs(sample));
            power += sample * sample;
            total_power += sample * sample;
            ++valid_samples;
        }
        if (power >= count * rms_gate * rms_gate)
        {
            active_power += power;
            active_frames += count;
        }
        offset += count;
    }
    if (levels)
    {
        levels->pre_gain_peak_dbfs = dbfs(peak);
        levels->pre_gain_rms_dbfs = valid_samples == 0 ? -120.0 : dbfs(std::sqrt(total_power / valid_samples));
        levels->active_pre_gain_rms_dbfs = active_frames == 0 ? -120.0 : dbfs(std::sqrt(active_power / active_frames));
    }
    if (stream_gain_db) return static_cast<float>(std::pow(10.0, *stream_gain_db / 20.0));
    if (active_frames == 0) return 1.0f;
    const double rms = std::sqrt(active_power / active_frames);
    const double loudness_gain = std::min(maximum_gain, target_rms / rms);
    const double peak_safe_gain = peak > 0.0 ? kPlaybackPeakLimit / peak : maximum_gain;
    return static_cast<float>(std::min(loudness_gain, peak_safe_gain));
}

std::string_view utf8_prefix(std::string_view text, std::size_t maximum_bytes)
{
    std::size_t length = std::min(text.size(), maximum_bytes);
    // Back up to a character boundary if the cut lands inside a code point.
    while (length < text.size() && length > 0 && (static_cast<unsigned char>(text[length]) & 0xc0) == 0x80)
        --length;
    return text.substr(0, length);
}

std::string_view result_application(std::string_view process)
{
    if (const auto separator = process.find_last_of("\\/:"); separator != std::string_view::npos)
        process.remove_prefix(separator + 1);
    if (std::any_of(process.begin(), process.end(), [](unsigned char c) { return c < 0x20 || c == 0x7f; })) return {};
    return utf8_prefix(process, kResultAppBytes);
}

std::optional<std::string_view> automatic_capture_id(std::string_view command)
{
    constexpr std::string_view starts[]{kVadStart, kAssistantStart, kBargeStart, kAssistantBargeStart,
        kOnlineAssistantStart, kOnlineAssistantBargeStart};
    for (const auto prefix : starts)
        if (command.starts_with(prefix)) return command.substr(prefix.size());
    return std::nullopt;
}

bool is_manual_capture_start(std::string_view command)
{
    return command == "ptt_down" || command == "assistant_ptt_down" || command == "online_assistant_ptt_down" ||
           command == kCaptureBegin;
}

bool is_barge_capture_start(std::string_view command)
{
    return command.starts_with(kBargeStart) || command.starts_with(kAssistantBargeStart) ||
        command.starts_with(kOnlineAssistantBargeStart);
}

std::optional<std::uint32_t> scoped_header_id(FrameHeader header)
{
    if ((header.flags & VOICE_CAPTURE_ID_FLAG) == 0) return std::nullopt;
    return header.timestamp_ms;
}
} // namespace

struct Esp32Audio::Impl
{
    Impl(UplinkClock clock, UplinkControlSender send_control)
        : uplink_clock(std::move(clock)), uplink_control_sender(std::move(send_control)) {}
    ReceiveClock::time_point uplink_now() const
    {
        return uplink_clock ? uplink_clock() : ReceiveClock::now();
    }
    bool send_uplink_control(const std::string &command)
    {
        return uplink_control_sender ? uplink_control_sender(command) : link.send_text(FrameType::Control, command);
    }

    const UplinkClock uplink_clock;
    const UplinkControlSender uplink_control_sender;
    AudioLink link;
    OpusDecoder *decoder = nullptr;
    OpusEncoder *encoder = nullptr;
    int encoder_rate = 0;
    std::uint64_t encoder_session = 0;
    std::uint64_t encoder_generation = 0;

    mutable std::mutex statistics_mutex;
    Statistics stats;
    CaptureStatistics capture_stats;
    std::optional<std::uint32_t> capture_stats_id;
    std::condition_variable capture_finish_cv;
    std::optional<std::uint32_t> capture_finish_id;
    std::uint64_t capture_finish_generation = 0;
    bool capture_finish_supported = false;
    bool capture_finish_tagged = false;
    bool capture_finish_ended = false;
    // Protected by statistics_mutex. Reliable frames never use the live decoder.
    struct CaptureArchive
    {
        enum class Phase { Collecting, Waiting, Receiving, Complete, Invalid };
        struct Packet
        {
            std::uint32_t offset = 0;
            std::uint16_t size = 0;
            bool live_replay = false;
        };
        explicit CaptureArchive(std::uint32_t capture_id, const OpusDecoder *decoder = nullptr) : id(capture_id)
        {
            packets.reserve(VOICE_QUIC_ARCHIVE_MAX_BYTES);
            // The board encoder keeps its history across capture boundaries.
            // libopus supports copying the contiguous decoder state.
            if (decoder)
            {
                decoder_state.resize(opus_decoder_get_size(kBoardChannels));
                std::memcpy(decoder_state.data(), decoder, decoder_state.size());
            }
        }
        std::uint32_t id;
        std::uint16_t expected_frames = 0;
        Phase phase = Phase::Collecting;
        std::string_view invalid_reason = "invalid_reply";
        std::optional<std::uint16_t> last_repair;
        std::size_t missing = 0;
        std::array<Packet, VOICE_QUIC_ARCHIVE_MAX_FRAMES> index{};
        std::vector<std::uint8_t> packets;
        std::vector<std::uint8_t> decoder_state;

        bool add(std::uint16_t sequence, const std::uint8_t *data, std::size_t size, bool live_replay = false)
        {
            if (sequence >= index.size() || index[sequence].size != 0 || size == 0 ||
                size > kMaxQueuedOpusBytes || size > VOICE_QUIC_ARCHIVE_MAX_BYTES - packets.size() ||
                opus_packet_get_nb_samples(data, static_cast<opus_int32>(size), kUplinkRate) != kUplinkFrameSamples)
                return false;
            index[sequence] = {static_cast<std::uint32_t>(packets.size()), static_cast<std::uint16_t>(size), live_replay};
            packets.insert(packets.end(), data, data + size);
            return true;
        }
    };
    std::optional<CaptureArchive> capture_archive;
    std::condition_variable capture_archive_cv;
    bool capture_archive_enabled = false;

    std::int64_t start_frame = 0;
    std::uint16_t next_audio_index = 0;
    std::string capture_start_control;
    std::optional<std::uint32_t> last_vad_id;
    // Latched by the first accepted tagged start and cleared when the peer changes.
    std::optional<std::uint32_t> last_scoped_capture_id;
    std::optional<std::uint32_t> acknowledged_report;
    std::atomic<bool> capture_report_supported{false};
    // Zero means no auto grant. The ID is shifted by one to reserve that value.
    std::atomic<std::uint64_t> granted_capture{0};
    bool capture_ended = false;
    bool decoded_in_capture = false;
    bool decoder_celt_only = false;
    bool first_audio_ack_sent = false;
    bool audio_repair_supported = false;
    bool quic_transport = false;
    bool adaptive_opus_jitter_enabled = false;
    bool pcm16_uplink_enabled = false;
    bool capture_pcm16 = false;
    unsigned consecutive_concealed = 0;
    UplinkStereo uplink_stereo = UplinkStereo::Legacy;
    bool capture_direction_diagnostics = false;
    int real_stereo_history = 0;

    struct QueuedAudio
    {
        FrameHeader header{};
        std::array<std::uint8_t, VOICE_PCM16_UP_FRAME_BYTES> payload{};
        std::optional<detail::Pcm16UplinkFrame> pcm16;
        std::size_t size = 0;
        ReceiveClock::time_point observed_at;
        ReceiveClock::time_point deadline;
        bool out_of_order = false;
    };
    struct QueuedReport
    {
        std::uint32_t id;
        std::uint16_t offered;
        std::uint16_t dma_overflows;
        ReceiveClock::time_point observed_at;
        ReceiveClock::time_point deadline;
        bool sends_end_ack = true; // A four-byte status is followed by a separate control.
        bool end_received = false;
    };
    struct RepairRequest
    {
        std::uint16_t first;
        unsigned count;
        ReceiveClock::time_point retry_at;
        ReceiveClock::time_point deadline;
        bool sent = false;
        bool retried = false;
    };
    // Only the link receive thread accesses the reorder window and its timers.
    std::array<std::optional<QueuedAudio>, kRepairQueueFrames> pending_audio{};
    std::optional<QueuedReport> pending_report;
    std::optional<RepairRequest> repair;
    std::optional<detail::OpusJitterBuffer> opus_jitter;

    std::array<float, kUplinkFrameSamples * kBoardChannels> decode_buffer{}; // interleaved stereo
    UplinkProbeSink uplink_probe_sink;
    MicFilterInput mic_filter_input{};
    std::array<audio::MicrophoneCalibration, kBoardChannels> mic_calibration{};
    std::optional<audio::DirectionalMixCalibration> directional_mix;
    audio::StereoSpatialBeamformer spatial_beamformer;
    std::array<float, kSinkFrameSamples> mono_buffer{};
    std::array<float, kSinkFrameSamples * kBoardChannels> stereo_buffer{};
    std::vector<std::uint8_t> encoded;

    // Downlink playback: play() enqueues PCM and returns, the player thread
    // encodes and paces the frames. Keeping the pacing off the caller's thread
    // stops TTS playback from blocking transcription results.
    struct PlaybackItem
    {
        std::vector<std::int16_t> pcm;
        AudioPlaybackTarget target;
        int rate = kPlaybackRate;
    };
    std::thread player;
    std::mutex playback_input_mutex;
    mutable std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<PlaybackItem> queue;
    PlaybackDsp playback_dsp;
    bool quic_full_rate_playback = false;
    std::atomic<bool> player_stop{false};
    std::uint64_t playback_generation = 0;
    std::atomic<bool> player_busy{false};
    bool have_deadline = false;
    std::chrono::steady_clock::time_point deadline{};

    struct TranscriptCompletion
    {
        std::function<bool()> current;
        std::optional<bool> delivered;
    };
    struct TranscriptResult
    {
        std::uint64_t id;
        std::uint8_t status;
        std::string text;
        std::string application;
        std::shared_ptr<TranscriptCompletion> completion;
    };
    std::mutex result_mutex;
    std::condition_variable result_ready;
    std::thread result_sender;
    std::optional<TranscriptResult> pending_result;
    std::uint64_t result_session = 0;
    std::uint64_t last_result_id = 0;
    std::uint64_t result_ack_id = 0;
    std::uint16_t result_ack_offset = 0;
    bool result_acknowledged = false;
    bool result_supported = false;
    bool result_stopping = false;
    std::atomic<std::uint8_t> assistant_capabilities{0};
    std::atomic<bool> assistant_streaming{false};

    void reset_mic_filters();
    void set_uplink_stereo(UplinkStereo mode);
    void reset_uplink();
    bool handle_capture_control(std::string_view command, std::optional<std::uint32_t> capture_id = std::nullopt,
                                bool pcm16 = false);
    bool matches_capture_end(std::string_view command) const;
    bool newer_scoped_capture(std::uint32_t capture_id) const;
    void emit_decoded(int decoded, const StereoMicSink &sink, bool from_packet, bool coded_stereo = false);
    void conceal(unsigned count, const StereoMicSink &sink, const std::uint8_t *next_packet = nullptr, opus_int32 size = 0);
    unsigned audio_gap(std::uint16_t sequence) const;
    void record_opus_gap(unsigned count); // statistics_mutex held, before advancing next_audio_index.
    void clear_pending_uplink();
    bool repair_capture_active() const;
    std::chrono::milliseconds uplink_wait(bool repair_enabled) const;
    void record_adaptive_jitter_wait(std::chrono::milliseconds wait);
    void observe_opus_jitter(FrameHeader header, ReceiveClock::time_point now, bool repair_enabled);
    bool accepts_replay(std::uint16_t sequence) const;
    void advance_pcm16_timeline(unsigned count);
    void skip_pcm16_frames(unsigned count, bool incomplete = false);
    void acknowledge_first_audio(bool indexed);
    void receive_pcm16(FrameHeader header, std::span<const std::uint8_t> part, const StereoMicSink &sink);
    void decode_pcm16(FrameHeader header, const std::uint8_t *payload, unsigned gap, const StereoMicSink &sink);
    void service_audio_repair(ReceiveClock::time_point now);
    void decode_audio(FrameHeader header, const std::uint8_t *payload, std::size_t size, const StereoMicSink &sink);
    void receive_audio(FrameHeader header, const std::uint8_t *payload, std::size_t size, const StereoMicSink &sink);
    void drain_pending_audio(ReceiveClock::time_point now, const StereoMicSink &sink, bool force = false,
                             std::optional<std::uint16_t> before_sequence = std::nullopt);
    bool finish_capture_status(std::uint16_t offered, std::uint16_t dma_overflows, const StereoMicSink &sink);
    void receive_capture_report(const std::uint8_t *payload, std::size_t size);
    void queue_capture_report(std::uint32_t id, std::uint16_t offered, std::uint16_t dma_overflows,
                              bool sends_end_ack);
    bool service_uplink_timers(const StereoMicSink &sink, const ControlSink &control);
    void play_item(const PlaybackItem &item, std::uint64_t generation, HANDLE timer);
    void player_loop();
    void set_result_capability(bool supported, bool new_session = false);
    void discard_pending_result();
    void queue_result(TranscriptDelivery delivery, std::string_view text, std::string_view application,
                      std::shared_ptr<TranscriptCompletion> completion = {});
    bool receive_result_ack(std::string_view value);
    void send_results();
};

Esp32Audio::Esp32Audio() : Esp32Audio(UplinkClock{}) {}

Esp32Audio::Esp32Audio(UplinkClock clock) : Esp32Audio(std::move(clock), {}) {}

Esp32Audio::Esp32Audio(UplinkClock clock, UplinkControlSender send_uplink_control)
    : impl_(std::make_unique<Impl>(std::move(clock), std::move(send_uplink_control))) {}

Esp32Audio::~Esp32Audio()
{
    stop();
}

void Esp32Audio::Impl::reset_mic_filters()
{
    for (auto &input : mic_filter_input) std::fill_n(input.begin(), kMicFilterHistory, 0.0f);
    spatial_beamformer.reset();
    real_stereo_history = 0;
    uplink_stereo = UplinkStereo::Legacy;
}

void Esp32Audio::Impl::set_uplink_stereo(UplinkStereo mode)
{
    if (uplink_stereo != mode)
    {
        spatial_beamformer.reset();
        real_stereo_history = 0;
        uplink_stereo = mode;
    }
}

void Esp32Audio::Impl::reset_uplink()
{
    opus_decoder_ctl(decoder, OPUS_RESET_STATE);
    decoder_celt_only = false;
    reset_mic_filters();
}

bool Esp32Audio::Impl::newer_scoped_capture(std::uint32_t capture_id) const
{
    if (!last_scoped_capture_id) return true;
    const auto distance = capture_id - *last_scoped_capture_id;
    return distance != 0 && distance < 0x80000000u;
}

bool Esp32Audio::Impl::matches_capture_end(std::string_view command) const
{
    return (command == "ptt_up" && is_manual_capture_start(capture_start_control)) ||
        (command.starts_with(kVadEnd) && automatic_capture_id(capture_start_control) == command.substr(kVadEnd.size()));
}

bool Esp32Audio::Impl::handle_capture_control(std::string_view command, std::optional<std::uint32_t> capture_id,
                                             bool pcm16)
{
    const auto automatic = automatic_capture_id(command);
    const bool starting = is_manual_capture_start(command) || automatic.has_value();
    if (starting)
    {
        if (pcm16 && (!pcm16_uplink_enabled || !capture_id)) return false;
        if (!capture_id && (last_scoped_capture_id || command == kCaptureBegin)) return false;
        if (capture_id && !newer_scoped_capture(*capture_id))
        {
            // Only the current automatic start is retryable: the host may
            // need to resend its grant without clearing the received PCM.
            return automatic && capture_id == last_scoped_capture_id && pcm16 == capture_pcm16 &&
                   !capture_ended && capture_start_control == command;
        }
    }
    if (automatic)
    {
        const auto value = *automatic;
        const auto *end = value.data() + value.size();
        std::uint32_t id = 0;
        const auto parsed = std::from_chars(value.data(), end, id);
        if (parsed.ec != std::errc{} || parsed.ptr != end || (capture_id && *capture_id != id)) return false;
        if (!capture_id && last_vad_id)
        {
            const auto distance = id - *last_vad_id;
            // A retry of the active start must reach Voice so it can resend
            // the grant. Replayed starts from finished captures stay closed.
            if (distance == 0) return !capture_ended && capture_start_control == command;
            if (distance >= 0x80000000u) return false;
        }
        if (is_barge_capture_start(command) && !capture_ended &&
            (is_manual_capture_start(capture_start_control) ||
             (last_vad_id && automatic_capture_id(capture_start_control) &&
              granted_capture.load() == static_cast<std::uint64_t>(*last_vad_id) + 1)))
        {
            // Do not reset the decoder or abandon a valid capture before Voice
            // ever gets a chance to reject a competing interruption.
            link.send_text(FrameType::Control, "vad_capture_reject:" + std::to_string(id));
            return false;
        }
        last_vad_id = id;
    }
    if (starting)
    {
        if (!capture_id && capture_start_control == command) return true;
        last_scoped_capture_id = capture_id;
        capture_start_control = command;
        granted_capture.store(0);
        capture_ended = false;
        next_audio_index = 0;
        decoded_in_capture = false;
        first_audio_ack_sent = false;
        consecutive_concealed = 0;
        capture_pcm16 = pcm16;
        clear_pending_uplink();
        if (adaptive_opus_jitter_enabled && capture_id && automatic_capture_id(command) && !pcm16)
            opus_jitter.emplace();
        reset_mic_filters();
        std::lock_guard lock(statistics_mutex);
        capture_stats = {};
        capture_stats_id = automatic ? last_vad_id : capture_id;
        capture_stats.pcm16_uplink = pcm16;
        capture_finish_id = automatic ? last_vad_id : std::nullopt;
        ++capture_finish_generation;
        capture_finish_tagged = capture_id.has_value();
        capture_finish_ended = false;
        capture_archive.reset();
        if (capture_archive_enabled && automatic && capture_id && !pcm16)
        {
            try { capture_archive.emplace(*capture_id, decoder); }
            catch (const std::bad_alloc &) { /* Live capture remains available. */ }
        }
        capture_finish_cv.notify_all();
        capture_archive_cv.notify_all();
        return true;
    }
    const bool manual_end = command == "ptt_up";
    const bool automatic_end = command.starts_with(kVadEnd);
    const bool matching_end = matches_capture_end(command);
    if ((manual_end || automatic_end) && (capture_id || last_scoped_capture_id) &&
        (capture_id != last_scoped_capture_id || capture_ended || !matching_end)) return false;
    if (command == "link_lost" || matching_end)
    {
        capture_start_control.clear();
        granted_capture.store(0);
        capture_ended = true;
        clear_pending_uplink();
        capture_pcm16 = false;
        if (command == "link_lost")
        {
            last_vad_id.reset();
            last_scoped_capture_id.reset();
            acknowledged_report.reset();
            capture_report_supported.store(false);
            audio_repair_supported = false;
            set_result_capability(false, true);
            assistant_capabilities.store(0);
            assistant_streaming.store(false);
            reset_uplink();
        }
        {
            std::lock_guard lock(statistics_mutex);
            if (command == "link_lost")
            {
                capture_finish_supported = false;
                capture_stats_id.reset();
                capture_finish_id.reset();
                ++capture_finish_generation;
                capture_archive_enabled = false;
                capture_archive.reset();
            }
            capture_finish_ended = true;
        }
        capture_finish_cv.notify_all();
        capture_archive_cv.notify_all();
    }
    return true;
}

void Esp32Audio::Impl::emit_decoded(int decoded, const StereoMicSink &sink, bool from_packet, bool coded_stereo)
{
    const int frames = decoded / kDownsampleRatio;
    downsample_microphones(decode_buffer.data(), decoded, mic_filter_input, stereo_buffer.data());

    using Mode = audio::StereoBeamformerFrameMode;
    using Processing = audio::StereoBeamformerProcessing;
    const auto sample_count = static_cast<std::size_t>(frames);
    const auto mono = std::span(mono_buffer).first(sample_count);
    const bool independent_channels = uplink_stereo != UplinkStereo::Legacy;
    const bool real_stereo = independent_channels && coded_stereo && from_packet;
    // Even a coded packet can carry the downsampler's history from a preceding PLC frame.
    const bool clean_stereo = real_stereo && real_stereo_history == kMicFilterHistory;
    real_stereo_history = real_stereo ? std::min(kMicFilterHistory, real_stereo_history + decoded) : 0;
    const bool measure_direction = clean_stereo &&
        (capture_direction_diagnostics || (uplink_stereo == UplinkStereo::BoardFiltered && directional_mix));
    const auto processing = uplink_stereo == UplinkStereo::Raw ? Processing::Adaptive : Processing::CalibrationOnly;
    const auto spatial_mode = independent_channels ? spatial_beamformer.process_frame(
        std::span(stereo_buffer).first(sample_count * 2), mono, from_packet, measure_direction, processing)
        : Mode::Balanced;
    double spatial_input_sum_squares = 0.0;
    double spatial_output_sum_squares = 0.0;
    double spatial_correction_sum_squares = 0.0;
    for (int frame = 0; frame < frames; ++frame)
    {
        const float raw = 0.5f * (stereo_buffer[2 * frame] + stereo_buffer[2 * frame + 1]);
        if (!independent_channels) mono_buffer[frame] = raw;
        const float processed = mono_buffer[frame];
        spatial_input_sum_squares += static_cast<double>(raw) * raw;
        spatial_output_sum_squares += static_cast<double>(processed) * processed;
        const double correction = static_cast<double>(raw) - processed;
        spatial_correction_sum_squares += correction * correction;
    }
    if (from_packet)
    {
        double left_sum_squares = 0.0, right_sum_squares = 0.0, stereo_sum_products = 0.0;
        for (int frame = 0; frame < frames; ++frame)
        {
            const double left = stereo_buffer[2 * frame];
            const double right = stereo_buffer[2 * frame + 1];
            left_sum_squares += left * left;
            right_sum_squares += right * right;
            stereo_sum_products += left * right;
        }
        std::lock_guard lock(statistics_mutex);
        capture_stats.stereo_samples += static_cast<std::uint64_t>(frames);
        if (uplink_stereo == UplinkStereo::Raw && coded_stereo && sink)
            capture_stats.raw_stereo_coded_samples += static_cast<std::uint64_t>(frames);
        capture_stats.left_sum_squares += left_sum_squares;
        capture_stats.right_sum_squares += right_sum_squares;
        capture_stats.stereo_sum_products += stereo_sum_products;
        capture_stats.spatial_input_sum_squares += spatial_input_sum_squares;
        capture_stats.spatial_output_sum_squares += spatial_output_sum_squares;
        capture_stats.spatial_correction_sum_squares += spatial_correction_sum_squares;
        if (spatial_mode == Mode::SpeechProtected) ++capture_stats.spatial_speech_blocks;
        if (spatial_mode == Mode::NoiseCandidate) ++capture_stats.spatial_noise_blocks;
        if (spatial_mode == Mode::PairFallback) ++capture_stats.spatial_fallback_blocks;
        if (measure_direction)
        {
            if (spatial_beamformer.directional_mix_applied()) ++capture_stats.directional_mix_blocks;
            if (const auto direction = spatial_beamformer.direction_estimate())
            {
                ++capture_stats.direction_blocks;
                const double lag = direction->lag_samples;
                capture_stats.direction_lag_sum += lag;
                capture_stats.direction_lag_sum_squares += lag * lag;
                capture_stats.direction_coherence_sum += direction->coherence;
            }
        }
    }
    else if (spatial_mode == Mode::Synthetic)
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.spatial_synthetic_blocks;
    }
    if (sink)
    {
        if (uplink_probe_sink && frames > 0)
            uplink_probe_sink(decode_buffer.data(), static_cast<std::size_t>(decoded));
        sink(mono_buffer.data(), stereo_buffer.data(), sample_count, start_frame);
    }
    start_frame += frames;
}

bool Esp32Audio::set_microphone_calibration(const std::array<audio::MicrophoneCalibration, 2> &calibration) noexcept
{
    if (impl_->link.running() || !impl_->spatial_beamformer.set_calibration(calibration)) return false;
    impl_->mic_calibration = calibration;
    return true;
}

bool Esp32Audio::set_directional_mix(std::optional<audio::DirectionalMixCalibration> calibration) noexcept
{
    if (impl_->link.running() || !impl_->spatial_beamformer.set_directional_mix(calibration)) return false;
    impl_->directional_mix = calibration;
    return true;
}

bool Esp32Audio::set_direction_diagnostics(bool enabled) noexcept
{
    if (impl_->link.running()) return false;
    impl_->capture_direction_diagnostics = enabled;
    return true;
}

bool Esp32Audio::set_uplink_probe_sink(UplinkProbeSink sink)
{
    if (impl_->link.running()) return false;
    impl_->uplink_probe_sink = std::move(sink);
    return true;
}

void Esp32Audio::Impl::conceal(unsigned count, const StereoMicSink &sink, const std::uint8_t *next_packet, opus_int32 size)
{
    if (count == 0) return;

    const bool over_budget = count > kMaxConcealedFrames - consecutive_concealed;
    const auto has_full_fec = [&] {
        return next_packet && opus_packet_get_samples_per_frame(next_packet, kUplinkRate) == kUplinkFrameSamples &&
            opus_packet_has_lbrr(next_packet, size) == 1;
    };
    unsigned unrecovered = 0;
    if (!decoded_in_capture || over_budget)
    {
        // The next QUIC packet can protect only the frame immediately before it.
        // Skip the older gap (or a cold onset) without synthesizing PLC audio.
        const bool recover_last = decoded_in_capture && quic_transport && has_full_fec();
        unrecovered = count - static_cast<unsigned>(recover_last);
        start_frame += static_cast<std::int64_t>(unrecovered) * kSinkFrameSamples;
        decoded_in_capture = false;
        const auto stereo = uplink_stereo;
        reset_uplink();
        if (recover_last) set_uplink_stereo(stereo);
        consecutive_concealed = 0;
        count = static_cast<unsigned>(recover_last);
    }

    unsigned emitted = 0;
    unsigned fec_decode_output = 0;
    unsigned plc_concealed = 0;
    unsigned fec_attempts = 0;
    unsigned plc_attempts = 0;
    ReceiveClock::duration fec_time{};
    ReceiveClock::duration plc_time{};
    for (unsigned i = 0; i < count; ++i)
    {
        int decoded = 0;
        bool used_fec = false;
        // Opus can return successful PLC for a FEC request. Only ask for FEC
        // with a full-frame LBRR packet and a decoder that can use it.
        if (i + 1 == count && !decoder_celt_only && (over_budget || has_full_fec()))
        {
            const auto started = ReceiveClock::now();
            decoded = opus_decode_float(decoder, next_packet, size, decode_buffer.data(), kUplinkFrameSamples, 1);
            fec_time += ReceiveClock::now() - started;
            ++fec_attempts;
            used_fec = decoded == kUplinkFrameSamples;
            if (!used_fec) decoded = 0;
        }
        if (decoded <= 0 && !over_budget)
        {
            const auto started = ReceiveClock::now();
            decoded = opus_decode_float(decoder, nullptr, 0, decode_buffer.data(), kUplinkFrameSamples, 0);
            plc_time += ReceiveClock::now() - started;
            ++plc_attempts;
        }
        if (decoded > 0)
        {
            emit_decoded(decoded, sink, false);
            ++emitted;
            if (used_fec) ++fec_decode_output;
            else ++plc_concealed;
        }
        else
        {
            start_frame += kSinkFrameSamples;
            reset_uplink();
            ++unrecovered;
        }
    }
    consecutive_concealed += count;
    std::lock_guard lock(statistics_mutex);
    capture_stats.frames_concealed += emitted;
    capture_stats.frames_fec_decode_output += fec_decode_output;
    capture_stats.frames_plc_concealed += plc_concealed;
    capture_stats.fec_decode_attempts += fec_attempts;
    capture_stats.plc_decode_attempts += plc_attempts;
    capture_stats.fec_decode_us += std::chrono::duration_cast<std::chrono::microseconds>(fec_time).count();
    capture_stats.plc_decode_us += std::chrono::duration_cast<std::chrono::microseconds>(plc_time).count();
    capture_stats.frames_unrecovered += unrecovered;
}

unsigned Esp32Audio::Impl::audio_gap(std::uint16_t sequence) const
{
    return static_cast<std::uint16_t>(sequence - next_audio_index);
}

void Esp32Audio::Impl::record_opus_gap(unsigned count)
{
    if (count == 0) return;
    capture_stats.frames_missing += count;
    if (count > capture_stats.longest_opus_gap_frames)
    {
        // The receiver accepts only forward distances inside the uint16_t half range.
        capture_stats.longest_opus_gap_frames = static_cast<std::uint16_t>(count);
        capture_stats.longest_opus_gap_start_sequence = next_audio_index;
    }
}

void Esp32Audio::Impl::clear_pending_uplink()
{
    for (auto &item : pending_audio) item.reset();
    pending_report.reset();
    repair.reset();
    opus_jitter.reset();
}

bool Esp32Audio::Impl::repair_capture_active() const
{
    return !capture_pcm16 && audio_repair_supported && capture_report_supported.load() && !capture_ended && last_vad_id &&
           automatic_capture_id(capture_start_control) &&
           granted_capture.load() == static_cast<std::uint64_t>(*last_vad_id) + 1;
}

std::chrono::milliseconds Esp32Audio::Impl::uplink_wait(bool repair_enabled) const
{
    if (opus_jitter) return opus_jitter->wait(repair_enabled);
    return repair_enabled ? kRepairWait : kReorderWait;
}

void Esp32Audio::Impl::record_adaptive_jitter_wait(std::chrono::milliseconds wait)
{
    if (!opus_jitter) return;
    std::lock_guard lock(statistics_mutex);
    capture_stats.adaptive_jitter_wait_max_ms =
        std::max(capture_stats.adaptive_jitter_wait_max_ms, static_cast<unsigned>(wait.count()));
}

void Esp32Audio::Impl::observe_opus_jitter(FrameHeader header, ReceiveClock::time_point now, bool repair_enabled)
{
    if (!opus_jitter || (header.flags & (kReplayedAudio | kFirstFrameAge)) != 0 ||
        !opus_jitter->observe(header.sequence, header.timestamp_ms, now)) return;

    const auto wait = uplink_wait(repair_enabled);
    bool extended = false;
    const auto extend = [&](auto &item) {
        const auto until = item.observed_at + wait;
        if (now < item.deadline && item.deadline < until)
        {
            item.deadline = until;
            extended = true;
        }
    };
    if (wait > (repair_enabled ? kRepairWait : kReorderWait))
    {
        for (auto &item : pending_audio)
            if (item) extend(*item);
        if (pending_report && pending_report->offered != next_audio_index) extend(*pending_report);
    }

    std::lock_guard lock(statistics_mutex);
    capture_stats.adaptive_jitter_samples = opus_jitter->sample_count();
    capture_stats.adaptive_jitter_peak_ms = opus_jitter->peak_delay_ms();
    if (extended)
        capture_stats.adaptive_jitter_wait_max_ms =
            std::max(capture_stats.adaptive_jitter_wait_max_ms, static_cast<unsigned>(wait.count()));
}

bool Esp32Audio::Impl::accepts_replay(std::uint16_t sequence) const
{
    return repair_capture_active() && repair && repair->sent &&
           uplink_now() < repair->deadline &&
           static_cast<std::uint16_t>(sequence - repair->first) < repair->count;
}

void Esp32Audio::Impl::service_audio_repair(ReceiveClock::time_point now)
{
    if (!repair_capture_active()) return;
    unsigned missing = 0x8000;
    auto repair_deadline = ReceiveClock::time_point::max();
    auto gap_observed_at = ReceiveClock::time_point::max();
    const auto consider = [&](std::uint16_t next_known, ReceiveClock::time_point observed_at, ReceiveClock::time_point expires) {
        const auto gap = audio_gap(next_known);
        if (gap == 0 || gap >= 0x8000) return;
        missing = std::min(missing, gap);
        gap_observed_at = std::min(gap_observed_at, observed_at);
        repair_deadline = std::min(repair_deadline, expires);
    };
    for (const auto &item : pending_audio)
        if (item) consider(item->header.sequence, item->observed_at, item->deadline);
    if (pending_report) consider(pending_report->offered, pending_report->observed_at, pending_report->deadline);

    if (repair && static_cast<std::uint16_t>(next_audio_index - repair->first) >= repair->count)
        repair.reset();
    if (missing > kRepairWindowFrames || repair_deadline <= now)
        return;
    const bool waiting_for_reorder = opus_jitter ? now < gap_observed_at + kRepairReorderGrace
                                               : repair_deadline - now > kRepairWait - kRepairReorderGrace;
    if (waiting_for_reorder)
        return;
    if (quic_transport)
    {
        const auto path = link.quic_statistics();
        if (path && path->smoothed_rtt_us != 0 &&
            repair_deadline - now <= std::chrono::microseconds(path->smoothed_rtt_us) + kQuicRepairMargin)
            return;
    }

    if (!repair)
    {
        // Request a prefix within the board's per-request limit. The queued
        // packet's deadline also bounds any requests for the remaining gap.
        missing = std::min(missing, kRepairMaxFrames);
        repair = RepairRequest{next_audio_index, missing, now + kRepairRetryDelay, repair_deadline};
    }
    else
    {
        if (opus_jitter) repair->deadline = repair_deadline;
        if (repair->retried || repair->retry_at > now || repair_deadline - now < kRepairReorderGrace) return;
        repair->retried = true;
        const unsigned already_consumed = static_cast<std::uint16_t>(next_audio_index - repair->first);
        missing = std::min(missing, repair->count - already_consumed);
    }
    const auto command = "vad_audio_nack:" + std::to_string(*last_vad_id) + ":" +
                         std::to_string(next_audio_index) + ":" + std::to_string(missing);
    if (send_uplink_control(command))
    {
        repair->sent = true;
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.repair_requests;
    }
}

void Esp32Audio::Impl::drain_pending_audio(ReceiveClock::time_point now, const StereoMicSink &sink, bool force,
                                         std::optional<std::uint16_t> before_sequence)
{
    while (true)
    {
        auto nearest = pending_audio.end();
        unsigned gap = before_sequence ? audio_gap(*before_sequence) : 0x8000;
        bool expired = false;
        for (auto it = pending_audio.begin(); it != pending_audio.end(); ++it)
        {
            if (!*it) continue;
            expired |= (*it)->deadline <= now;
            const unsigned candidate = audio_gap((*it)->header.sequence);
            if (candidate < gap)
            {
                nearest = it;
                gap = candidate;
            }
        }
        if (nearest == pending_audio.end()) return;
        const auto &packet = **nearest;
        const bool complete = !packet.pcm16 || packet.pcm16->complete();
        if ((gap != 0 || !complete) && !force && !expired) return;
        {
            std::lock_guard lock(statistics_mutex);
            if (gap == 0 && complete && (!packet.pcm16 || packet.out_of_order)) ++capture_stats.frames_reordered;
            else if (expired && (gap != 0 || !complete)) ++capture_stats.reorder_timeouts;
        }
        if (!packet.pcm16) decode_audio(packet.header, packet.payload.data(), packet.size, sink);
        else if (complete) decode_pcm16(packet.header, packet.payload.data(), gap, sink);
        else
        {
            next_audio_index = static_cast<std::uint16_t>(packet.header.sequence + 1);
            skip_pcm16_frames(gap + 1, true);
        }
        nearest->reset();
    }
}

void Esp32Audio::Impl::receive_audio(FrameHeader header, const std::uint8_t *payload, std::size_t size,
                                    const StereoMicSink &sink)
{
    const bool scoped = (header.flags & VOICE_CAPTURE_ID_FLAG) != 0;
    if (quic_transport && scoped && size > VOICE_CAPTURE_ID_BYTES && archive_audio_header(header))
    {
        const auto id = voice_capture_read_id(payload);
        std::lock_guard lock(statistics_mutex);
        if (capture_archive && capture_archive->id == id && capture_archive->phase == CaptureArchive::Phase::Collecting)
            capture_archive->add(header.sequence, payload + VOICE_CAPTURE_ID_BYTES, size - VOICE_CAPTURE_ID_BYTES);
    }
    if (scoped != last_scoped_capture_id.has_value() ||
        (scoped && (capture_ended || !(header.flags & kIndexedUplink) || size <= VOICE_CAPTURE_ID_BYTES ||
                    voice_capture_read_id(payload) != *last_scoped_capture_id)))
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.late_or_duplicate;
        return;
    }
    if (scoped)
    {
        payload += VOICE_CAPTURE_ID_BYTES;
        size -= VOICE_CAPTURE_ID_BYTES;
    }

    const bool pcm16 = (header.flags & VOICE_AUDIO_UP_PCM16_FLAG) != 0;
    if (pcm16 != capture_pcm16)
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.decode_errors;
        ++stats.decode_errors;
        return;
    }
    if (pcm16)
    {
        receive_pcm16(header, {payload, size}, sink);
        return;
    }

    if ((header.flags & kReplayedAudio) != 0 &&
        (!(header.flags & kIndexedUplink) || !accepts_replay(header.sequence)))
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.late_or_duplicate;
        return;
    }
    // Automatic Wi-Fi reports negotiate the reorder window. Manual QUIC
    // captures also reorder their tail once a final report is pending.
    if (!(header.flags & kIndexedUplink) ||
        (!pending_report && !(capture_report_supported.load() && automatic_capture_id(capture_start_control))))
    {
        decode_audio(header, payload, size, sink);
        return;
    }

    const auto now = uplink_now();
    const unsigned gap = audio_gap(header.sequence);
    const bool beyond_end = pending_report && gap < 0x8000 && gap >= audio_gap(pending_report->offered);
    const bool queued = std::any_of(pending_audio.begin(), pending_audio.end(), [&header](const auto &item) {
        return item && item->header.sequence == header.sequence;
    });
    const bool repair_enabled = repair_capture_active();
    if (opus_jitter && !beyond_end && !queued && size != 0 && size <= kMaxQueuedOpusBytes &&
        opus_packet_get_nb_samples(payload, static_cast<opus_int32>(size), kUplinkRate) == kUplinkFrameSamples)
        observe_opus_jitter(header, now, repair_enabled);
    if (gap >= 0x8000 || beyond_end || queued)
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.late_or_duplicate;
        return;
    }
    const auto window = repair_enabled ? kRepairWindowFrames : kReorderFrames;
    if (gap != 0 && gap <= window && size <= kMaxQueuedOpusBytes)
    {
        const auto slot = std::find_if(pending_audio.begin(), pending_audio.end(), [](const auto &item) { return !item; });
        if (slot != pending_audio.end())
        {
            auto &packet = slot->emplace();
            packet.header = header;
            packet.size = size;
            const auto wait = uplink_wait(repair_enabled);
            packet.observed_at = now;
            packet.deadline = now + wait;
            record_adaptive_jitter_wait(wait);
            std::copy_n(payload, size, packet.payload.data());
            return;
        }
    }
    // A full queue or a jump beyond the window forces progress. Decode
    // the queued predecessors before the incoming packet.
    if (gap != 0) drain_pending_audio(now, sink, true, header.sequence);
    decode_audio(header, payload, size, sink);
    drain_pending_audio(now, sink);
}

void Esp32Audio::Impl::receive_pcm16(FrameHeader header, std::span<const std::uint8_t> part,
                                    const StereoMicSink &sink)
{
    const auto stereo = header.flags & (VOICE_AUDIO_UP_RAW_STEREO_FLAG | VOICE_AUDIO_UP_FILTERED_STEREO_FLAG);
    if ((stereo != VOICE_AUDIO_UP_RAW_STEREO_FLAG && stereo != VOICE_AUDIO_UP_FILTERED_STEREO_FLAG) ||
        (header.flags & kReplayedAudio) != 0 || !detail::Pcm16UplinkFrame::valid_part(part))
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.decode_errors;
        ++stats.decode_errors;
        return;
    }
    const auto now = uplink_now();
    const auto gap = audio_gap(header.sequence);
    {
        std::lock_guard lock(statistics_mutex);
        if (capture_stats.have_final_status || gap >= 0x8000 ||
            (pending_report && gap >= audio_gap(pending_report->offered)))
        {
            ++capture_stats.late_or_duplicate;
            return;
        }
    }

    auto slot = std::find_if(pending_audio.begin(), pending_audio.end(), [&header](const auto &item) {
        return item && item->header.sequence == header.sequence;
    });
    if (slot == pending_audio.end())
    {
        slot = std::find_if(pending_audio.begin(), pending_audio.end(), [](const auto &item) { return !item; });
        if (slot == pending_audio.end())
        {
            std::lock_guard lock(statistics_mutex);
            ++capture_stats.late_or_duplicate;
            return;
        }
        auto &packet = slot->emplace();
        packet.pcm16.emplace();
        packet.header = header;
        packet.observed_at = now;
        packet.deadline = now + kReorderWait;
        packet.out_of_order = gap != 0;
    }
    auto &packet = **slot;
    if (packet.header.flags != header.flags || packet.header.timestamp_ms != header.timestamp_ms)
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.decode_errors;
        ++stats.decode_errors;
        return;
    }
    if (!packet.pcm16->append(packet.payload, part))
    {
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.late_or_duplicate;
        return;
    }
    drain_pending_audio(now, sink);
}

void Esp32Audio::Impl::advance_pcm16_timeline(unsigned count)
{
    if (count == 0) return;
    start_frame += static_cast<std::int64_t>(count) * kSinkFrameSamples;
    reset_mic_filters();
}

void Esp32Audio::Impl::skip_pcm16_frames(unsigned count, bool incomplete)
{
    if (count == 0) return;
    advance_pcm16_timeline(count);
    std::lock_guard lock(statistics_mutex);
    capture_stats.indexed = true;
    capture_stats.frames_missing += count;
    capture_stats.frames_unrecovered += count;
    if (incomplete) ++capture_stats.pcm16_incomplete_frames;
}

void Esp32Audio::Impl::decode_pcm16(FrameHeader header, const std::uint8_t *payload, unsigned gap,
                                   const StereoMicSink &sink)
{
    skip_pcm16_frames(gap);
    next_audio_index = static_cast<std::uint16_t>(header.sequence + 1);
    const auto stereo = (header.flags & VOICE_AUDIO_UP_FILTERED_STEREO_FLAG) != 0 ?
        UplinkStereo::BoardFiltered : UplinkStereo::Raw;
    set_uplink_stereo(stereo);
    for (std::size_t i = 0; i < decode_buffer.size(); ++i)
        decode_buffer[i] = static_cast<std::int16_t>(read_u16(payload + i * sizeof(std::int16_t))) / 32768.0f;
    {
        std::lock_guard lock(statistics_mutex);
        capture_stats.indexed = true;
        capture_stats.raw_stereo_uplink |= stereo == UplinkStereo::Raw;
        capture_stats.board_filtered_stereo_uplink |= stereo == UplinkStereo::BoardFiltered;
        ++capture_stats.frames_received;
        ++stats.frames_received;
        if (header.sequence == 0 && (header.flags & kFirstFrameAge) != 0 && header.timestamp_ms <= kMaxFirstFrameAgeMs &&
            automatic_capture_id(capture_start_control) && capture_stats.frames_received == 1 && capture_stats.frames_missing == 0)
            capture_stats.first_frame_age_ms = header.timestamp_ms;
    }
    emit_decoded(kUplinkFrameSamples, sink, true, true);
    acknowledge_first_audio(true);
}

void Esp32Audio::Impl::decode_audio(FrameHeader header, const std::uint8_t *payload, std::size_t size,
                                   const StereoMicSink &sink)
{
    const bool indexed = (header.flags & kIndexedUplink) != 0;
    const auto bytes = static_cast<opus_int32>(size);
    const bool valid_duration = !indexed ||
        (size != 0 && opus_packet_get_nb_samples(payload, bytes, kUplinkRate) == kUplinkFrameSamples);
    auto stereo = UplinkStereo::Legacy;
    if ((header.flags & VOICE_AUDIO_UP_FILTERED_STEREO_FLAG) != 0) stereo = UplinkStereo::BoardFiltered;
    else if ((header.flags & VOICE_AUDIO_UP_RAW_STEREO_FLAG) != 0) stereo = UplinkStereo::Raw;
    unsigned gap = 0;
    if (indexed)
    {
        // Serial arithmetic keeps forward progress through u16 wrap while
        // ignoring delayed or duplicate packets instead of replaying words.
        gap = audio_gap(header.sequence);
        {
            std::lock_guard lock(statistics_mutex);
            if (capture_ended || capture_stats.have_final_status || gap >= 0x8000)
            {
                ++capture_stats.late_or_duplicate;
                return;
            }
            capture_stats.indexed = true;
            record_opus_gap(gap);
            ++capture_stats.frames_received;
        }
        next_audio_index = static_cast<std::uint16_t>(header.sequence + 1);
    }
    else
    {
        if (size == 0) return;
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.frames_received;
    }

    // The next accepted packet identifies the processing for any missing
    // frames before it. Tail concealment uses the last accepted flag.
    set_uplink_stereo(stereo);
    if (stereo != UplinkStereo::Legacy)
    {
        std::lock_guard lock(statistics_mutex);
        capture_stats.raw_stereo_uplink |= stereo == UplinkStereo::Raw;
        capture_stats.board_filtered_stereo_uplink |= stereo == UplinkStereo::BoardFiltered;
    }
    const auto content = valid_duration ? opus_frame_content(payload, bytes) : OpusFrameContent{};
    conceal(gap, sink, content.first_frame_coded ? payload : nullptr, bytes);
    const int decoded = valid_duration ?
        opus_decode_float(decoder, payload, bytes, decode_buffer.data(), kUplinkFrameSamples, 0) : OPUS_INVALID_PACKET;
    {
        std::lock_guard lock(statistics_mutex);
        if (decoded > 0)
        {
            ++stats.frames_received;
            if ((header.flags & kReplayedAudio) != 0)
            {
                ++capture_stats.frames_retransmitted;
                // Keep the encoded original only after the live NACK and decode checks pass.
                if (decoded == kUplinkFrameSamples && archive_audio_header(header, true) && capture_archive &&
                    last_scoped_capture_id == capture_archive->id && capture_archive->phase == CaptureArchive::Phase::Collecting)
                    capture_archive->add(header.sequence, payload, size, true);
            }
            if (indexed && header.sequence == 0 && (header.flags & kFirstFrameAge) != 0 &&
                header.timestamp_ms <= kMaxFirstFrameAgeMs && automatic_capture_id(capture_start_control) &&
                capture_stats.frames_received == 1 && capture_stats.frames_missing == 0)
                capture_stats.first_frame_age_ms = header.timestamp_ms;
        }
        else
        {
            ++capture_stats.decode_errors;
            ++stats.decode_errors;
            stats.last_error = opus_strerror(decoded);
        }
    }
    if (decoded <= 0)
    {
        if (indexed) conceal(1, sink);
        else real_stereo_history = 0;
        return;
    }
    decoded_in_capture = true;
    decoder_celt_only = (payload[0] & 0x80) != 0; // Opus TOC marks CELT-only mode.
    consecutive_concealed = 0;
    set_uplink_stereo(stereo); // A large gap may have reset the decoder and filters.
    emit_decoded(decoded, sink, content.all_frames_coded, opus_packet_get_nb_channels(payload) == kBoardChannels);
    acknowledge_first_audio(indexed);
}

void Esp32Audio::Impl::acknowledge_first_audio(bool indexed)
{
    if (indexed && !first_audio_ack_sent && capture_report_supported.load() && last_vad_id &&
        automatic_capture_id(capture_start_control) &&
        granted_capture.load() == static_cast<std::uint64_t>(*last_vad_id) + 1)
        first_audio_ack_sent = link.send_text(FrameType::Control, "vad_audio_ack:" + std::to_string(*last_vad_id));
}

bool Esp32Audio::Impl::finish_capture_status(std::uint16_t offered, std::uint16_t dma_overflows,
                                            const StereoMicSink &sink)
{
    if (capture_ended) return false;
    const auto gap = audio_gap(offered);
    {
        std::lock_guard lock(statistics_mutex);
        if (capture_stats.have_final_status || gap >= 0x8000) return false;
        capture_stats.indexed = true;
        capture_stats.have_final_status = true;
        capture_stats.frames_offered = offered;
        if (capture_pcm16)
        {
            capture_stats.frames_missing += gap;
            capture_stats.frames_unrecovered += gap;
        }
        else record_opus_gap(gap);
        capture_stats.dma_overflows = dma_overflows;
    }
    if (capture_pcm16) advance_pcm16_timeline(gap);
    else conceal(gap, sink);
    return true;
}

void Esp32Audio::Impl::receive_capture_report(const std::uint8_t *payload, std::size_t size)
{
    if (size != 8 || !capture_report_supported.load()) return;
    const auto id = voice_capture_read_id(payload + 4);
    if (acknowledged_report == id)
    {
        // The watch may retry the report while the next capture is active.
        link.send_text(FrameType::Control, "vad_end_ack:" + std::to_string(id));
        return;
    }
    if (last_vad_id != id || pending_report || capture_ended || !automatic_capture_id(capture_start_control)) return;

    queue_capture_report(id, read_u16(payload), read_u16(payload + 2), true);
}

void Esp32Audio::Impl::queue_capture_report(std::uint32_t id, std::uint16_t offered, std::uint16_t dma_overflows,
                                          bool sends_end_ack)
{
    if (capture_ended || pending_report) return;
    const auto tail = audio_gap(offered);
    if (tail >= 0x8000) return;
    const auto now = uplink_now();
    const auto wait = uplink_wait(repair_capture_active());
    pending_report = QueuedReport{id, offered, dma_overflows, now, now + wait, sends_end_ack};
    if (tail != 0) record_adaptive_jitter_wait(wait);
    // A control stream can overtake the last datagrams. Accept the advertised
    // tail during the bounded wait, but never play beyond its final sequence.
    for (auto &item : pending_audio)
    {
        if (!item || audio_gap(item->header.sequence) < tail) continue;
        item.reset();
        std::lock_guard lock(statistics_mutex);
        ++capture_stats.late_or_duplicate;
    }
}

bool Esp32Audio::Impl::service_uplink_timers(const StereoMicSink &sink, const ControlSink &control)
{
    const auto now = uplink_now();
    const bool tail_expired = pending_report && pending_report->deadline <= now;
    drain_pending_audio(now, sink, tail_expired);
    service_audio_repair(now);
    if (pending_report && (pending_report->offered == next_audio_index || tail_expired))
    {
        const auto report = *pending_report;
        pending_report.reset();
        if (tail_expired && report.offered != next_audio_index)
        {
            std::lock_guard lock(statistics_mutex);
            ++capture_stats.reorder_timeouts;
        }
        if (finish_capture_status(report.offered, report.dma_overflows, sink) && (report.sends_end_ack || report.end_received))
        {
            const auto id = std::to_string(report.id);
            const std::string end = is_manual_capture_start(capture_start_control) ? "ptt_up" : "vad_end:" + id;
            handle_capture_control(end, last_scoped_capture_id);
            if (report.sends_end_ack)
            {
                acknowledged_report = report.id;
                link.send_text(FrameType::Control, "vad_end_ack:" + id);
            }
            if (control) control(end.data(), end.size());
        }
    }
    return pending_report.has_value() || std::any_of(pending_audio.begin(), pending_audio.end(),
        [](const auto &item) { return item.has_value(); });
}

bool Esp32Audio::start(const AudioLinkConfig &config, MicSink sink, ControlSink control, std::string *error)
{
    if (!sink) return start_with_stereo(config, {}, std::move(control), error);
    return start_with_stereo(config,
        [sink = std::move(sink)](const float *mono, const float *, std::size_t frames, std::int64_t start_frame) {
            sink(mono, frames, start_frame);
        }, std::move(control), error);
}

bool Esp32Audio::initialize_uplink(const AudioLinkConfig &config, std::string *error)
{
    int opus_error = OPUS_OK;
    impl_->decoder = opus_decoder_create(kUplinkRate, kBoardChannels, &opus_error);
    if (opus_error != OPUS_OK || impl_->decoder == nullptr)
    {
        if (error) *error = std::string("opus decoder: ") + opus_strerror(opus_error);
        return false;
    }
    {
        std::lock_guard lock(impl_->result_mutex);
        impl_->result_stopping = false;
    }
    impl_->capture_start_control.clear();
    impl_->last_vad_id.reset();
    impl_->last_scoped_capture_id.reset();
    impl_->acknowledged_report.reset();
    impl_->capture_report_supported.store(false);
    impl_->audio_repair_supported = false;
    impl_->quic_transport = config.quic;
    impl_->quic_full_rate_playback = config.quic && config.quic_playback_rate_hz == kFullPlaybackRate;
    impl_->adaptive_opus_jitter_enabled = config.quic && config.quic_adaptive_opus_jitter;
    impl_->pcm16_uplink_enabled = config.quic && config.quic_pcm16_uplink;
    impl_->capture_pcm16 = false;
    impl_->assistant_capabilities.store(0);
    impl_->assistant_streaming.store(false);
    impl_->granted_capture.store(0);
    impl_->capture_ended = false;
    impl_->decoded_in_capture = false;
    impl_->decoder_celt_only = false;
    impl_->first_audio_ack_sent = false;
    impl_->consecutive_concealed = 0;
    impl_->clear_pending_uplink();
    impl_->reset_mic_filters();
    impl_->next_audio_index = 0;
    {
        std::lock_guard lock(impl_->statistics_mutex);
        impl_->capture_stats = {};
        impl_->capture_stats_id.reset();
        impl_->capture_finish_supported = false;
        impl_->capture_finish_tagged = false;
        impl_->capture_finish_id.reset();
        ++impl_->capture_finish_generation;
        impl_->capture_finish_ended = false;
        impl_->capture_archive.reset();
        impl_->capture_archive_enabled = false;
    }
    impl_->capture_finish_cv.notify_all();
    impl_->capture_archive_cv.notify_all();

    return true;
}

void Esp32Audio::enable_capture_archive(const std::function<bool(const std::string &)> &send)
{
    std::unique_lock lock(impl_->statistics_mutex);
    if (!impl_->quic_transport || impl_->capture_archive_enabled) return;
    const auto generation = impl_->capture_finish_generation;
    lock.unlock();
    if (!send(VOICE_QUIC_ARCHIVE_ENABLE)) return;
    lock.lock();
    if (impl_->capture_finish_generation == generation)
        impl_->capture_archive_enabled = true;
}

void Esp32Audio::receive_archive_frame(FrameHeader header, const std::uint8_t *payload, std::size_t size)
{
    std::lock_guard lock(impl_->statistics_mutex);
    if (!impl_->capture_archive) return;
    auto &archive = *impl_->capture_archive;
    using Phase = Impl::CaptureArchive::Phase;
    if (archive.phase != Phase::Waiting && archive.phase != Phase::Receiving) return;

    if (header.type == FrameType::Control)
    {
        const std::string_view command(reinterpret_cast<const char *>(payload), size);
        constexpr std::string_view begin = VOICE_QUIC_ARCHIVE_BEGIN;
        constexpr std::string_view end = VOICE_QUIC_ARCHIVE_END;
        if (command.starts_with(begin))
        {
            const auto fields = command.substr(begin.size());
            const auto split = fields.find(':');
            if (split == std::string_view::npos || archive_number(fields.substr(0, split)) != archive.id) return;
            if (archive.phase == Phase::Waiting && archive_number(fields.substr(split + 1)) == archive.expected_frames)
            {
                archive.phase = Phase::Receiving;
                return;
            }
        }
        else if (command.starts_with(end))
        {
            if (archive_number(command.substr(end.size())) != archive.id) return;
            if (archive.phase == Phase::Receiving && archive.missing == 0)
            {
                archive.phase = Phase::Complete;
                impl_->capture_archive_cv.notify_all();
                return;
            }
        }
        else return;
    }
    else if (header.type == FrameType::AudioUp)
    {
        if (size <= VOICE_CAPTURE_ID_BYTES || voice_capture_read_id(payload) != archive.id) return;
        if (archive.phase == Phase::Receiving && archive.missing != 0 && archive_audio_header(header) &&
            header.sequence < archive.expected_frames && (!archive.last_repair || header.sequence > *archive.last_repair) &&
            archive.add(header.sequence, payload + VOICE_CAPTURE_ID_BYTES, size - VOICE_CAPTURE_ID_BYTES))
        {
            archive.last_repair = header.sequence;
            --archive.missing;
            return;
        }
    }
    else return;

    archive.phase = Phase::Invalid;
    impl_->capture_archive_cv.notify_all();
}

void Esp32Audio::receive_uplink_frame(FrameHeader header, const std::uint8_t *payload, std::size_t size,
                                     const StereoMicSink &mic, const ControlSink &on_control)
{
    if (header.type == FrameType::Hello)
    {
        // A freshly attached board can start counting capture IDs again.
        impl_->handle_capture_control("link_lost");
        impl_->capture_report_supported.store((header.flags & kCaptureReport) != 0);
        impl_->set_result_capability((header.flags & kTranscriptResult) != 0, true);
        impl_->assistant_capabilities.store(header.flags & kAssistantCapabilities);
        if (on_control)
        {
            on_control("board_hello", 11);
            on_control("link_ready", 10);
        }
        return;
    }
    if (header.type == FrameType::Control)
    {
        if ((header.flags & kTranscriptResult) != 0) impl_->set_result_capability(true);
        impl_->assistant_capabilities.fetch_or(header.flags & kAssistantCapabilities);
        const std::string_view command(reinterpret_cast<const char *>(payload), size);
        if (command == "vad_audio_repair:1")
        {
            if (impl_->capture_report_supported.load()) impl_->audio_repair_supported = true;
            return;
        }
        if (command == "vad_capture_finish_v1")
        {
            if (impl_->quic_transport)
            {
                std::lock_guard lock(impl_->statistics_mutex);
                impl_->capture_finish_supported = true;
            }
            return;
        }
        if (command == VOICE_QUIC_ARCHIVE_CAPABILITY)
        {
            enable_capture_archive([this](const std::string &text) {
                return impl_->link.send_text(FrameType::Control, text);
            });
            return;
        }
        if (command.starts_with(kArchiveUnavailable))
        {
            const auto id = archive_number(command.substr(kArchiveUnavailable.size()));
            std::lock_guard lock(impl_->statistics_mutex);
            if (impl_->capture_archive && id == impl_->capture_archive->id)
            {
                using Phase = Impl::CaptureArchive::Phase;
                auto &archive = *impl_->capture_archive;
                if (archive.phase == Phase::Waiting || archive.phase == Phase::Receiving)
                {
                    archive.invalid_reason = "board_archive_unavailable";
                    archive.phase = Phase::Invalid;
                    impl_->capture_archive_cv.notify_all();
                }
            }
            return;
        }
        if (command == "assistant_streaming:1")
        {
            if ((impl_->assistant_capabilities.load() & kAssistantControls) != 0)
                impl_->assistant_streaming.store(true);
            return;
        }
        if (command.starts_with(kResultAck))
        {
            // A matching ACK proves the peer is alive even between capture frames.
            if (impl_->receive_result_ack(command.substr(kResultAck.size())) && on_control)
                on_control(command.data(), command.size());
            return;
        }
        const auto capture_id = scoped_header_id(header);
        if (impl_->pending_report)
        {
            if (!impl_->pending_report->sends_end_ack &&
                capture_id == impl_->last_scoped_capture_id && impl_->matches_capture_end(command))
            {
                impl_->pending_report->end_received = true;
                return;
            }
            // Automatic onsets retry while the previous tail settles.
            // A one-shot manual start cannot wait. Deliver the frames
            // already queued and settle any missing tail before it.
            if (automatic_capture_id(command) || command.starts_with(kVadEnd)) return;
            if (capture_id && is_manual_capture_start(command) && impl_->newer_scoped_capture(*capture_id))
            {
                impl_->pending_report->deadline = impl_->uplink_now();
                impl_->service_uplink_timers(mic, on_control);
            }
        }
        if (impl_->handle_capture_control(command, capture_id, (header.flags & VOICE_CAPTURE_PCM16_FLAG) != 0))
        {
            // The board repeats its capability with each Wi-Fi onset if
            // its initial Hello was lost.
            if (automatic_capture_id(command) && (header.flags & kCaptureReport) != 0)
                impl_->capture_report_supported.store(true);
            if (on_control && !command.empty() && command != kCaptureBegin)
                on_control(command.data(), command.size());
        }
        return;
    }
    if (header.type == FrameType::AudioUp) impl_->receive_audio(header, payload, size, mic);
    else if (header.type == FrameType::Status && (header.flags & kIndexedUplink))
    {
        if ((header.flags & kCaptureReport) != 0) impl_->receive_capture_report(payload, size);
        else if (size == 4 && !impl_->pending_report)
        {
            if (scoped_header_id(header) != impl_->last_scoped_capture_id) return;
            const auto offered = read_u16(payload);
            const auto dma_overflows = read_u16(payload + 2);
            const bool manual_quic_tail = impl_->quic_transport && impl_->last_scoped_capture_id &&
                is_manual_capture_start(impl_->capture_start_control);
            if (impl_->capture_pcm16 || manual_quic_tail)
                impl_->queue_capture_report(*impl_->last_scoped_capture_id, offered, dma_overflows, false);
            else
            {
                impl_->drain_pending_audio(impl_->uplink_now(), mic, true);
                impl_->finish_capture_status(offered, dma_overflows, mic);
            }
        }
    }
}

bool Esp32Audio::service_pending_uplink(const StereoMicSink &mic, const ControlSink &on_control)
{
    return impl_->service_uplink_timers(mic, on_control);
}

bool Esp32Audio::start_with_stereo(const AudioLinkConfig &config, StereoMicSink sink, ControlSink control,
                                  std::string *error)
{
    if (!impl_->link.open(config, error))
    {
        return false;
    }

    if (!initialize_uplink(config, error))
    {
        impl_->link.close();
        return false;
    }

    const auto callbacks = std::make_shared<std::pair<StereoMicSink, ControlSink>>(std::move(sink), std::move(control));
    const bool started = impl_->link.start(
        [this, callbacks](FrameHeader header, const std::uint8_t *payload, std::size_t size) {
            receive_uplink_frame(header, payload, size, callbacks->first, callbacks->second);
        },
        error,
        [this, callbacks] { return service_pending_uplink(callbacks->first, callbacks->second); },
        [this](FrameHeader header, const std::uint8_t *payload, std::size_t size) {
            receive_archive_frame(header, payload, size);
        });
    if (!started)
    {
        opus_decoder_destroy(impl_->decoder);
        impl_->decoder = nullptr;
        impl_->link.close();
        return false;
    }

    // The link stays up for TTS playback and for board button events; the
    // uplink itself is switched on by request_capture().
    impl_->player_stop.store(false);
    return true;
}

void Esp32Audio::stop()
{
    {
        std::lock_guard lock(impl_->statistics_mutex);
        ++impl_->capture_finish_generation;
        impl_->capture_archive_enabled = false;
        impl_->capture_archive.reset();
    }
    impl_->capture_finish_cv.notify_all();
    impl_->capture_archive_cv.notify_all();

    {
        std::lock_guard lock(impl_->result_mutex);
        impl_->result_stopping = true;
        impl_->result_supported = false;
        impl_->discard_pending_result();
    }
    impl_->result_ready.notify_all();
    if (impl_->result_sender.joinable()) impl_->result_sender.join();

    // Stop the player before the link and encoder disappear under it.
    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->player_stop.store(true);
        impl_->queue.clear();
        impl_->playback_dsp = {};
        ++impl_->playback_generation;
    }
    impl_->queue_cv.notify_all();
    if (impl_->player.joinable())
    {
        impl_->player.join();
    }
    impl_->player_busy.store(false);
    impl_->have_deadline = false;

    if (impl_->link.running())
    {
        impl_->link.send_text(FrameType::Control, "capture_stop");
        impl_->link.send_text(FrameType::Control, "stop_playback");
    }
    impl_->link.close();
    if (impl_->decoder != nullptr)
    {
        opus_decoder_destroy(impl_->decoder);
        impl_->decoder = nullptr;
    }
    if (impl_->encoder != nullptr)
    {
        opus_encoder_destroy(impl_->encoder);
        impl_->encoder = nullptr;
    }
}

bool Esp32Audio::running() const noexcept
{
    return impl_->link.running();
}

// Encodes one queued PCM block and paces it against a continuous deadline so
// consecutive blocks stay gapless.
void Esp32Audio::Impl::play_item(const PlaybackItem &item, std::uint64_t generation, HANDLE timer)
{
    const auto target_current = [&] {
        if (item.target.session == 0) return true;
        const auto current = link.playback_target();
        return current && current->session == item.target.session;
    };
    if (!target_current()) return;
    const bool full_rate = item.rate == kFullPlaybackRate;
    if (encoder == nullptr || encoder_rate != item.rate || encoder_session != item.target.session)
    {
        if (encoder != nullptr) opus_encoder_destroy(encoder);
        int opus_error = OPUS_OK;
        encoder = opus_encoder_create(item.rate, 1, full_rate ? OPUS_APPLICATION_AUDIO : OPUS_APPLICATION_VOIP,
                                      &opus_error);
        if (opus_error != OPUS_OK || encoder == nullptr)
        {
            std::lock_guard lock(statistics_mutex);
            stats.send_errors++;
            stats.last_error = std::string("opus encoder: ") + opus_strerror(opus_error);
            return;
        }
        encoder_rate = item.rate;
        encoder_session = item.target.session;
        opus_encoder_ctl(encoder, OPUS_SET_BITRATE(full_rate ? kFullPlaybackBitrate : kPlaybackBitrate));
        opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(5));
    }
    else if (full_rate && encoder_generation != generation)
    {
        // Match the board decoder's playback reset and discard the old Opus lookahead.
        opus_encoder_ctl(encoder, OPUS_RESET_STATE);
    }
    encoder_generation = generation;

    encoded.resize(400);
    const auto &pcm = item.pcm;
    const auto frame_samples = static_cast<std::size_t>(item.rate * kFrameMs / 1000);
    const auto total = pcm.size();
    if (!have_deadline)
    {
        deadline = std::chrono::steady_clock::now();
        have_deadline = true;
    }
    std::array<std::int16_t, kFullPlaybackFrameSamples> tail{};
    for (std::size_t offset = 0; offset < total; offset += frame_samples)
    {
        const auto *frame = pcm.data() + offset;
        const std::size_t remaining = total - offset;
        if (remaining < frame_samples)
        {
            // An item is a complete synthesized segment. Opus still needs
            // a full 20 ms frame for its final, possibly shorter samples.
            std::copy_n(frame, remaining, tail.begin());
            frame = tail.data();
        }
        const int bytes = opus_encode(encoder, frame, static_cast<int>(frame_samples),
                                      encoded.data(), static_cast<opus_int32>(encoded.size()));
        if (bytes <= 0)
        {
            std::lock_guard lock(statistics_mutex);
            stats.send_errors++;
            stats.last_error = opus_strerror(bytes);
            continue;
        }
        bool sent;
        {
            std::lock_guard lock(queue_mutex);
            if (player_stop.load() || generation != playback_generation) return;
            sent = link.send_playback(item.target, full_rate, encoded.data(), static_cast<std::size_t>(bytes));
        }
        if (!sent && !target_current()) return;
        const auto sent_at = std::chrono::steady_clock::now();
        const auto period = std::chrono::milliseconds(kFrameMs);
        const bool late = sent_at > deadline + period / 2;
        {
            std::lock_guard lock(statistics_mutex);
            if (sent) stats.frames_sent++;
            else stats.send_errors++;
            if (late) ++stats.playback_pacing_resets;
        }
        // Leave at least half a frame between packets after a scheduling stall.
        deadline = std::max(deadline + period, sent_at + period / 2);
        wait_for_playback_deadline(timer, deadline);
    }
}

void Esp32Audio::Impl::player_loop()
{
    const std::unique_ptr<void, decltype(&CloseHandle)> timer(
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               SYNCHRONIZE | TIMER_MODIFY_STATE), CloseHandle);
    for (;;)
    {
        PlaybackItem item;
        std::uint64_t generation;
        {
            std::unique_lock lock(queue_mutex);
            queue_cv.wait_for(lock, std::chrono::milliseconds(50),
                              [this] { return player_stop.load() || !queue.empty(); });
            if (player_stop.load()) return;
            if (queue.empty())
            {
                have_deadline = false; // underrun: restart the pacing clock
                continue;
            }
            item = std::move(queue.front());
            queue.pop_front();
            generation = playback_generation;
            player_busy.store(true);
        }
        play_item(item, generation, timer.get());
        {
            std::lock_guard lock(queue_mutex);
            if (generation != playback_generation) have_deadline = false;
            player_busy.store(false);
        }
        queue_cv.notify_all();
    }
}

bool Esp32Audio::play(const float *samples, std::size_t frames, int sample_rate,
                      PlaybackLevelStatistics *levels, std::optional<double> stream_gain_db,
                      const std::function<bool()> &cancelled)
{
    if (levels)
    {
        *levels = {};
        levels->source_sample_rate = sample_rate;
        levels->source_frames = frames;
    }
    if (!impl_->link.running() || samples == nullptr || frames == 0 || sample_rate <= 0 ||
        (stream_gain_db && (!std::isfinite(*stream_gain_db) || *stream_gain_db < min_stream_gain_db ||
                            *stream_gain_db > max_stream_gain_db)) || (cancelled && cancelled()))
    {
        return false;
    }
    std::lock_guard input_lock(impl_->playback_input_mutex);
    const auto target = impl_->link.playback_target();
    if (!target) return false;
    const int playback_rate = impl_->quic_full_rate_playback && target->supports_48k && sample_rate == kFullPlaybackRate ?
        kFullPlaybackRate : kPlaybackRate;
    auto [generation, dsp] = [&] {
        std::lock_guard lock(impl_->queue_mutex);
        return std::pair{impl_->playback_generation, impl_->playback_dsp};
    }();
    if (dsp.rate != playback_rate || dsp.peer_session != target->session)
    {
        dsp = {};
        dsp.rate = playback_rate;
        dsp.peer_session = target->session;
    }
    auto &history = dsp.downsample_history;

    std::vector<float> resampled;
    static_assert(kPlaybackRate == kMicSinkRate);
    const bool filter_48k = playback_rate == kPlaybackRate && sample_rate == kFullPlaybackRate &&
        frames % kDownsampleRatio == 0;
    if (filter_48k)
    {
        // Use the same 48 kHz low-pass as capture, with independent history.
        std::vector<float> input;
        input.reserve(history.size() + frames);
        input.insert(input.end(), history.begin(), history.end());
        input.insert(input.end(), samples, samples + frames);
        resampled.resize(frames / kDownsampleRatio);
        for (std::size_t frame = 0; frame < resampled.size(); ++frame)
        {
            const auto offset = (frame + 1) * kDownsampleRatio - 1;
            float value = 0.0f;
            for (std::size_t tap = 0; tap < kMicLowPass.size(); ++tap)
                value += kMicLowPass[tap] * input[offset + tap];
            resampled[frame] = value;
        }
        std::copy(input.end() - history.size(), input.end(), history.begin());
    }
    else if (sample_rate != playback_rate)
    {
        const auto target_frames = static_cast<std::size_t>(
            static_cast<double>(frames) * playback_rate / sample_rate);
        if (target_frames == 0) return false;
        resampled.resize(target_frames);
        const double step = static_cast<double>(sample_rate) / playback_rate;
        for (std::size_t i = 0; i < target_frames; ++i)
        {
            const double position = i * step;
            const auto index = static_cast<std::size_t>(position);
            const double fraction = position - static_cast<double>(index);
            const float a = samples[index];
            const float b = samples[index + 1 < frames ? index + 1 : index];
            resampled[i] = static_cast<float>(a + (b - a) * fraction);
        }
    }
    if (!resampled.empty())
    {
        samples = resampled.data();
        frames = resampled.size();
    }
    if (levels)
    {
        levels->transport_sample_rate = playback_rate;
        levels->transport_frames = frames;
    }

    // Native PCM chunks can fall inside a word. Keep their gain consistent.
    const auto frame_samples = static_cast<std::size_t>(playback_rate * kFrameMs / 1000);
    const float gain = playback_gain(samples, frames, frame_samples, levels, stream_gain_db);
    const bool limit_peaks = stream_gain_db.value_or(0.0) > 0.0;
    const double limiter_release = 1.0 / (kPlaybackLimiterReleaseSeconds * playback_rate);
    if (!limit_peaks) dsp.limiter_gain = 1.0;
    if (levels) levels->gain_db = 20.0 * std::log10(gain);
    std::vector<std::int16_t> pcm(frames);
    double output_peak = 0.0;
    double output_power = 0.0;
    std::uint64_t limited_samples = 0;
    std::uint64_t clipped_samples = 0;
    std::uint64_t invalid_samples = 0;
    for (std::size_t i = 0; i < frames; ++i)
    {
        if (!std::isfinite(samples[i]))
        {
            ++invalid_samples;
            pcm[i] = 0;
            continue;
        }
        double adjusted = static_cast<double>(samples[i]) * gain;
        const double peak = std::abs(adjusted);
        if (limit_peaks)
        {
            // Catch a peak immediately and restore gain gradually across PCM blocks.
            const double safe_gain = peak > kPlaybackPeakLimit ? kPlaybackPeakLimit / peak : 1.0;
            dsp.limiter_gain = std::min(safe_gain, dsp.limiter_gain + (1.0 - dsp.limiter_gain) * limiter_release);
            adjusted *= dsp.limiter_gain;
            if (peak > 0.0 && dsp.limiter_gain < 0.9999) ++limited_samples;
        }
        if (std::abs(adjusted) > 1.0) ++clipped_samples;
        pcm[i] = to_pcm16(static_cast<float>(adjusted));
        const double output = static_cast<double>(pcm[i]) / 32768.0;
        output_peak = std::max(output_peak, std::abs(output));
        output_power += output * output;
    }
    if (levels)
    {
        levels->post_gain_peak_dbfs = dbfs(output_peak);
        levels->post_gain_rms_dbfs = frames == 0 ? -120.0 : dbfs(std::sqrt(output_power / frames));
        levels->limited_samples = limited_samples;
        levels->clipped_samples = clipped_samples;
        levels->invalid_samples = invalid_samples;
    }

    {
        std::lock_guard lock(impl_->queue_mutex);
        if (impl_->player_stop.load() || generation != impl_->playback_generation || (cancelled && cancelled()))
            return false;
        if (!impl_->player.joinable()) impl_->player = std::thread([this] { impl_->player_loop(); });
        impl_->queue.push_back({std::move(pcm), *target, playback_rate});
        if (!filter_48k) history.fill(0.0f);
        impl_->playback_dsp = dsp;
    }
    impl_->queue_cv.notify_all();
    return true;
}

void Esp32Audio::cancel_playback(bool notify_board)
{
    {
        std::lock_guard lock(impl_->queue_mutex);
        impl_->queue.clear();
        impl_->playback_dsp = {};
        ++impl_->playback_generation;
        if (notify_board) impl_->link.send_text(FrameType::Control, "stop_playback");
    }
    impl_->queue_cv.notify_all();
}

void Esp32Audio::flush_playback()
{
    std::unique_lock lock(impl_->queue_mutex);
    impl_->queue_cv.wait_for(lock, std::chrono::seconds(30), [this] {
        return impl_->queue.empty() && !impl_->player_busy.load();
    });
}

bool Esp32Audio::playback_active() const
{
    std::lock_guard lock(impl_->queue_mutex);
    return !impl_->queue.empty() || impl_->player_busy.load();
}

bool Esp32Audio::set_volume(int percent)
{
    const int clamped = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
    const std::string command = "volume:" + std::to_string(clamped);
    return impl_->link.send_text(FrameType::Control, command);
}

bool Esp32Audio::request_capture(bool on)
{
    return impl_->link.send_text(FrameType::Control, on ? "capture_start" : "capture_stop");
}

Esp32Audio::CaptureFinishResult Esp32Audio::finish_quic_vad_capture(std::uint32_t id,
                                                                 std::chrono::milliseconds max_wait)
{
    return finish_quic_vad_capture(id, max_wait, [this](const std::string &command) {
        return impl_->link.send_text(FrameType::Control, command);
    });
}

Esp32Audio::CaptureFinishResult Esp32Audio::finish_quic_vad_capture(
    std::uint32_t id, std::chrono::milliseconds max_wait, const std::function<bool(const std::string &)> &send)
{
    std::unique_lock lock(impl_->statistics_mutex);
    if (!impl_->quic_transport)
        return CaptureFinishResult::Unsupported;
    if (impl_->capture_finish_id != id)
        return CaptureFinishResult::Interrupted;
    if (impl_->capture_finish_ended)
        return impl_->capture_stats.have_final_status ? CaptureFinishResult::Reported : CaptureFinishResult::Interrupted;
    if (!impl_->capture_finish_supported || !impl_->capture_finish_tagged || !impl_->capture_report_supported.load())
        return CaptureFinishResult::Unsupported;

    const auto deadline = ReceiveClock::now() + max_wait;
    const auto generation = impl_->capture_finish_generation;
    const std::string command = "vad_capture_finish:" + std::to_string(id);
    lock.unlock();
    // Retry a local admission failure once. The board scopes the command to
    // this capture and treats a repeated finish as a no-op after release.
    bool sent = send(command);
    lock.lock();
    const auto settled = [&] { return impl_->capture_finish_generation != generation || impl_->capture_finish_ended; };
    if (!settled() && !sent)
    {
        const auto retry_at = std::min(deadline, ReceiveClock::now() + std::chrono::milliseconds(20));
        if (!impl_->capture_finish_cv.wait_until(lock, retry_at, settled))
        {
            lock.unlock();
            sent = send(command);
            lock.lock();
            if (!settled() && !sent) return CaptureFinishResult::SendFailed;
        }
    }
    if (!impl_->capture_finish_cv.wait_until(lock, deadline, settled))
    {
        lock.unlock();
        send(command);
        return CaptureFinishResult::TimedOut;
    }
    return impl_->capture_finish_generation == generation && impl_->capture_stats.have_final_status
        ? CaptureFinishResult::Reported : CaptureFinishResult::Interrupted;
}

Esp32Audio::CaptureArchiveRecovery Esp32Audio::recover_quic_capture(std::uint32_t id,
    std::chrono::milliseconds max_wait, std::vector<float> &mono, bool force)
{
    return recover_quic_capture(id, max_wait, mono, force, [this](const std::string &command) {
        return impl_->link.send_text(FrameType::Control, command);
    });
}

Esp32Audio::CaptureArchiveRecovery Esp32Audio::recover_quic_capture(std::uint32_t id,
    std::chrono::milliseconds max_wait, std::vector<float> &mono, bool force,
    const std::function<bool(const std::string &)> &send)
{
    using Result = CaptureArchiveResult;
    using Phase = Impl::CaptureArchive::Phase;
    CaptureArchiveRecovery recovery;
    recovery.archive_limit_frames = VOICE_QUIC_ARCHIVE_MAX_FRAMES;
    const auto finish = [&recovery](Result result, std::string_view reason) {
        recovery.result = result;
        recovery.reason = reason;
        return recovery;
    };
    std::unique_lock lock(impl_->statistics_mutex);
    if (!impl_->quic_transport) return finish(Result::Unsupported, "transport_not_quic");
    if (!impl_->capture_archive_enabled) return finish(Result::Unsupported, "archive_disabled");
    const auto &stats = impl_->capture_stats;
    if (stats.pcm16_uplink) return finish(Result::Unsupported, "pcm16_uplink");
    if (impl_->capture_finish_id != id) return finish(Result::Interrupted, "capture_changed");
    if (!impl_->capture_finish_tagged || !impl_->capture_finish_ended || !stats.have_final_status)
        return finish(Result::Interrupted, "end_report_unavailable");
    recovery.source_frames = stats.frames_offered;
    recovery.live_missing = stats.frames_missing;
    recovery.live_unrecovered = stats.frames_unrecovered;
    if (!force && stats.frames_missing == 0 && stats.decode_errors == 0 && stats.frames_received >= stats.frames_offered)
        return finish(Result::NotNeeded, "live_complete");
    if (stats.dma_overflows != 0) return finish(Result::Invalid, "dma_overflow");
    if (stats.frames_offered == 0) return finish(Result::Invalid, "empty_source");
    if (stats.frames_offered > recovery.archive_limit_frames) return finish(Result::Invalid, "frame_limit");
    if (!impl_->capture_archive)
    {
        try { impl_->capture_archive.emplace(id); }
        catch (const std::bad_alloc &) { return finish(Result::Invalid, "allocation_failed"); }
    }
    auto &capture = *impl_->capture_archive;
    if (capture.id != id) return finish(Result::Interrupted, "capture_changed");
    if (capture.phase != Phase::Collecting) return finish(Result::Interrupted, "archive_not_collecting");
    capture.expected_frames = stats.frames_offered;
    std::array<std::uint8_t, VOICE_QUIC_ARCHIVE_MASK_DIGITS> mask{};
    for (std::size_t sequence = 0; sequence < capture.expected_frames; ++sequence)
    {
        const auto &packet = capture.index[sequence];
        if (packet.size == 0)
        {
            mask[sequence / 4] |= static_cast<std::uint8_t>(1u << (sequence % 4));
            ++capture.missing;
        }
        else if (packet.live_replay) ++recovery.archive_live_replay_frames_reused;
    }
    const auto generation = impl_->capture_finish_generation;
    const auto current = [&] {
        return impl_->capture_finish_generation == generation && impl_->capture_archive_enabled &&
            impl_->capture_archive && impl_->capture_archive->id == id;
    };
    const auto requested_frames = capture.missing;
    if (requested_frames != 0)
    {
        capture.phase = Phase::Waiting;
        std::string request = VOICE_QUIC_ARCHIVE_REQUEST + std::to_string(id) + ':';
        request.reserve(request.size() + mask.size());
        constexpr char digits[] = "0123456789abcdef";
        for (const auto nibble : mask) request.push_back(digits[nibble]);

        const auto requested_at = ReceiveClock::now();
        const auto deadline = requested_at + max_wait;
        lock.unlock();
        const bool sent = send(request);
        lock.lock();
        if (!current()) return finish(Result::Interrupted, "capture_changed");
        if (!sent)
        {
            recovery.archive_wait_us = std::chrono::duration_cast<std::chrono::microseconds>(
                ReceiveClock::now() - requested_at).count();
            impl_->capture_archive->phase = Phase::Invalid;
            return finish(Result::SendFailed, "send_failed");
        }
        recovery.archive_frames_requested = requested_frames;
        const bool resolved = impl_->capture_archive_cv.wait_until(lock, deadline, [&] {
            return !current() || impl_->capture_archive->phase == Phase::Complete ||
                impl_->capture_archive->phase == Phase::Invalid;
        });
        if (!current()) return finish(Result::Interrupted, "capture_changed");
        recovery.archive_wait_us = std::chrono::duration_cast<std::chrono::microseconds>(
            ReceiveClock::now() - requested_at).count();
        if (!resolved)
        {
            impl_->capture_archive->phase = Phase::Invalid;
            return finish(Result::TimedOut, "archive_deadline");
        }
        if (impl_->capture_archive->phase != Phase::Complete)
            return finish(Result::Invalid, impl_->capture_archive->invalid_reason);
    }

    impl_->capture_archive->phase = Phase::Complete;
    const auto archive = std::move(*impl_->capture_archive);
    const auto calibration = impl_->mic_calibration;
    // archive_audio_header accepts only packets marked as board-filtered stereo.
    const auto directional_mix = impl_->directional_mix;
    lock.unlock();

    const auto decode_started = ReceiveClock::now();
    int opus_error = OPUS_OK;
    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder(
        opus_decoder_create(kUplinkRate, kBoardChannels, &opus_error), opus_decoder_destroy);
    audio::StereoSpatialBeamformer beamformer;
    if (opus_error != OPUS_OK || !decoder) return finish(Result::Invalid, "decoder_init_failed");
    if (!beamformer.set_calibration(calibration) || !beamformer.set_directional_mix(directional_mix))
        return finish(Result::Invalid, "beamformer_init_failed");
    if (!archive.decoder_state.empty())
        std::memcpy(decoder.get(), archive.decoder_state.data(), archive.decoder_state.size());
    MicFilterInput filter{};
    std::array<float, kUplinkFrameSamples * kBoardChannels> decoded{};
    std::array<float, kSinkFrameSamples * kBoardChannels> stereo{};
    std::vector<float> recovered;
    try { recovered.resize(static_cast<std::size_t>(archive.expected_frames) * kSinkFrameSamples); }
    catch (const std::bad_alloc &) { return finish(Result::Invalid, "allocation_failed"); }
    bool previous_real_stereo = false;
    std::uint64_t directional_mix_blocks = 0;
    for (std::size_t sequence = 0; sequence < archive.expected_frames; ++sequence)
    {
        const auto item = archive.index[sequence];
        if (!item.size) return finish(Result::Invalid, "missing_original");
        const auto *packet = archive.packets.data() + item.offset;
        if (opus_decode_float(decoder.get(), packet, item.size, decoded.data(), kUplinkFrameSamples, 0) != kUplinkFrameSamples)
            return finish(Result::Invalid, "decode_failed");
        downsample_microphones(decoded.data(), kUplinkFrameSamples, filter, stereo.data());
        const auto output = std::span(recovered).subspan(sequence * kSinkFrameSamples, kSinkFrameSamples);
        const bool from_packet = opus_frame_content(packet, item.size).all_frames_coded;
        const bool real_stereo = directional_mix && from_packet && opus_packet_get_nb_channels(packet) == kBoardChannels;
        beamformer.process_frame(stereo, output, from_packet, real_stereo && previous_real_stereo,
                                 audio::StereoBeamformerProcessing::CalibrationOnly);
        previous_real_stereo = real_stereo;
        if (beamformer.directional_mix_applied()) ++directional_mix_blocks;
    }
    const auto decode_us = std::chrono::duration_cast<std::chrono::microseconds>(ReceiveClock::now() - decode_started).count();
    lock.lock();
    if (!current()) return finish(Result::Interrupted, "capture_changed");
    recovery.archive_frames_restored = requested_frames;
    recovery.archive_decode_us = decode_us;
    recovery.archive_directional_mix_blocks = directional_mix_blocks;
    mono = std::move(recovered);
    return finish(Result::Recovered, "recovered");
}

bool Esp32Audio::request_wifi_diagnostics()
{
    return impl_->link.send_text(FrameType::Control, "wifi_diag_request");
}

bool Esp32Audio::reply_vad_status(bool ready)
{
    return impl_->link.send_text(FrameType::Control, ready ? "vad_ready" : "vad_busy");
}

bool Esp32Audio::reply_vad_capture(std::uint32_t id, bool accepted)
{
    const char *prefix = "vad_capture_reject:";
    if (accepted) prefix = impl_->capture_report_supported.load() ? "vad_capture_start2:" : "vad_capture_start:";
    const std::string command = prefix + std::to_string(id);
    const bool sent = impl_->send_uplink_control(command);
    auto grant = static_cast<std::uint64_t>(id) + 1;
    if (accepted && sent) impl_->granted_capture.store(grant);
    if (!accepted) impl_->granted_capture.compare_exchange_strong(grant, 0);
    return sent;
}

std::optional<bool> Esp32Audio::retry_indexed_vad_grant(std::uint32_t id)
{
    if (!impl_->capture_report_supported.load()) return std::nullopt;
    const bool sent = impl_->link.send_text(FrameType::Control, "vad_capture_start2:" + std::to_string(id));
    if (sent) impl_->granted_capture.store(static_cast<std::uint64_t>(id) + 1);
    return sent;
}

bool Esp32Audio::set_voice_emotion(std::uint32_t capture_id, std::uint8_t expression)
{
    const std::string command = "emotion:" + std::to_string(capture_id) + ":" + std::to_string(expression);
    return impl_->link.send_text(FrameType::Control, command);
}

bool Esp32Audio::set_asr_processing(bool active)
{
    return impl_->link.send_text(FrameType::Control, active ? "asr:1" : "asr:0");
}

bool Esp32Audio::refresh_readback_pending()
{
    return impl_->link.send_text(FrameType::Control, "readback_pending");
}

bool Esp32Audio::set_assistant_ready(bool ready, bool online)
{
    const auto capabilities = impl_->assistant_capabilities.load();
    if (!ready || (online && capabilities != kAssistantCapabilities))
        return impl_->link.send_text(FrameType::Control, "assistant_ready:0");
    if (online) return impl_->link.send_text(FrameType::Control, "assistant_ready:3");
    return impl_->link.send_text(FrameType::Control,
        (capabilities & kAssistantControls) != 0 ? "assistant_ready:2" : "assistant_ready:1");
}

bool Esp32Audio::supports_online_assistant() const
{
    return impl_->assistant_capabilities.load() == kAssistantCapabilities;
}

bool Esp32Audio::send_assistant_draft(std::string_view text, std::function<bool()> current)
{
    if (!impl_->assistant_streaming.load() || text.empty() || text.size() > kResultTextBytes || !current) return false;
    std::lock_guard lock(impl_->result_mutex);
    if (impl_->result_stopping || !impl_->result_supported || !impl_->link.running() || !current()) return false;
    auto guard = std::make_shared<Impl::TranscriptCompletion>(Impl::TranscriptCompletion{std::move(current), std::nullopt});
    impl_->queue_result(TranscriptDelivery::Written, text, "@assistant.partial", std::move(guard));
    return true;
}

bool Esp32Audio::acknowledge_assistant_control(std::uint32_t id, bool accepted)
{
    return impl_->link.send_text(FrameType::Control,
        "assistant_ack2:" + std::to_string(id) + (accepted ? ":1" : ":0"));
}

bool Esp32Audio::supports_transcript_results() const
{
    std::lock_guard lock(impl_->result_mutex);
    return impl_->result_supported && !impl_->result_stopping && impl_->link.running();
}

void Esp32Audio::Impl::discard_pending_result()
{
    if (pending_result && pending_result->completion) pending_result->completion->delivered = false;
    pending_result.reset();
}

void Esp32Audio::Impl::set_result_capability(bool supported, bool new_session)
{
    std::lock_guard lock(result_mutex);
    if (result_stopping || (!new_session && result_supported == supported)) return;
    ++result_session;
    result_supported = supported;
    result_ack_id = 0;
    result_acknowledged = false;
    discard_pending_result();
    result_ready.notify_all();
}

bool Esp32Audio::Impl::receive_result_ack(std::string_view value)
{
    const auto colon = value.find(':');
    if (colon == std::string_view::npos) return false;
    std::uint64_t id = 0;
    std::uint16_t offset = 0;
    const auto end = value.data() + value.size();
    const auto separator = value.data() + colon;
    const auto parsed_id = std::from_chars(value.data(), separator, id);
    const auto parsed_offset = std::from_chars(separator + 1, end, offset);
    if (parsed_id.ec != std::errc{} || parsed_id.ptr != separator ||
        parsed_offset.ec != std::errc{} || parsed_offset.ptr != end) return false;

    std::lock_guard lock(result_mutex);
    if (result_stopping || id == 0 || id != result_ack_id || offset != result_ack_offset || result_acknowledged)
        return false;
    result_acknowledged = true;
    result_ready.notify_all();
    return true;
}

void Esp32Audio::Impl::send_results()
{
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    std::unique_lock lock(result_mutex);
    while (!result_stopping)
    {
        result_ready.wait(lock, [this] { return result_stopping || pending_result.has_value(); });
        if (result_stopping) break;
        const auto result = std::move(*pending_result);
        pending_result.reset();
        const auto session = result_session;
        const auto interrupted = [this, session, &result] {
            return result_stopping || result_session != session || pending_result.has_value() ||
                (result.completion && !result.completion->current());
        };
        const auto expires = Clock::now() + 15s;
        std::size_t offset = 0;
        while (offset < result.text.size() && !interrupted())
        {
            const auto count = std::min(kResultChunkBytes, result.text.size() - offset);
            const std::string_view application = offset == 0 ? std::string_view(result.application) : std::string_view{};
            const std::array<char, 6> fields{
                static_cast<char>(result.text.size()), static_cast<char>(result.text.size() >> 8),
                static_cast<char>(offset), static_cast<char>(offset >> 8),
                static_cast<char>(result.status), static_cast<char>(application.size()),
            };
            std::string packet(kResultChunk);
            for (unsigned i = 0; i < 8; ++i) packet.push_back(static_cast<char>(result.id >> (8 * i)));
            packet.append(fields.data(), fields.size()).append(application).append(result.text, offset, count);
            result_ack_id = result.id;
            result_ack_offset = static_cast<std::uint16_t>(offset + count);
            result_acknowledged = false;
            for (unsigned attempt = 0; attempt < 4 && !interrupted() && !result_acknowledged; ++attempt)
            {
                if (Clock::now() >= expires) break;
                link.send_text(FrameType::Control, packet);
                result_ready.wait_until(lock, std::min(expires, Clock::now() + 300ms), [&] {
                    return interrupted() || result_acknowledged;
                });
            }
            if (!result_acknowledged) break;
            offset += count;
        }
        result_ack_id = 0;
        if (result.completion)
        {
            result.completion->delivered = offset == result.text.size();
            result_ready.notify_all();
        }
    }
}

void Esp32Audio::Impl::queue_result(TranscriptDelivery delivery, std::string_view text, std::string_view application,
                                    std::shared_ptr<TranscriptCompletion> completion)
{
    const bool truncated = text.size() > kResultTextBytes;
    if (truncated) text = utf8_prefix(text, kResultTextBytes - kResultEllipsis.size());
    std::string bounded(text);
    if (truncated) bounded.append(kResultEllipsis);
    // The monotonic clock is shared across process restarts on the same computer.
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    last_result_id = std::max(last_result_id + 1, static_cast<std::uint64_t>(ticks));
    if (!result_sender.joinable()) result_sender = std::thread([this] { send_results(); });
    discard_pending_result();
    pending_result = TranscriptResult{last_result_id, static_cast<std::uint8_t>(delivery),
        std::move(bounded), std::string(application), std::move(completion)};
    result_ready.notify_all();
}

bool Esp32Audio::send_confirmed_transcript_result(TranscriptDelivery delivery, std::string_view text,
                                                  std::string_view application, std::function<bool()> current)
{
    if (text.empty() || text.size() > kResultTextBytes || !current) return false;
    std::unique_lock lock(impl_->result_mutex);
    if (impl_->result_stopping || !impl_->result_supported || !impl_->link.running() || !current()) return false;
    auto completion = std::make_shared<Impl::TranscriptCompletion>(
        Impl::TranscriptCompletion{std::move(current), std::nullopt});
    impl_->queue_result(delivery, text, result_application(application), completion);
    impl_->result_ready.wait(lock, [&] { return completion->delivered.has_value() || impl_->result_stopping; });
    return completion->delivered.value_or(false);
}

bool Esp32Audio::send_transcript_result(TranscriptDelivery delivery, std::string_view text, std::string_view application,
                                        bool require_chunked)
{
    if (text.empty() || (require_chunked && text.size() > kResultTextBytes)) return false;
    application = result_application(application);
    {
        std::lock_guard lock(impl_->result_mutex);
        if (impl_->result_stopping || !impl_->link.running()) return false;
        if (impl_->result_supported)
        {
            impl_->queue_result(delivery, text, application);
            return true;
        }
    }

    if (require_chunked) return false;

    const bool truncated = text.size() > kResultChunkBytes;
    if (truncated) text = utf8_prefix(text, kResultChunkBytes - kResultEllipsis.size());
    std::string command = (application.empty() ? "result:" : "result2:") +
        std::to_string(static_cast<unsigned>(delivery)) + ":";
    if (!application.empty())
    {
        command += std::to_string(application.size()) + ":";
        command.append(application);
    }
    command.append(text);
    if (truncated) command.append(kResultEllipsis);
    return impl_->link.send_text(FrameType::Control, command);
}

Esp32Audio::Statistics Esp32Audio::statistics() const
{
    Statistics snapshot;
    {
        std::lock_guard lock(impl_->statistics_mutex);
        snapshot = impl_->stats;
    }
    snapshot.quic = impl_->link.quic_statistics();
    return snapshot;
}

Esp32Audio::CaptureStatistics Esp32Audio::capture_statistics() const
{
    std::lock_guard lock(impl_->statistics_mutex);
    return impl_->capture_stats;
}

std::optional<Esp32Audio::CaptureStatistics> Esp32Audio::capture_statistics(
    std::optional<std::uint32_t> board_capture_id) const
{
    std::lock_guard lock(impl_->statistics_mutex);
    if (board_capture_id && impl_->capture_stats_id != board_capture_id) return std::nullopt;
    return impl_->capture_stats;
}
}
