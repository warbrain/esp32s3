#pragma once

#include "net/audio_link.hpp"
#include "audio/stereo_spatial_beamformer.hpp"

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace hmi::net
{
// The ESP32-S3 board as the microphone and speaker of the HMI.
//
// The board's stereo uplink is processed at 48 kHz and reduced to 16 kHz.
class Esp32Audio
{
public:
    enum class TranscriptDelivery : std::uint8_t { Written = 1, Unconfirmed = 2, NotWritten = 3 };
    // Frame counts and positions use the 16 kHz sink clock.
    using MicSink = std::function<void(const float *mono, std::size_t frames, std::int64_t start_frame)>;
    // Both buffers represent the same frames and are valid during the callback.
    // Stereo samples are interleaved left, right.
    using StereoMicSink = std::function<void(const float *mono, const float *interleaved,
                                            std::size_t frames, std::int64_t start_frame)>;
    // Observe the decoded 48 kHz stereo samples on the receive thread.
    // The buffer is interleaved left/right and valid only during the callback.
    using UplinkProbeSink = std::function<void(const float *interleaved, std::size_t frames)>;
    // Board-side button events arrive as Control frames ("ptt_down" / "ptt_up").
    using ControlSink = std::function<void(const char *text, std::size_t size)>;
    using UplinkClock = std::function<std::chrono::steady_clock::time_point()>;

    Esp32Audio();
    explicit Esp32Audio(UplinkClock clock);
    ~Esp32Audio();
    Esp32Audio(const Esp32Audio &) = delete;
    Esp32Audio &operator=(const Esp32Audio &) = delete;

    // Set before the receive thread starts. An active stream keeps its calibration.
    bool set_microphone_calibration(const std::array<audio::MicrophoneCalibration, 2> &calibration) noexcept;
    bool set_directional_mix(std::optional<audio::DirectionalMixCalibration> calibration) noexcept;
    bool set_direction_diagnostics(bool enabled) noexcept;
    // Set before starting the link. An empty callback clears the probe.
    bool set_uplink_probe_sink(UplinkProbeSink sink);

    // Connects, asks the board to start streaming and decodes until stop().
    bool start(const AudioLinkConfig &config, MicSink sink, ControlSink control, std::string *error);
    bool start_with_stereo(const AudioLinkConfig &config, StereoMicSink sink, ControlSink control, std::string *error);
    void stop();
    bool running() const noexcept;

    static constexpr double min_stream_gain_db = -12.0;
    static constexpr double max_stream_gain_db = 12.0;
    struct PlaybackLevelStatistics
    {
        int source_sample_rate = 0;
        int transport_sample_rate = 0;
        std::size_t source_frames = 0;
        std::size_t transport_frames = 0;
        double pre_gain_peak_dbfs = -120.0;
        double pre_gain_rms_dbfs = -120.0;
        double active_pre_gain_rms_dbfs = -120.0;
        double gain_db = 0.0;
        double post_gain_peak_dbfs = -120.0;
        double post_gain_rms_dbfs = -120.0;
        std::uint64_t limited_samples = 0;
        std::uint64_t clipped_samples = 0;
        std::uint64_t invalid_samples = 0;
    };
    // Queues mono PCM for the board's Opus sender. A fixed gain in dB keeps
    // streaming chunks consistent. An empty gain normalizes a complete segment.
    // The optional callback must only inspect thread-safe cancellation state.
    bool play(const float *samples, std::size_t frames, int sample_rate = 16000,
              PlaybackLevelStatistics *levels = nullptr, std::optional<double> stream_gain_db = std::nullopt,
              const std::function<bool()> &cancelled = {});

    // Drops every queued buffer and stops the item being sent.
    void cancel_playback(bool notify_board = true);

    // Blocks until the player thread has drained the queue (shutdown/tests).
    void flush_playback();

    // True while queued audio is waiting or the player is sending it.
    bool playback_active() const;

    // Starts or stops the board's uplink without closing the link; TTS playback
    // must keep working after the microphone is released.
    bool request_capture(bool on);
    enum class CaptureFinishResult { Unsupported, Interrupted, SendFailed, Reported, TimedOut };
    // Called by the capture controller, outside the receive callback, at the host duration limit.
    CaptureFinishResult finish_quic_vad_capture(std::uint32_t id, std::chrono::milliseconds max_wait);
    enum class CaptureArchiveResult { NotNeeded, Unsupported, Interrupted, SendFailed, TimedOut, Invalid, Recovered };
    struct CaptureArchiveRecovery
    {
        CaptureArchiveResult result = CaptureArchiveResult::Unsupported;
        std::string_view reason;
        std::uint16_t archive_limit_frames = 0;
        std::uint16_t source_frames = 0;
        std::uint64_t live_missing = 0;
        std::uint64_t live_unrecovered = 0;
        std::uint64_t archive_frames_requested = 0; // Missing originals requested on the reliable stream.
        std::uint64_t archive_frames_restored = 0;  // Requested originals verified through complete archive decode.
        std::uint64_t archive_live_replay_frames_reused = 0; // Live replays excluded from the terminal request mask.
        std::uint64_t archive_wait_us = 0;         // Request submission through response or deadline.
        std::uint64_t archive_decode_us = 0;       // Detached decode and waveform reconstruction, on success.
        std::uint64_t archive_directional_mix_blocks = 0;
    };
    // Runs after the live end report, outside the receive callback and runtime locks.
    // Recovered audio is whole-capture 16 kHz mono. Other outcomes leave mono unchanged.
    CaptureArchiveRecovery recover_quic_capture(std::uint32_t id, std::chrono::milliseconds max_wait,
                                                std::vector<float> &mono, bool force = false);
    bool request_wifi_diagnostics();
    bool reply_vad_status(bool ready);
    bool reply_vad_capture(std::uint32_t id, bool accepted);
    // Only indexed Wi-Fi grants are safe to retry proactively.
    std::optional<bool> retry_indexed_vad_grant(std::uint32_t id);
    bool set_voice_emotion(std::uint32_t capture_id, std::uint8_t expression);
    bool set_asr_processing(bool active);
    bool refresh_readback_pending();
    bool set_assistant_ready(bool ready, bool online = false);
    bool supports_online_assistant() const;
    bool send_assistant_draft(std::string_view text, std::function<bool()> current);
    bool acknowledge_assistant_control(std::uint32_t id, bool accepted);
    bool supports_transcript_results() const;
    // Queues the newest final transcript and its input outcome when the board
    // supports chunking. Older boards receive a single, shorter result.
    bool send_transcript_result(TranscriptDelivery delivery, std::string_view text, std::string_view application = {},
                                bool require_chunked = false);
    // Waits for the final chunk to be acknowledged. The predicate may run on
    // the sender thread and must only inspect thread-safe state.
    bool send_confirmed_transcript_result(TranscriptDelivery delivery, std::string_view text,
                                          std::string_view application, std::function<bool()> current);

    // Board speaker volume, 0..100; the board persists it in NVS.
    bool set_volume(int percent);

    // Diagnostics from the last stream.
    struct Statistics
    {
        std::uint64_t frames_received = 0;
        std::uint64_t decode_errors = 0;
        std::uint64_t frames_sent = 0;
        std::uint64_t send_errors = 0;
        std::uint64_t playback_pacing_resets = 0;
        std::string last_error;
        std::optional<QuicLinkStatistics> quic;
    };
    Statistics statistics() const;

    // Counts for the current or most recently started capture. Without indexed
    // uplink, missing frames and DMA overflows are unknown.
    struct CaptureStatistics
    {
        bool indexed = false;
        bool have_final_status = false;
        std::uint16_t frames_offered = 0; // Board-reported timeline length, valid with have_final_status.
        // Largest missing indexed Opus sequence range before FEC/PLC, including the reported tail.
        std::uint16_t longest_opus_gap_frames = 0;
        std::uint16_t longest_opus_gap_start_sequence = 0; // Valid only with a nonzero gap.
        std::uint64_t frames_received = 0;
        std::uint64_t frames_missing = 0;
        std::uint64_t decode_errors = 0;
        std::uint64_t dma_overflows = 0;
        std::uint64_t frames_concealed = 0;
        // Full-frame in-band redundancy decoded from the following packet.
        std::uint64_t frames_fec_decode_output = 0;
        std::uint64_t frames_plc_concealed = 0;
        // Sum of codec call wall time for each live concealment method.
        std::uint64_t fec_decode_attempts = 0;
        std::uint64_t fec_decode_us = 0;
        std::uint64_t plc_decode_attempts = 0;
        std::uint64_t plc_decode_us = 0;
        std::uint64_t frames_unrecovered = 0;
        std::uint64_t late_or_duplicate = 0;
        std::uint64_t frames_reordered = 0;
        std::uint64_t reorder_timeouts = 0;
        std::uint64_t frames_retransmitted = 0; // Unique requested replay frames successfully decoded.
        std::uint64_t repair_requests = 0;      // NACKs sent, including a bounded retry.
        std::uint64_t adaptive_jitter_samples = 0; // Unique Opus packet timing observations.
        unsigned adaptive_jitter_peak_ms = 0;     // Extra transit time above the rolling minimum.
        unsigned adaptive_jitter_wait_max_ms = 0; // Greatest wait budget armed for a gap.
        bool pcm16_uplink = false;             // Negotiated QUIC format, valid once the capture starts.
        std::uint64_t pcm16_incomplete_frames = 0; // Partially received logical frames included in frames_missing.
        // Milliseconds before the board received the automatic-capture grant.
        std::optional<std::uint32_t> first_frame_age_ms;
        // Decoded/downsampled channel moments before the mono spatial filter.
        // Concealed frames are excluded.
        std::uint64_t stereo_samples = 0;
        // Samples delivered from complete two-channel audio frames marked as raw board stereo.
        std::uint64_t raw_stereo_coded_samples = 0;
        double left_sum_squares = 0.0;
        double right_sum_squares = 0.0;
        double stereo_sum_products = 0.0;
        bool raw_stereo_uplink = false;
        bool board_filtered_stereo_uplink = false;
        std::uint64_t spatial_speech_blocks = 0;
        std::uint64_t spatial_noise_blocks = 0;
        std::uint64_t spatial_fallback_blocks = 0;
        std::uint64_t spatial_synthetic_blocks = 0;
        double spatial_input_sum_squares = 0.0;
        double spatial_output_sum_squares = 0.0;
        double spatial_correction_sum_squares = 0.0;
        std::uint64_t direction_blocks = 0;
        double direction_lag_sum = 0.0;
        double direction_lag_sum_squares = 0.0;
        double direction_coherence_sum = 0.0;
        std::uint64_t directional_mix_blocks = 0;
    };
    CaptureStatistics capture_statistics() const;
    // With an ID, reject snapshots from another capture or after a link reset.
    std::optional<CaptureStatistics> capture_statistics(std::optional<std::uint32_t> board_capture_id) const;

private:
    friend struct Esp32AudioTestAccess;
    using UplinkControlSender = std::function<bool(const std::string &)>;
    Esp32Audio(UplinkClock clock, UplinkControlSender send_uplink_control);
    bool initialize_uplink(const AudioLinkConfig &config, std::string *error);
    void receive_uplink_frame(FrameHeader header, const std::uint8_t *payload, std::size_t size,
                              const StereoMicSink &mic, const ControlSink &on_control);
    void receive_archive_frame(FrameHeader header, const std::uint8_t *payload, std::size_t size);
    void enable_capture_archive(const std::function<bool(const std::string &)> &send);
    bool service_pending_uplink(const StereoMicSink &mic, const ControlSink &on_control);
    CaptureFinishResult finish_quic_vad_capture(std::uint32_t id, std::chrono::milliseconds max_wait,
                                                 const std::function<bool(const std::string &)> &send);
    CaptureArchiveRecovery recover_quic_capture(std::uint32_t id, std::chrono::milliseconds max_wait,
                                                std::vector<float> &mono, bool force,
                                                const std::function<bool(const std::string &)> &send);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
