#pragma once

#include <cstddef>
#include <optional>
#include <span>

namespace hmi::audio
{

enum class PlaybackEchoResult
{
    QuietReference,
    Cancelled,
    Uncertain,
};

struct PlaybackEchoStatistics
{
    int delay_samples = 0;
    float correlation = 0.0f;
    float validation_reduction = 0.0f;
    // Signed correction to the playback sample step. Zero keeps the original reference.
    int clock_skew_ppm = 0;
};

// Both streams are normalized 16 kHz mono PCM. nominal_offset is the index in
// reference at the estimated arrival of the first microphone sample. Include up
// to 1.8 s of preceding playback. A supplied activity lookback is an upper bound
// on capture-to-arrival delay plus the acoustic tail. It can exclude stale audio
// from the silence decision while preserving the alignment search window.
// stereo_side, when provided, is the playback half-difference on the same timeline.
// Only Cancelled changes microphone samples.
PlaybackEchoResult cancel_playback_echo(
    std::span<float> mic,
    std::span<const float> reference,
    std::size_t nominal_offset,
    PlaybackEchoStatistics *stats = nullptr,
    std::optional<std::size_t> activity_lookback_samples = std::nullopt,
    std::span<const float> stereo_side = {});

} // namespace hmi::audio
