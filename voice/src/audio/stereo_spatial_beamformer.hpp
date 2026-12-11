#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <span>

namespace hmi::audio
{
struct MicrophoneCalibration
{
    float gain = 1.0f;
    float delay_samples = 0.0f; // Nonnegative delay at 16 kHz. Delay the earlier channel.
    bool inverted = false;
};

bool valid_microphone_calibration(const MicrophoneCalibration &value) noexcept;

struct DirectionalMixCalibration
{
    // Signed lags at 16 kHz, measured with the same setup as direction_estimate().
    float target_lag_samples = 0.0f;
    float interference_lag_samples = 0.0f;
    float left_weight = 0.5f;

    bool operator==(const DirectionalMixCalibration &) const = default;
};

bool valid_directional_mix_calibration(const DirectionalMixCalibration &value) noexcept;

enum class StereoBeamformerFrameMode
{
    Balanced,
    SpeechProtected,
    NoiseCandidate,
    PairFallback,
    Synthetic
};

enum class StereoBeamformerProcessing
{
    Adaptive,
    CalibrationOnly
};

struct StereoDirectionEstimate
{
    // Positive when the left microphone leads the right at 16 kHz.
    // Measured before the configured channel delays.
    float lag_samples = 0.0f;
    float coherence = 0.0f; // Normalized cross-correlation at the selected sample lag.
};

// The decoded stereo stays available for other consumers. Calibration,
// directional mixing and cancellation apply only to the mono ASR feed.
class StereoSpatialBeamformer
{
public:
    static constexpr std::size_t kFrameSamples = 320;

    bool set_calibration(const std::array<MicrophoneCalibration, 2> &calibration) noexcept;
    bool set_directional_mix(std::optional<DirectionalMixCalibration> calibration) noexcept;
    void reset() noexcept;
    // One 16 kHz decoded block, with two interleaved input samples per output.
    // Pass from_packet=false for Opus FEC or PLC. They cannot train the filter.
    StereoBeamformerFrameMode process_frame(std::span<const float> stereo, std::span<float> mono,
                                            bool from_packet, bool measure_direction = false,
                                            StereoBeamformerProcessing processing = StereoBeamformerProcessing::Adaptive) noexcept;
    // The most recent frame only. A confident zero lag is a valid result.
    std::optional<StereoDirectionEstimate> direction_estimate() const noexcept { return direction_estimate_; }
    bool directional_mix_applied() const noexcept { return directional_mix_applied_; }

private:
    static constexpr std::size_t kTaps = 16;
    static constexpr std::size_t kMask = kTaps - 1;
    static constexpr std::size_t kDelayHistory = 16;
    static constexpr std::size_t kDelayMask = kDelayHistory - 1;

    float calibrate(std::size_t channel, float sample) noexcept;
    float cancel_noise(float target, float reference) noexcept;

    std::array<MicrophoneCalibration, 2> calibration_{};
    std::array<std::array<float, kDelayHistory>, 2> delay_history_{};
    std::size_t delay_position_ = 0;
    bool input_primed_ = false;
    float left_mix_ = 0.5f;
    bool output_primed_ = false;
    float previous_noise_power_ = 0.0f;
    unsigned candidate_frames_ = 0;
    unsigned speech_hold_frames_ = 0;

    std::array<float, kTaps> reference_{};
    std::array<float, kTaps> weights_{};
    std::size_t reference_position_ = 0;
    std::optional<StereoDirectionEstimate> direction_estimate_;
    std::optional<DirectionalMixCalibration> directional_mix_;
    unsigned target_direction_frames_ = 0;
    bool directional_mix_applied_ = false;
};
}
