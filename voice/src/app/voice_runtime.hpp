#pragma once

#include "app/capture_hud.hpp"
#include "app/local_assistant.hpp"
#include "audio/stereo_spatial_beamformer.hpp"

#include <cstddef>
#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace hmi::base { class Logger; }

namespace hmi::app
{
enum class SpeakerMode { Disabled, Enroll, Shadow };

struct TargetSpeakerOptions
{
    bool enabled = false;
    std::filesystem::path separator_model;
    std::optional<float> min_score;
    std::optional<float> min_margin;
};

struct VoiceOptions
{
    std::string backend = "auto";
    int threads = 4;
    bool tts_enabled = false;
    bool tts_prewarm = true;
    bool history_enabled = true;
    std::filesystem::path audio_sample_directory; // Unique directory for this explicitly enabled run.
    bool save_capture_samples = false;
    bool save_asr_samples = false;
    SpeakerMode speaker_mode = SpeakerMode::Disabled;
    bool enroll_whisper_speaker = false;
    bool replace_speaker_profile = false;
    TargetSpeakerOptions target_speaker;
    bool echo_cancel = false;
    bool echo_shadow = false;
    bool allow_terminal_input = false;
    bool allow_wechat_input = false;
    AssistantOptions assistant;
    double preview_interval_seconds = 0.65;
    bool refine = true;
    int maximum_audio_seconds = 30;
    bool vad_enabled = true;
    float vad_threshold = 0.35f;
    std::filesystem::path asr_model;
    std::filesystem::path asr_lora;
    std::string tts_model_family = "qwen3_tts";
    std::filesystem::path tts_model;
    std::filesystem::path tts_voxcpm2_reference_wav;
    std::string tts_voxcpm2_style;
    std::optional<double> tts_gain_db; // Fixed digital gain before board playback encoding.
    std::filesystem::path vad_model;
    // Endpoint and transport for the board microphone.
    struct AudioSourceOptions
    {
        bool use_quic = true;
        int ble_relay_port = 5000;
        int volume = 70; // Board speaker volume, 0..100.
        std::string quic_bind = "0.0.0.0";
        std::string quic_mdns_host = "voice";
        std::string quic_server_name; // Certificate identity, defaulting to the mDNS FQDN.
        int quic_port = 5443;
        std::string quic_certificate;
        std::string quic_device_key;
        bool quic_pcm16_uplink = false;
        bool quic_adaptive_opus_jitter = true;
        int quic_playback_rate_hz = 48000;
        std::array<audio::MicrophoneCalibration, 2> stereo_calibration{};
        bool capture_direction_diagnostics = false;
        std::optional<audio::DirectionalMixCalibration> directional_mix;
    } audio_source;
};

enum class VoiceState
{
    Stopped,
    Starting,
    Listening,
    Unavailable, // engine or model missing
    Error
};

struct VoiceEvent
{
    std::int64_t at_ms = 0; // Monotonic request time used for latency measurement.
    std::string transcript;
    float confidence = -1.0f; // Negative when no recognition confidence was reported.
    std::string rule;
    std::string action;
    std::string detail;
    bool ok = false;
    double latency_ms = 0.0;
    bool cancelled = false;
    bool skipped = false;
    std::string speech_text; // Actual TTS payload, which can differ from a command transcript.
    std::uint64_t sequence = 0;
    std::int64_t recorded_at_ms = 0; // Unix epoch milliseconds when the outcome is published; zero before recording.
    double asr_ms = -1.0; // This utterance's preview and final inference time; negative when not applicable.
    double tts_ms = -1.0; // This accepted speech request's synthesis time, excluding playback waits; negative when unavailable.
    double text_ready_ms = -1.0; // Request-to-text-delivered time; negative when no text was injected.
    double speech_end_ms = -1.0; // Request-to-reply-queued time (playback itself runs on the player thread); negative when not spoken.
    std::uint64_t request_id = 0; // Shared by capture, recognition, input and automatic readback.
    double queue_ms = -1.0;
    double rule_ms = -1.0;
    double action_ms = -1.0;
    std::string stop_reason;
    std::string input_delivery; // Empty for legacy outcomes and actions without text delivery.
};

struct VoiceLinkCapture
{
    std::uint64_t request_id = 0;
    std::uint64_t received_frames = 0;
    std::uint64_t missing_frames = 0;
    std::uint64_t concealed_frames = 0;
    std::uint64_t decode_errors = 0;
    std::uint64_t dma_overflows = 0;
    bool end_report = false;
};

// Current transcription and readback state for the command-line service.
struct VoiceSnapshot
{
    VoiceState state = VoiceState::Stopped;
    bool engine_ready = false;
    bool model_ready = false;
    bool board_connected = false;
    bool board_relay_connected = false;
    bool speaker_finished = false;
    bool speaker_succeeded = false;
    std::uint64_t transcription_request_id = 0;
    VoiceLinkCapture link_capture;
    std::string status; // human readable: "ready", "loading model", "mic denied"...
    std::string last_transcript;
    float last_confidence = 0.0f;
    std::deque<VoiceEvent> recent; // oldest first, capped at 20
    std::string backend;
    int inference_threads = 0;
    bool transcript_final = true;
    std::size_t chunk_samples = 0;
    std::uint64_t partial_revision = 0;
    bool awaiting_release = false;
    bool tts_enabled = false;
    bool tts_available = false;
    bool tts_busy = false;
    std::string tts_error;
};

// Orchestrates board capture, transcription, editor delivery, and readback.
// Owns the worker threads; tick() dispatches on the caller's control thread.
class VoiceRuntime
{
public:
    explicit VoiceRuntime(base::Logger *logger = nullptr);
    ~VoiceRuntime();
    VoiceRuntime(const VoiceRuntime &) = delete;
    VoiceRuntime &operator=(const VoiceRuntime &) = delete;

    bool start(const VoiceOptions &options, std::string *error);
    void stop();

    void tick();
    VoiceSnapshot snapshot() const;
    CaptureHudState capture_hud_state() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
