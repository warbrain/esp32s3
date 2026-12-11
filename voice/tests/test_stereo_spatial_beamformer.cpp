#include "audio/stereo_spatial_beamformer.hpp"
#include "check.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>

namespace
{
using hmi::audio::DirectionalMixCalibration;
using hmi::audio::MicrophoneCalibration;
using hmi::audio::StereoBeamformerFrameMode;
using hmi::audio::StereoBeamformerProcessing;
using hmi::audio::StereoSpatialBeamformer;
using hmi::audio::valid_directional_mix_calibration;
constexpr auto samples = StereoSpatialBeamformer::kFrameSamples;
using Stereo = std::array<float, samples * 2>;
using Mono = std::array<float, samples>;

float tone(std::size_t sample, float cycles) noexcept
{
    return std::sin(2.0f * std::numbers::pi_v<float> * cycles * static_cast<float>(sample) / static_cast<float>(samples));
}

Stereo delayed_pair(float lag)
{
    constexpr int padding = 4;
    const auto whole_lag = static_cast<int>(std::floor(lag));
    const float fractional = lag - static_cast<float>(whole_lag);
    std::array<float, samples + 2 * padding + 1> signal{};
    std::uint32_t state = 0x12345678u;
    for (auto &sample : signal)
    {
        state = state * 1664525u + 1013904223u;
        sample = 0.1f * (static_cast<float>(state >> 16) / 65535.0f - 0.5f);
    }
    Stereo input{};
    for (std::size_t frame = 0; frame < samples; ++frame)
    {
        const auto leading = frame + static_cast<std::size_t>(padding + whole_lag);
        input[frame * 2] = std::lerp(signal[leading], signal[leading + 1], fractional);
        input[frame * 2 + 1] = signal[frame + padding];
    }
    return input;
}
}

HMI_TEST(stereo_beamformer_calibrates_gain_polarity_and_fractional_delay)
{
    StereoSpatialBeamformer beamformer;
    const std::array<MicrophoneCalibration, 2> calibration{{{1.0f, 0.5f, false}, {2.0f, 0.0f, true}}};
    CHECK(beamformer.set_calibration(calibration));
    auto invalid = calibration;
    invalid[0].delay_samples = -0.5f;
    CHECK(!beamformer.set_calibration(invalid));
    invalid = calibration;
    invalid[1].gain = std::numeric_limits<float>::infinity();
    CHECK(!beamformer.set_calibration(invalid));

    Stereo input{};
    Mono expected{}, output{};
    float previous = 0.0f;
    for (std::size_t i = 0; i < samples; ++i)
    {
        const float current = 0.1f * tone(i, 6.0f);
        expected[i] = 0.5f * (current + previous);
        input[i * 2] = current;
        input[i * 2 + 1] = -0.5f * expected[i];
        previous = current;
    }
    beamformer.reset();
    CHECK(beamformer.process_frame(input, output, true) == StereoBeamformerFrameMode::SpeechProtected);
    for (std::size_t i = 0; i < samples; ++i)
        CHECK(std::abs(output[i] - expected[i]) < 1.0e-6f);
}

HMI_TEST(stereo_beamformer_uses_one_channel_when_the_pair_would_cancel_speech)
{
    StereoSpatialBeamformer beamformer;
    Stereo input{};
    Mono output{};
    for (std::size_t i = 0; i < samples; ++i)
    {
        input[i * 2] = 0.1f * tone(i, 5.0f);
        input[i * 2 + 1] = -input[i * 2];
    }
    CHECK(beamformer.process_frame(input, output, true) == StereoBeamformerFrameMode::PairFallback);
    for (std::size_t i = 0; i < samples; ++i)
        CHECK(std::abs(output[i] - input[i * 2]) < 1.0e-6f);

    for (std::size_t i = 0; i < samples; ++i) input[i * 2 + 1] = 0.0f;
    CHECK(beamformer.process_frame(input, output, true) == StereoBeamformerFrameMode::PairFallback);
    for (std::size_t i = 0; i < samples; ++i)
        CHECK(std::abs(output[i] - input[i * 2]) < 1.0e-6f);
}

HMI_TEST(stereo_beamformer_drops_a_newly_unusable_channel_immediately)
{
    StereoSpatialBeamformer beamformer;
    Stereo input{};
    Mono output{};
    for (std::size_t i = 0; i < samples; ++i)
        input[i * 2] = input[i * 2 + 1] = 0.1f * tone(i, 5.0f);

    CHECK(beamformer.process_frame(input, output, true) == StereoBeamformerFrameMode::SpeechProtected);
    for (std::size_t i = 0; i < samples; ++i) input[i * 2 + 1] = 1.0f;
    CHECK(beamformer.process_frame(input, output, true) == StereoBeamformerFrameMode::PairFallback);
    for (std::size_t i = 0; i < samples; ++i)
        CHECK(output[i] == input[i * 2]);
}

HMI_TEST(stereo_beamformer_preserves_a_quiet_but_usable_channel)
{
    StereoSpatialBeamformer beamformer;
    Stereo input{};
    Mono output{};
    for (std::size_t i = 0; i < samples; ++i)
    {
        input[i * 2] = 0.004f * tone(i, 40.0f);
        input[i * 2 + 1] = 0.001f * tone(i, 10.0f);
    }

    CHECK(beamformer.process_frame(input, output, true) == StereoBeamformerFrameMode::Balanced);
    for (std::size_t i = 0; i < samples; ++i)
        CHECK(std::abs(output[i] - 0.5f * (input[i * 2] + input[i * 2 + 1])) < 1.0e-7f);
}

HMI_TEST(stereo_beamformer_protects_quiet_speech_with_inter_microphone_delay)
{
    StereoSpatialBeamformer beamformer;
    Stereo input{};
    Mono expected{}, output{};
    for (std::size_t lag = 1; lag <= 3; ++lag)
    {
        for (std::size_t leading : {0u, 1u})
        {
            beamformer.reset();
            // A quarter-period delay makes the shared source nearly
            // uncorrelated at lag zero.
            const float cycles = 80.0f / static_cast<float>(lag);
            for (int frame = 0; frame < 8; ++frame)
            {
                for (std::size_t i = 0; i < samples; ++i)
                {
                    const std::size_t sample = frame * samples + i;
                    input[i * 2 + leading] = 0.002f * tone(sample + lag, cycles);
                    input[i * 2 + (1 - leading)] = 0.002f * tone(sample, cycles);
                    expected[i] = 0.5f * (input[i * 2] + input[i * 2 + 1]);
                }
                CHECK(beamformer.process_frame(input, output, true) == StereoBeamformerFrameMode::SpeechProtected);
                for (std::size_t i = 0; i < samples; ++i)
                    CHECK(std::abs(output[i] - expected[i]) < 1.0e-7f);
            }
        }
    }
}

HMI_TEST(stereo_beamformer_keeps_silence_balanced)
{
    StereoSpatialBeamformer beamformer;
    const Stereo silence{};
    const Mono expected{};
    Mono output{};
    for (int frame = 0; frame < 8; ++frame)
    {
        output.fill(1.0f);
        CHECK(beamformer.process_frame(silence, output, true) == StereoBeamformerFrameMode::Balanced);
        CHECK(output == expected);
    }
}

HMI_TEST(stereo_beamformer_learns_from_steady_real_noise_and_keeps_speech_intact)
{
    StereoSpatialBeamformer beamformer;
    Stereo noise{}, speech{};
    Mono output{};
    for (std::size_t i = 0; i < samples; ++i)
    {
        noise[i * 2] = 0.002f * tone(i, 7.0f);
        noise[i * 2 + 1] = 0.002f * tone(i, 19.0f);
        speech[i * 2] = speech[i * 2 + 1] = 0.001f * tone(i, 5.0f);
    }

    CHECK(beamformer.process_frame(noise, output, true) == StereoBeamformerFrameMode::Balanced);
    CHECK(beamformer.process_frame(noise, output, true) == StereoBeamformerFrameMode::Balanced);
    CHECK(beamformer.process_frame(noise, output, false) == StereoBeamformerFrameMode::Synthetic);
    CHECK(beamformer.process_frame(noise, output, true) == StereoBeamformerFrameMode::Balanced);
    CHECK(beamformer.process_frame(noise, output, true) == StereoBeamformerFrameMode::Balanced);
    CHECK(beamformer.process_frame(noise, output, true) == StereoBeamformerFrameMode::NoiseCandidate);

    CHECK(beamformer.process_frame(speech, output, true) == StereoBeamformerFrameMode::SpeechProtected);
    for (std::size_t i = 0; i < samples; ++i)
        CHECK(std::abs(output[i] - speech[i * 2]) < 1.0e-6f);
    CHECK(beamformer.process_frame(noise, output, true) == StereoBeamformerFrameMode::SpeechProtected);

    StereoSpatialBeamformer calibrated;
    for (int frame = 0; frame < 8; ++frame)
    {
        CHECK(calibrated.process_frame(noise, output, true, false, hmi::audio::StereoBeamformerProcessing::CalibrationOnly)
              == StereoBeamformerFrameMode::Balanced);
        for (std::size_t i = 0; i < samples; ++i)
            CHECK(std::abs(output[i] - 0.5f * (noise[i * 2] + noise[i * 2 + 1])) < 1.0e-6f);
    }
}

HMI_TEST(stereo_beamformer_measures_signed_direction_without_changing_audio)
{
    StereoSpatialBeamformer baseline, measured;
    Mono original{}, output{};
    for (const int lag : {-3, -2, 0, 2, 3})
    {
        const auto input = delayed_pair(static_cast<float>(lag));
        const auto mode = baseline.process_frame(input, original, true);
        CHECK(!baseline.direction_estimate());
        CHECK(measured.process_frame(input, output, true, true) == mode);
        CHECK(output == original);
        const auto direction = measured.direction_estimate();
        CHECK(direction.has_value());
        if (direction)
        {
            CHECK(std::abs(direction->lag_samples - static_cast<float>(lag)) < 0.05f);
            CHECK(direction->coherence > 0.99f);
        }
    }

    const auto input = delayed_pair(2);
    const std::array<MicrophoneCalibration, 2> calibrated{{{1.0f, 2.0f, false}, {1.0f, 0.0f, true}}};
    CHECK(measured.set_calibration(calibrated));
    CHECK(!measured.direction_estimate());
    auto inverted = input;
    for (std::size_t frame = 0; frame < samples; ++frame) inverted[frame * 2 + 1] = -inverted[frame * 2 + 1];
    CHECK(measured.process_frame(inverted, output, true, true) == StereoBeamformerFrameMode::SpeechProtected);
    const auto direction = measured.direction_estimate();
    CHECK(direction.has_value());
    if (direction) CHECK(std::abs(direction->lag_samples - 2.0f) < 0.05f);
}

HMI_TEST(stereo_beamformer_does_not_estimate_from_synthetic_or_ambiguous_audio)
{
    StereoSpatialBeamformer measured;
    auto input = delayed_pair(2);
    Mono output{};
    measured.process_frame(input, output, true, true);
    CHECK(measured.direction_estimate().has_value());
    CHECK(measured.process_frame(input, output, false, true) == StereoBeamformerFrameMode::Synthetic);
    CHECK(!measured.direction_estimate());
    measured.process_frame(input, output, true, false);
    CHECK(!measured.direction_estimate());

    for (std::size_t frame = 0; frame < samples; ++frame) input[frame * 2 + 1] = 0.0f;
    CHECK(measured.process_frame(input, output, true, true) == StereoBeamformerFrameMode::PairFallback);
    CHECK(!measured.direction_estimate());

    input.fill(0.0f);
    measured.process_frame(input, output, true, true);
    CHECK(!measured.direction_estimate());
    for (std::size_t frame = 0; frame < samples; ++frame)
        input[frame * 2] = input[frame * 2 + 1] = 0.1f * tone(frame, 80.0f);
    measured.process_frame(input, output, true, true);
    CHECK(!measured.direction_estimate());

    input = delayed_pair(4);
    measured.process_frame(input, output, true, true);
    CHECK(!measured.direction_estimate());
}

HMI_TEST(stereo_beamformer_validates_directional_mix_calibration)
{
    CHECK(valid_directional_mix_calibration({-3.0f, 3.0f, 0.40f}));
    CHECK(valid_directional_mix_calibration({0.5f, 0.0f, 0.60f}));
    CHECK(!valid_directional_mix_calibration({0.49f, 0.0f, 0.60f}));
    CHECK(!valid_directional_mix_calibration({3.01f, 0.0f, 0.60f}));
    CHECK(!valid_directional_mix_calibration({0.0f, -3.01f, 0.60f}));
    CHECK(!valid_directional_mix_calibration({2.0f, -2.0f, 0.61f}));
    CHECK(!valid_directional_mix_calibration({2.0f, -2.0f, 0.39f}));
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    const auto infinity = std::numeric_limits<float>::infinity();
    CHECK(!valid_directional_mix_calibration({nan, -2.0f, 0.60f}));
    CHECK(!valid_directional_mix_calibration({2.0f, -infinity, 0.60f}));
    CHECK(!valid_directional_mix_calibration({2.0f, -2.0f, nan}));
}

HMI_TEST(stereo_beamformer_remixes_after_three_target_frames)
{
    constexpr auto processing = StereoBeamformerProcessing::CalibrationOnly;
    StereoSpatialBeamformer baseline, steered;
    Mono original{}, output{};
    for (const int lag : {-2, 2})
    {
        const float weight = lag < 0 ? 0.40f : 0.60f;
        const auto input = delayed_pair(static_cast<float>(lag));
        const auto saved = input;
        CHECK(steered.set_directional_mix(DirectionalMixCalibration{static_cast<float>(lag), static_cast<float>(-lag), weight}));
        CHECK(!steered.set_directional_mix(DirectionalMixCalibration{0.0f, 0.0f, 0.0f}));
        baseline.process_frame(input, original, true, false, processing);
        for (int i = 0; i < 2; ++i)
        {
            CHECK(steered.process_frame(input, output, true, true, processing) == StereoBeamformerFrameMode::Balanced);
            CHECK(!steered.directional_mix_applied());
            CHECK(output == original);
        }

        CHECK(steered.process_frame(input, output, true, true, processing) == StereoBeamformerFrameMode::Balanced);
        CHECK(steered.directional_mix_applied());
        CHECK(output != original);
        CHECK(output.front() == original.front());
        CHECK(output.back() == original.back());
        for (std::size_t i = 16; i < samples - 16; ++i)
            CHECK(std::abs(output[i] - std::lerp(input[i * 2 + 1], input[i * 2], weight)) < 1.0e-7f);
        CHECK(input == saved);
    }
}

HMI_TEST(stereo_beamformer_directional_mix_falls_back_and_requalifies)
{
    constexpr auto processing = StereoBeamformerProcessing::CalibrationOnly;
    StereoSpatialBeamformer baseline, steered;
    CHECK(steered.set_directional_mix(DirectionalMixCalibration{2.0f, -2.0f, 0.60f}));
    const auto target = delayed_pair(2);
    Mono original{}, output{};
    const auto compare = [&](const Stereo &input, bool active, bool from_packet = true, bool measure_direction = true,
                             StereoBeamformerProcessing mode = StereoBeamformerProcessing::CalibrationOnly)
    {
        const auto expected_mode = baseline.process_frame(input, original, from_packet, measure_direction, mode);
        CHECK(steered.process_frame(input, output, from_packet, measure_direction, mode) == expected_mode);
        CHECK(steered.directional_mix_applied() == active);
        CHECK((output != original) == active);
    };
    const auto requalify = [&]
    {
        compare(target, false);
        compare(target, false);
        compare(target, true);
    };

    requalify();
    compare(delayed_pair(-2), false);
    requalify();
    compare(target, false, false);
    requalify();
    compare(target, false, true, false);
    requalify();
    compare(Stereo{}, false);
    requalify();

    auto clipped = target;
    clipped.front() = 1.0f;
    compare(clipped, false); // Direction is unavailable even with only one clipped sample.
    requalify();
    for (std::size_t i = 0; i < samples; ++i) clipped[i * 2] = 1.0f;
    compare(clipped, false); // Channel fallback still selects the unspoiled channel.
    requalify();
    compare(target, false, true, true, StereoBeamformerProcessing::Adaptive);
    requalify();

    CHECK(steered.process_frame({}, output, true, true, processing) == StereoBeamformerFrameMode::PairFallback);
    CHECK(!steered.directional_mix_applied());
    requalify();
    baseline.reset();
    steered.reset();
    CHECK(!steered.directional_mix_applied());
    requalify();
    CHECK(steered.set_directional_mix(std::nullopt));
    CHECK(!steered.directional_mix_applied());
    for (int i = 0; i < 3; ++i) compare(target, false);
}

HMI_TEST(stereo_beamformer_rejects_fractional_peaks_outside_directional_range)
{
    constexpr auto processing = StereoBeamformerProcessing::CalibrationOnly;
    Mono original{}, output{};
    for (const float side : {-1.0f, 1.0f})
    {
        StereoSpatialBeamformer baseline, steered;
        const float limit = side * 3.0f;
        CHECK(steered.set_directional_mix(DirectionalMixCalibration{limit, -limit, 0.60f}));
        const auto outside = delayed_pair(side * 3.4f);
        baseline.process_frame(outside, original, true, false, processing);
        for (int frame = 0; frame < 3; ++frame)
        {
            steered.process_frame(outside, output, true, true, processing);
            CHECK(!steered.direction_estimate());
            CHECK(!steered.directional_mix_applied());
            CHECK(output == original);
        }

        const auto inside = delayed_pair(side * 2.85f);
        baseline.process_frame(inside, original, true, false, processing);
        for (int frame = 0; frame < 3; ++frame)
        {
            steered.process_frame(inside, output, true, true, processing);
            CHECK(steered.direction_estimate().has_value());
            CHECK(steered.directional_mix_applied() == (frame == 2));
            CHECK((output != original) == (frame == 2));
        }
    }
}
