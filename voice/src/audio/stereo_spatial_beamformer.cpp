#include "stereo_spatial_beamformer.hpp"

#include <algorithm>
#include <cmath>

namespace hmi::audio
{
namespace
{
constexpr float kAdaptation = 0.025f;
constexpr float kRegularization = 1.0e-7f;
constexpr float kMaximumWeightNorm = 1.0f;
constexpr float kCancellationMix = 0.25f;
constexpr float kMinimumSignalPower = 1.0e-8f;
constexpr float kMaximumNoisePower = 1.6e-5f;
constexpr float kMaximumNoiseCorrelation = 0.24f;
constexpr float kMinimumLaggedCoherence = 0.55f;
// At 16 kHz, three samples cover about 64 mm of acoustic path difference.
constexpr std::size_t kMaximumAcousticDelaySamples = 3;
constexpr unsigned kStableNoiseFrames = 3;
constexpr unsigned kSpeechHoldFrames = 5;
constexpr float kTargetLagTolerance = 0.25f;
constexpr float kMinimumLagPreference = 0.125f;
constexpr unsigned kStableTargetFrames = 3;
constexpr std::size_t kDirectionalFadeSamples = 16;

struct ChannelMetrics
{
    float sum = 0.0f;
    float square_sum = 0.0f;
    float peak = 0.0f;
    unsigned clipped_samples = 0;
    bool finite = true;

    void add(float raw, float calibrated) noexcept
    {
        finite = finite && std::isfinite(raw);
        clipped_samples += std::abs(raw) >= 0.995f;
        sum += calibrated;
        square_sum += calibrated * calibrated;
        peak = std::max(peak, std::abs(calibrated));
    }

    float power(float sample_count) const noexcept
    {
        const float mean = sum / sample_count;
        return std::max(0.0f, square_sum / sample_count - mean * mean);
    }

    bool usable(std::size_t sample_count) const noexcept
    {
        return finite && clipped_samples * 20 < sample_count;
    }
};

bool has_lagged_coherence(std::span<const float> left, std::span<const float> right,
                          float left_mean, float right_mean, float normalizer) noexcept
{
    for (std::size_t lag = 1; lag <= kMaximumAcousticDelaySamples && lag < left.size(); ++lag)
    {
        float left_leading = 0.0f;
        float right_leading = 0.0f;
        for (std::size_t i = lag; i < left.size(); ++i)
        {
            left_leading += (left[i - lag] - left_mean) * (right[i] - right_mean);
            right_leading += (left[i] - left_mean) * (right[i - lag] - right_mean);
        }
        const float threshold = kMinimumLaggedCoherence * normalizer * static_cast<float>(left.size() - lag);
        if (std::abs(left_leading) >= threshold || std::abs(right_leading) >= threshold) return true;
    }
    return false;
}

std::optional<StereoDirectionEstimate> measure_stereo_delay(std::span<const float> stereo, float polarity) noexcept
{
    constexpr float maximum_lag = static_cast<float>(kMaximumAcousticDelaySamples);
    constexpr int radius = static_cast<int>(kMaximumAcousticDelaySamples) + 1; // Neighbors for the peak fit.
    constexpr int minimum_frames = 80;
    constexpr double minimum_power_ratio = 0.0625;
    constexpr float minimum_coherence = 0.80f;
    constexpr float minimum_separation = 0.10f;
    constexpr float minimum_curvature = 0.08f;
    const int frames = static_cast<int>(stereo.size() / 2);
    if (frames < minimum_frames) return std::nullopt;

    std::array<float, 2 * radius + 1> correlation{};
    const int count = frames - 2 * radius;
    for (int lag = -radius; lag <= radius; ++lag)
    {
        double left_sum = 0.0, right_sum = 0.0, cross = 0.0;
        double left_square = 0.0, right_square = 0.0;
        // Keep the left window identical for every lag so the edge of a
        // transient cannot change the sample count or the reference signal.
        for (int frame = radius; frame < frames - radius; ++frame)
        {
            const double left = stereo[static_cast<std::size_t>(2 * frame)];
            const double right = polarity * stereo[static_cast<std::size_t>(2 * (frame + lag) + 1)];
            left_sum += left;
            right_sum += right;
            left_square += left * left;
            right_square += right * right;
            cross += left * right;
        }
        const double left_energy = left_square - left_sum * left_sum / count;
        const double right_energy = right_square - right_sum * right_sum / count;
        const double weaker = std::min(left_energy, right_energy);
        const double stronger = std::max(left_energy, right_energy);
        if (weaker <= std::max(static_cast<double>(kMinimumSignalPower) * count,
                              minimum_power_ratio * stronger)) continue;
        const double covariance = cross - left_sum * right_sum / count;
        correlation[static_cast<std::size_t>(lag + radius)] =
            static_cast<float>(std::clamp(covariance / std::sqrt(left_energy * right_energy), -1.0, 1.0));
    }

    const auto best = std::max_element(correlation.begin(), correlation.end());
    if (best == correlation.begin() || best == correlation.end() - 1 || *best < minimum_coherence)
        return std::nullopt;
    // Neighboring points belong to the same interpolated peak. A second
    // distant peak or a flat one is too ambiguous to report a direction.
    for (auto candidate = correlation.begin(); candidate != correlation.end(); ++candidate)
        if (std::abs(candidate - best) > 1 && *best - *candidate < minimum_separation)
            return std::nullopt;
    const float curvature = 2.0f * *best - best[-1] - best[1];
    if (curvature < minimum_curvature) return std::nullopt;
    const float fractional = 0.5f * (best[1] - best[-1]) / curvature;
    const float lag = static_cast<float>(best - correlation.begin() - radius) + fractional;
    // The finite window can skew the interpolated peak slightly at the exact limit.
    constexpr float boundary_fit_tolerance = 0.01f;
    if (std::abs(lag) > maximum_lag + boundary_fit_tolerance) return std::nullopt;
    return StereoDirectionEstimate{std::clamp(lag, -maximum_lag, maximum_lag), *best};
}
}

bool valid_microphone_calibration(const MicrophoneCalibration &value) noexcept
{
    return std::isfinite(value.gain) && value.gain >= 0.25f && value.gain <= 4.0f &&
           std::isfinite(value.delay_samples) && value.delay_samples >= 0.0f && value.delay_samples <= 8.0f;
}

bool valid_directional_mix_calibration(const DirectionalMixCalibration &value) noexcept
{
    constexpr float maximum_lag = static_cast<float>(kMaximumAcousticDelaySamples);
    return std::isfinite(value.target_lag_samples) && std::abs(value.target_lag_samples) <= maximum_lag &&
           std::isfinite(value.interference_lag_samples) && std::abs(value.interference_lag_samples) <= maximum_lag &&
           std::abs(value.target_lag_samples - value.interference_lag_samples) >= 2.0f * kTargetLagTolerance &&
           std::isfinite(value.left_weight) && value.left_weight >= 0.40f && value.left_weight <= 0.60f;
}

bool StereoSpatialBeamformer::set_calibration(const std::array<MicrophoneCalibration, 2> &calibration) noexcept
{
    if (!std::all_of(calibration.begin(), calibration.end(), valid_microphone_calibration))
        return false;
    calibration_ = calibration;
    reset();
    return true;
}

bool StereoSpatialBeamformer::set_directional_mix(std::optional<DirectionalMixCalibration> calibration) noexcept
{
    if (calibration && !valid_directional_mix_calibration(*calibration)) return false;
    directional_mix_ = calibration;
    target_direction_frames_ = 0;
    directional_mix_applied_ = false;
    return true;
}

void StereoSpatialBeamformer::reset() noexcept
{
    for (auto &channel : delay_history_) channel.fill(0.0f);
    delay_position_ = 0;
    input_primed_ = false;
    left_mix_ = 0.5f;
    output_primed_ = false;
    previous_noise_power_ = 0.0f;
    candidate_frames_ = 0;
    speech_hold_frames_ = 0;
    reference_.fill(0.0f);
    weights_.fill(0.0f);
    reference_position_ = 0;
    direction_estimate_.reset();
    target_direction_frames_ = 0;
    directional_mix_applied_ = false;
}

float StereoSpatialBeamformer::calibrate(std::size_t channel, float sample) noexcept
{
    const auto &calibration = calibration_[channel];
    const float gain = calibration.inverted ? -calibration.gain : calibration.gain;
    const float input = std::isfinite(sample) ? gain * std::clamp(sample, -1.0f, 1.0f) : 0.0f;
    if (calibration.delay_samples == 0.0f) return input;

    auto &history = delay_history_[channel];
    if (!input_primed_) history.fill(input);
    history[delay_position_] = input;
    const auto whole = static_cast<std::size_t>(calibration.delay_samples);
    const float fraction = calibration.delay_samples - static_cast<float>(whole);
    const auto recent = (delay_position_ - whole) & kDelayMask;
    const auto older = (recent - 1) & kDelayMask;
    return std::lerp(history[recent], history[older], fraction);
}

float StereoSpatialBeamformer::cancel_noise(float target, float reference) noexcept
{
    reference_[reference_position_] = reference;

    float prediction = 0.0f;
    float reference_energy = kRegularization;
    for (std::size_t tap = 0; tap < kTaps; ++tap)
    {
        const float sample = reference_[(reference_position_ - tap) & kMask];
        prediction += weights_[tap] * sample;
        reference_energy += sample * sample;
    }

    const float error = target - prediction;
    if (reference_energy > 4.0f * kRegularization)
    {
        const float step = kAdaptation * error / reference_energy;
        float norm_squared = 0.0f;
        for (std::size_t tap = 0; tap < kTaps; ++tap)
        {
            const float sample = reference_[(reference_position_ - tap) & kMask];
            weights_[tap] += step * sample;
            norm_squared += weights_[tap] * weights_[tap];
        }
        if (norm_squared > kMaximumWeightNorm * kMaximumWeightNorm)
        {
            const float scale = kMaximumWeightNorm / std::sqrt(norm_squared);
            for (float &weight : weights_) weight *= scale;
        }
    }

    reference_position_ = (reference_position_ + 1) & kMask;
    return target - kCancellationMix * prediction;
}

StereoBeamformerFrameMode StereoSpatialBeamformer::process_frame(std::span<const float> stereo,
                                                                 std::span<float> mono,
                                                                 bool from_packet, bool measure_direction,
                                                                 StereoBeamformerProcessing processing) noexcept
{
    using Mode = StereoBeamformerFrameMode;
    const bool adaptive = processing == StereoBeamformerProcessing::Adaptive;
    direction_estimate_.reset();
    directional_mix_applied_ = false;
    if (mono.size() > kFrameSamples || stereo.size() != mono.size() * 2)
    {
        target_direction_frames_ = 0;
        std::fill(mono.begin(), mono.end(), 0.0f);
        return Mode::PairFallback;
    }
    if (mono.empty())
    {
        target_direction_frames_ = 0;
        return Mode::Balanced;
    }

    std::array<float, kFrameSamples> left{};
    std::array<float, kFrameSamples> right{};
    ChannelMetrics left_metrics, right_metrics;
    float cross = 0.0f;
    for (std::size_t index = 0; index < mono.size(); ++index)
    {
        const float raw_left = stereo[index * 2];
        const float raw_right = stereo[index * 2 + 1];
        left[index] = calibrate(0, raw_left);
        right[index] = calibrate(1, raw_right);
        input_primed_ = true;
        delay_position_ = (delay_position_ + 1) & kDelayMask;
        if (!from_packet) continue;
        left_metrics.add(raw_left, left[index]);
        right_metrics.add(raw_right, right[index]);
        cross += left[index] * right[index];
    }

    // Concealment only advances the sample timeline. Preserve the last real
    // channel choice and exclude synthetic audio from all adaptation evidence.
    Mode mode = from_packet ? Mode::Balanced : Mode::Synthetic;
    float desired_left_mix = from_packet ? 0.5f : left_mix_;
    if (from_packet)
    {
        const float count = static_cast<float>(mono.size());
        const float left_power = left_metrics.power(count);
        const float right_power = right_metrics.power(count);
        const float strong_power = std::max(left_power, right_power);
        const float weak_power = std::min(left_power, right_power);
        const float normalizer = std::sqrt(left_power * right_power);
        const float left_mean = left_metrics.sum / count;
        const float right_mean = right_metrics.sum / count;
        const float covariance = cross / count - left_mean * right_mean;
        const float correlation = normalizer > kMinimumSignalPower ? covariance / normalizer : 0.0f;
        const bool left_usable = left_metrics.usable(mono.size());
        const bool right_usable = right_metrics.usable(mono.size());
        const bool opposite_phase = strong_power > kMinimumSignalPower && correlation < -0.30f;
        const bool silent_channel = strong_power > kMinimumSignalPower && weak_power <= kMinimumSignalPower;
        if (!left_usable || !right_usable || opposite_phase || silent_channel)
        {
            mode = Mode::PairFallback;
            bool use_left = left_usable == right_usable ? left_power >= right_power : left_usable;
            if (left_usable && right_usable && opposite_phase && weak_power * 2.0f >= strong_power)
            {
                // Nearly equal anti-phase channels can swap RMS order frame to
                // frame. Retain the currently selected side to avoid clicks.
                if (left_mix_ >= 0.75f) use_left = true;
                else if (left_mix_ <= 0.25f) use_left = false;
            }
            desired_left_mix = use_left ? 1.0f : 0.0f;
            // A clipped or nonfinite channel must leave the mix immediately.
            if (left_usable != right_usable) left_mix_ = desired_left_mix;
            speech_hold_frames_ = kSpeechHoldFrames;
        }
        else if (adaptive)
        {
            const float power = 0.5f * (left_power + right_power);
            const float peak = std::max(left_metrics.peak, right_metrics.peak);
            const bool plausible_speech = power > kMinimumSignalPower &&
                (correlation > 0.35f || power > kMaximumNoisePower || peak * peak > 16.0f * power);
            if (plausible_speech) speech_hold_frames_ = kSpeechHoldFrames;
            if (speech_hold_frames_ > 0)
            {
                mode = Mode::SpeechProtected;
                if (!plausible_speech) --speech_hold_frames_;
            }
            else if (power > kMinimumSignalPower && power <= kMaximumNoisePower &&
                     std::abs(correlation) <= kMaximumNoiseCorrelation)
            {
                // A nearby source can be coherent after a small inter-mic
                // delay even if its two channels are in quadrature at lag zero.
                if (has_lagged_coherence(std::span(left).first(mono.size()), std::span(right).first(mono.size()),
                                         left_mean, right_mean, normalizer))
                {
                    mode = Mode::SpeechProtected;
                    speech_hold_frames_ = kSpeechHoldFrames;
                }
                else
                {
                    // Update only on steady, quiet, weakly coherent real audio.
                    if (previous_noise_power_ > 0.0f && power <= 1.6f * previous_noise_power_ &&
                        previous_noise_power_ <= 1.6f * power)
                        candidate_frames_ = std::min(kStableNoiseFrames, candidate_frames_ + 1);
                    else
                        candidate_frames_ = 1;
                    previous_noise_power_ = power;
                    if (candidate_frames_ == kStableNoiseFrames) mode = Mode::NoiseCandidate;
                }
            }
            else
            {
                candidate_frames_ = 0;
                previous_noise_power_ = 0.0f;
            }
        }
    }

    if (adaptive && mode != Mode::NoiseCandidate)
    {
        // Nothing following speech, an untrusted pair or a gap may reuse old
        // blocking-reference samples. Keep learned weights frozen.
        reference_.fill(0.0f);
        reference_position_ = 0;
        if (mode != Mode::Balanced || previous_noise_power_ == 0.0f)
        {
            candidate_frames_ = 0;
            previous_noise_power_ = 0.0f;
        }
    }

    if (measure_direction && from_packet && mode != Mode::PairFallback &&
        left_metrics.clipped_samples == 0 && right_metrics.clipped_samples == 0)
    {
        const float polarity = calibration_[0].inverted == calibration_[1].inverted ? 1.0f : -1.0f;
        direction_estimate_ = measure_stereo_delay(stereo, polarity);
    }

    float mix_delta = 0.0f;
    if (!adaptive && directional_mix_ && direction_estimate_)
    {
        const float lag = direction_estimate_->lag_samples;
        const float target_error = std::abs(lag - directional_mix_->target_lag_samples);
        const float interference_error = std::abs(lag - directional_mix_->interference_lag_samples);
        const bool matches = target_error < kTargetLagTolerance && target_error + kMinimumLagPreference < interference_error;
        target_direction_frames_ = matches ? std::min(kStableTargetFrames, target_direction_frames_ + 1) : 0;
        if (target_direction_frames_ == kStableTargetFrames) mix_delta = directional_mix_->left_weight - 0.5f;
    }
    else
    {
        target_direction_frames_ = 0;
    }
    directional_mix_applied_ = mix_delta != 0.0f;

    if (!output_primed_)
    {
        left_mix_ = desired_left_mix;
        output_primed_ = true;
    }
    for (std::size_t index = 0; index < mono.size(); ++index)
    {
        left_mix_ = std::lerp(left_mix_, desired_left_mix, 0.125f);
        float left_weight = left_mix_;
        if (directional_mix_applied_)
        {
            // Leave both edges at the baseline so the next frame can fall
            // back immediately without a discontinuity in the mix gain.
            const auto fade = std::min({index, mono.size() - 1 - index, kDirectionalFadeSamples});
            left_weight += mix_delta * (static_cast<float>(fade) / static_cast<float>(kDirectionalFadeSamples));
        }
        // Only a qualified background frame uses NLMS. Protected voice and
        // untrusted input use the calibrated sum or single-mic fallback.
        const float target = std::lerp(right[index], left[index], left_weight);
        const float output = mode == Mode::NoiseCandidate
            ? cancel_noise(target, 0.5f * (left[index] - right[index])) : target;
        mono[index] = std::clamp(output, -1.0f, 1.0f);
    }
    return mode;
}
}
