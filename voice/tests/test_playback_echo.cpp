#include "audio/playback_echo.hpp"
#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace
{

using hmi::audio::cancel_playback_echo;
using hmi::audio::PlaybackEchoResult;
using hmi::audio::PlaybackEchoStatistics;

std::vector<float> make_signal(std::size_t length, std::uint32_t seed)
{
    std::vector<float> signal(length);
    float previous = 0.0f;
    for (float &sample : signal)
    {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        const auto noise = static_cast<int>(seed & 0xffffu) - 32768;
        sample = 0.55f * previous + 0.18f * (static_cast<float>(noise) / 32768.0f);
        previous = sample;
    }
    return signal;
}

} // namespace

HMI_TEST(playback_echo_removes_delayed_playback_while_preserving_near_speech)
{
    constexpr std::size_t length = 12000;
    constexpr std::size_t nominal = 20000;
    constexpr int delay = 7115;
    const auto reference = make_signal(length + nominal, 374u);
    const auto near = make_signal(length, 918u);
    auto mic = near;
    double echo_power = 0.0;
    for (std::size_t i = 0; i < mic.size(); ++i)
    {
        const auto index = i + nominal - delay;
        const float echo = 0.73f * reference[index] + 0.2f * reference[index - 11] -
                           0.13f * reference[index - 35];
        mic[i] += echo;
        echo_power += static_cast<double>(echo) * echo;
    }

    PlaybackEchoStatistics stats;
    CHECK(cancel_playback_echo(mic, reference, nominal, &stats) == PlaybackEchoResult::Cancelled);
    CHECK(std::abs(stats.delay_samples - delay) <= 2);
    CHECK(stats.validation_reduction > 0.2f);
    double residual_power = 0.0;
    for (std::size_t i = 0; i < mic.size(); ++i)
    {
        const double residual = static_cast<double>(mic[i]) - near[i];
        residual_power += residual * residual;
    }
    CHECK(residual_power < 0.20 * echo_power);
}

HMI_TEST(playback_echo_leaves_mic_unchanged_when_reference_is_unrelated_or_quiet)
{
    constexpr std::size_t length = 40000;
    constexpr std::size_t nominal = 14000;
    const auto original = make_signal(length, 692u);
    auto mic = original;
    const auto unrelated = make_signal(length + nominal, 17u);
    CHECK(cancel_playback_echo(mic, unrelated, nominal) == PlaybackEchoResult::Uncertain);
    CHECK(mic == original);

    const std::vector<float> quiet(length + nominal, 0.0f);
    CHECK(cancel_playback_echo(mic, quiet, nominal) == PlaybackEchoResult::QuietReference);
    CHECK(mic == original);
}

HMI_TEST(playback_echo_ignores_stale_reference_when_the_capture_delay_is_bounded)
{
    constexpr std::size_t length = 32000;
    constexpr std::size_t context = 28800;
    constexpr std::size_t lookback = 12000;
    auto reference = make_signal(length + context, 749u);
    std::fill(reference.begin() + 14400, reference.end(), 0.0f);
    const auto original = make_signal(length, 336u);
    auto mic = original;

    CHECK(cancel_playback_echo(mic, reference, context) == PlaybackEchoResult::Uncertain);
    CHECK(cancel_playback_echo(mic, reference, context, nullptr, 16000) == PlaybackEchoResult::Uncertain);
    CHECK(cancel_playback_echo(mic, reference, context, nullptr, lookback) == PlaybackEchoResult::QuietReference);
    CHECK(mic == original);
}

HMI_TEST(playback_echo_ignores_a_stale_match_rejected_by_independent_validation)
{
    constexpr std::size_t count = 8000;
    constexpr std::size_t context = 28800;
    constexpr std::size_t lookback = 5000;
    constexpr std::size_t stale_offset = 15000;
    auto reference = make_signal(context + count, 3u);
    std::fill(reference.begin() + stale_offset + count, reference.end(), 0.0f);
    auto mic = make_signal(count, 31u);
    for (std::size_t i = 0; i < mic.size(); ++i)
    {
        // Preserve a strong match except on the held-out 40 ms blocks.
        const float polarity = (i / 640) % 3 == 1 ? -1.0f : 1.0f;
        mic[i] = 0.1f * mic[i] + polarity * reference[stale_offset + i];
    }
    const auto original = mic;
    PlaybackEchoStatistics stats;
    CHECK(cancel_playback_echo(mic, reference, context, &stats, lookback) == PlaybackEchoResult::QuietReference);
    CHECK(stats.correlation > 0.11f && stats.validation_reduction < 0.02f);
    CHECK(mic == original);
}

HMI_TEST(playback_echo_still_cancels_a_validated_lag_beyond_the_silence_bound)
{
    constexpr std::size_t length = 32000;
    constexpr std::size_t context = 28800;
    constexpr std::size_t lookback = 12000;
    constexpr std::size_t lag = 21400;
    auto reference = make_signal(length + context, 749u);
    std::fill(reference.begin() + 14400, reference.end(), 0.0f);
    const auto near = make_signal(length, 339u);
    auto mic = near;
    for (std::size_t i = 0; i < mic.size(); ++i)
        mic[i] = 0.25f * near[i] + reference[context - lag + i];
    PlaybackEchoStatistics stats;
    CHECK(cancel_playback_echo(mic, reference, context, &stats, lookback) == PlaybackEchoResult::Cancelled);
    CHECK(std::abs(stats.delay_samples - static_cast<int>(lag)) <= 2);
    CHECK(stats.validation_reduction > 0.50f);
}

HMI_TEST(playback_echo_never_calls_a_collapsed_stereo_reference_quiet)
{
    constexpr std::size_t length = 32000;
    constexpr std::size_t context = 28800;
    constexpr std::size_t lookback = 12000;
    const auto original = make_signal(length, 694u);
    auto mic = original;
    const std::vector<float> mono(length + context, 0.0f);
    auto side = make_signal(length + context, 713u);

    CHECK(cancel_playback_echo(mic, mono, context, nullptr, lookback, side) == PlaybackEchoResult::Uncertain);
    std::fill(side.begin() + 14400, side.end(), 0.0f);
    CHECK(cancel_playback_echo(mic, mono, context, nullptr, std::nullopt, side) == PlaybackEchoResult::Uncertain);
    CHECK(cancel_playback_echo(mic, mono, context, nullptr, lookback, side) == PlaybackEchoResult::QuietReference);
    CHECK(mic == original);
}

HMI_TEST(playback_echo_aligns_playback_and_microphone_clocks)
{
    constexpr std::size_t length = 56000;
    constexpr std::size_t nominal = 20000;
    constexpr double offset = nominal - 7115;
    constexpr int skew_ppm = 100;
    const auto reference = make_signal(length + nominal, 582u);
    auto near = make_signal(length, 708u);
    auto mic = near;
    double echo_power = 0.0;
    for (std::size_t i = 0; i < mic.size(); ++i)
    {
        const double position = offset + static_cast<double>(i) * (1.0 + skew_ppm / 1e6);
        const auto index = static_cast<std::size_t>(position);
        const float fraction = static_cast<float>(position - static_cast<double>(index));
        const float echo = 0.8f * std::lerp(reference[index], reference[index + 1], fraction);
        near[i] *= 0.5f;
        mic[i] = near[i] + echo;
        echo_power += static_cast<double>(echo) * echo;
    }

    PlaybackEchoStatistics stats;
    CHECK(cancel_playback_echo(mic, reference, nominal, &stats) == PlaybackEchoResult::Cancelled);
    CHECK(std::abs(stats.clock_skew_ppm - skew_ppm) <= 15);
    double residual_power = 0.0;
    for (std::size_t i = 0; i < mic.size(); ++i)
    {
        const double residual = static_cast<double>(mic[i]) - near[i];
        residual_power += residual * residual;
    }
    CHECK(residual_power < 0.20 * echo_power);
}
