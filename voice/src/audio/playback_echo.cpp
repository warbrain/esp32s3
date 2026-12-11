#include "playback_echo.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace hmi::audio
{
namespace
{

constexpr std::size_t sample_rate = 16000;
constexpr std::size_t max_delay = sample_rate * 18 / 10;
constexpr std::size_t max_lead = sample_rate / 50;
constexpr std::size_t coarse_step = 8;
constexpr std::size_t max_filter_taps = 384;
constexpr std::size_t validation_block = 640;
constexpr double quiet_power = 0.0005 * 0.0005;

bool valid_pcm(std::span<const float> pcm)
{
    return std::all_of(pcm.begin(), pcm.end(), [](float sample) {
        return sample >= -1.0f && sample <= 1.0f;
    });
}

bool has_playback(std::span<const float> reference)
{
    constexpr std::size_t block_size = sample_rate / 50;
    for (std::size_t offset = 0; offset < reference.size(); offset += block_size)
    {
        double power = 0.0;
        const auto block = reference.subspan(offset, std::min(block_size, reference.size() - offset));
        for (const double sample : block) power += sample * sample;
        if (power > quiet_power * static_cast<double>(block.size())) return true;
    }
    return false;
}

std::vector<float> emphasized(std::span<const float> pcm)
{
    std::vector<float> signal(pcm.size());
    float previous = 0.0f;
    for (std::size_t i = 0; i < pcm.size(); ++i)
    {
        signal[i] = pcm[i] - 0.78f * previous;
        previous = pcm[i];
    }
    return signal;
}

std::vector<float> coarse_signal(std::span<const float> pcm)
{
    std::vector<float> signal(pcm.size() / coarse_step);
    for (std::size_t i = 0; i < signal.size(); ++i)
    {
        float mean = 0.0f;
        for (const float sample : pcm.subspan(i * coarse_step, coarse_step)) mean += sample;
        signal[i] = mean / static_cast<float>(coarse_step);
    }
    return emphasized(signal);
}

double correlation(std::span<const float> mic, std::span<const float> reference,
                   std::size_t stride, double mic_power)
{
    double ref_power = 0.0;
    double cross = 0.0;
    for (std::size_t i = 0; i < mic.size(); i += stride)
    {
        const double ref = reference[i];
        ref_power += ref * ref;
        cross += mic[i] * ref;
    }
    const double power = mic_power * ref_power;
    return power > 1e-20 ? std::abs(cross) / std::sqrt(power) : 0.0;
}

double sampled_power(std::span<const float> signal, std::size_t stride)
{
    double power = 0.0;
    for (std::size_t i = 0; i < signal.size(); i += stride)
    {
        const double sample = signal[i];
        power += sample * sample;
    }
    return power;
}

struct Alignment
{
    std::size_t offset;
    double score;
};

Alignment find_alignment(std::span<const float> mic, std::span<const float> reference,
                         std::span<const float> mic_emphasized,
                         std::span<const float> ref_emphasized,
                         std::size_t first, std::size_t last)
{
    const auto mic_coarse = coarse_signal(mic);
    const auto ref_coarse = coarse_signal(reference);
    const auto coarse_stride = 1 + mic_coarse.size() / 1300;
    const double coarse_power = sampled_power(mic_coarse, coarse_stride);
    std::vector<Alignment> candidates;
    for (std::size_t offset = first / coarse_step; offset <= last / coarse_step; ++offset)
    {
        const auto slice = std::span(ref_coarse).subspan(offset, mic_coarse.size());
        candidates.push_back({offset * coarse_step, correlation(mic_coarse, slice, coarse_stride, coarse_power)});
    }
    std::sort(candidates.begin(), candidates.end(), [](const Alignment &a, const Alignment &b) {
        return a.score > b.score;
    });

    std::vector<std::size_t> peaks;
    Alignment best{first, 0.0};
    constexpr std::size_t refine_radius = 2 * coarse_step;
    const auto stride = 1 + mic.size() / 4400;
    const double mic_power = sampled_power(mic_emphasized, stride);
    for (const auto &candidate : candidates)
    {
        if (std::any_of(peaks.begin(), peaks.end(), [&](std::size_t peak) {
                const auto distance = std::max(peak, candidate.offset) - std::min(peak, candidate.offset);
                return distance <= refine_radius;
            })) continue;

        peaks.push_back(candidate.offset);
        const auto start = std::max(first, std::max(candidate.offset, refine_radius) - refine_radius);
        const auto stop = candidate.offset + std::min(refine_radius, last - candidate.offset);
        for (std::size_t offset = start; offset <= stop; ++offset)
        {
            const double score = correlation(mic_emphasized, ref_emphasized.subspan(offset, mic.size()),
                                             stride, mic_power);
            if (score > best.score) best = {offset, score};
        }
        if (peaks.size() == 8) break;
    }
    return best;
}

double interpolated_pcm(std::span<const float> reference, double sample)
{
    const auto index = static_cast<std::size_t>(sample);
    return std::lerp(static_cast<double>(reference[index]),
                     static_cast<double>(reference[std::min(index + 1, reference.size() - 1)]),
                     sample - static_cast<double>(index));
}

struct ClockAlignment
{
    double offset;
    int ppm;
    double score;
};

ClockAlignment clock_alignment(std::span<const float> mic, std::span<const float> reference, Alignment delay)
{
    ClockAlignment best{static_cast<double>(delay.offset), 0, delay.score};
    if (mic.size() < sample_rate * 2) return best;

    const auto stride = 1 + mic.size() / 4400;
    const auto mic_power = sampled_power(mic, stride);
    // Measure skew about the middle so positive and negative clock rates have
    // the same bounded search for a constant delay.
    const auto center = static_cast<double>(mic.size() / 2);
    const auto last = static_cast<double>(reference.size() - 1);
    const auto score = [&](double offset, int ppm) {
        const double slope = ppm * 1e-6;
        const double start = offset - center * slope;
        const double increment = (1.0 + slope) * static_cast<double>(stride);
        const double end = start + (1.0 + slope) * static_cast<double>(mic.size() - 1);
        if (start < 0.0 || end > last) return 0.0;
        double ref_power = 0.0;
        double cross = 0.0;
        double sample = start;
        for (std::size_t i = 0; i < mic.size(); i += stride, sample += increment)
        {
            const double ref = interpolated_pcm(reference, std::min(sample, last));
            ref_power += ref * ref;
            cross += mic[i] * ref;
        }
        const double power = mic_power * ref_power;
        return power > 1e-20 ? std::abs(cross) / std::sqrt(power) : 0.0;
    };

    // A fractional delay alone can improve correlation. Require skew to
    // beat that stationary baseline before resampling the playback.
    double stationary_score = delay.score;
    for (double shift = -2.0; shift <= 2.0; shift += 0.25)
        stationary_score = std::max(stationary_score, score(static_cast<double>(delay.offset) + shift, 0));

    for (int ppm = -150; ppm <= 150; ppm += 25)
    {
        for (int shift = -16; shift <= 16; shift += 2)
        {
            const double offset = static_cast<double>(delay.offset) + shift;
            const double weight = score(offset, ppm);
            if (weight > best.score) best = {offset, ppm, weight};
        }
    }
    const auto coarse = best;
    for (int ppm = std::max(-150, coarse.ppm - 20); ppm <= std::min(150, coarse.ppm + 20); ppm += 5)
    {
        for (double shift = -2.0; shift <= 2.0; shift += 0.5)
        {
            const double offset = coarse.offset + shift;
            const double weight = score(offset, ppm);
            if (weight > best.score) best = {offset, ppm, weight};
        }
    }
    if (std::abs(best.ppm) < 10 || best.score < std::max(stationary_score + 0.020, stationary_score * 1.08))
        return {static_cast<double>(delay.offset), 0, delay.score};
    return best;
}

bool validation_sample(std::size_t i)
{
    return (i / validation_block) % 3 == 1;
}

bool fit_filter(std::span<const float> mic, std::span<const float> reference,
                std::size_t anchor, std::span<double> filter)
{
    const auto filter_taps = filter.size();
    std::vector<double> lower(filter_taps * filter_taps);
    std::array<double, max_filter_taps> cross{};
    std::array<double, max_filter_taps> history{};
    const auto stride = 1 + mic.size() / 6400;
    const auto first = anchor >= filter_taps - 1 ? 0 : filter_taps - 1 - anchor;
    for (std::size_t i = first; i < mic.size(); i += stride)
    {
        // Exclude held-out microphone blocks so random resemblance to the
        // reference cannot validate the same samples it was fitted against.
        if (validation_sample(i)) continue;
        const auto current = anchor + i;
        const double near = mic[i];
        const auto window = reference.subspan(current - (filter_taps - 1), filter_taps);
        std::reverse_copy(window.begin(), window.end(), history.begin());
        for (std::size_t row = 0; row < filter_taps; ++row)
        {
            const auto ref = history[row];
            cross[row] += near * ref;
            double *const gram_row = lower.data() + row * filter_taps;
            for (std::size_t col = 0; col <= row; ++col) gram_row[col] += ref * history[col];
        }
    }
    double reference_power = 0.0;
    for (std::size_t tap = 0; tap < filter_taps; ++tap) reference_power += lower[tap * filter_taps + tap];
    if (reference_power <= 1e-12) return false;

    // Solve the regularized least-squares equations by Cholesky factorization.
    // The diagonal term limits how much of the nearby speech can be fitted.
    const double ridge = 0.012 * reference_power / filter_taps;
    for (std::size_t row = 0; row < filter_taps; ++row)
    {
        for (std::size_t col = 0; col <= row; ++col)
        {
            double value = lower[row * filter_taps + col];
            for (std::size_t k = 0; k < col; ++k)
            {
                value -= lower[row * filter_taps + k] * lower[col * filter_taps + k];
            }
            if (row == col)
            {
                if (value + ridge <= 0.0) return false;
                lower[row * filter_taps + col] = std::sqrt(value + ridge);
            }
            else
            {
                lower[row * filter_taps + col] = value / lower[col * filter_taps + col];
            }
        }
    }

    for (std::size_t i = 0; i < filter_taps; ++i)
    {
        for (std::size_t j = 0; j < i; ++j) cross[i] -= lower[i * filter_taps + j] * cross[j];
        cross[i] /= lower[i * filter_taps + i];
    }
    for (std::size_t i = filter_taps; i-- > 0;)
    {
        double value = cross[i];
        for (std::size_t j = i + 1; j < filter_taps; ++j) value -= lower[j * filter_taps + i] * filter[j];
        filter[i] = value / lower[i * filter_taps + i];
        if (!std::isfinite(filter[i])) return false;
    }
    return true;
}

double predict(std::span<const double> filter, std::span<const float> reference, std::size_t index)
{
    double value = 0.0;
    const auto taps = std::min(filter.size(), index + 1);
    for (std::size_t i = 0; i < taps; ++i) value += filter[i] * reference[index - i];
    return value;
}

} // namespace

PlaybackEchoResult cancel_playback_echo(std::span<float> mic,
                                       std::span<const float> reference,
                                       std::size_t nominal_offset,
                                       PlaybackEchoStatistics *stats,
                                       std::optional<std::size_t> activity_lookback_samples,
                                       std::span<const float> stereo_side)
{
    if (stats) *stats = {};
    if (mic.empty() || reference.size() < mic.size() || nominal_offset > reference.size() - mic.size() ||
        !valid_pcm(mic) || !valid_pcm(reference) ||
        (!stereo_side.empty() && (stereo_side.size() != reference.size() || !valid_pcm(stereo_side))))
        return PlaybackEchoResult::Uncertain;

    const auto first = std::max(nominal_offset, max_delay) - max_delay;
    const auto max_offset = reference.size() - mic.size();
    const auto last = nominal_offset + std::min(max_lead, max_offset - nominal_offset);
    const auto activity_start = nominal_offset -
        std::min(nominal_offset - first, activity_lookback_samples.value_or(max_delay));
    const auto activity_length = last - activity_start + mic.size();
    const bool active = has_playback(reference.subspan(activity_start, activity_length));
    if (!active && !stereo_side.empty() && has_playback(stereo_side.subspan(activity_start, activity_length)))
        return PlaybackEchoResult::Uncertain;

    // Search stale-only history too. An independently validated match should be
    // cancelled even if it indicates a capture delay outside the expected range.
    if (!active && (first == activity_start ||
        !has_playback(reference.subspan(first, last - first + mic.size()))))
        return PlaybackEchoResult::QuietReference;
    const auto no_match = active ? PlaybackEchoResult::Uncertain : PlaybackEchoResult::QuietReference;
    if (mic.size() < sample_rate / 5) return no_match;

    const auto mic_emphasized = emphasized(mic);
    auto ref_emphasized = emphasized(reference);
    const auto alignment = find_alignment(mic, reference, mic_emphasized, ref_emphasized, first, last);
    const auto clock = clock_alignment(mic_emphasized, ref_emphasized, alignment);
    if (stats)
    {
        stats->delay_samples = alignment.offset <= nominal_offset
            ? static_cast<int>(nominal_offset - alignment.offset)
            : -static_cast<int>(alignment.offset - nominal_offset);
        stats->correlation = static_cast<float>(clock.score);
        stats->clock_skew_ppm = clock.ppm;
    }
    if (clock.score < 0.11) return no_match;

    std::vector<float> clock_aligned;
    if (clock.ppm != 0)
    {
        clock_aligned.resize(reference.size());
        const double center = static_cast<double>(alignment.offset + mic.size() / 2);
        const double delta = clock.offset - static_cast<double>(alignment.offset);
        const double skew = clock.ppm * 1e-6;
        const double last_sample = static_cast<double>(reference.size() - 1);
        for (std::size_t i = 0; i < reference.size(); ++i)
        {
            const double position = static_cast<double>(i) + delta + skew * (static_cast<double>(i) - center);
            clock_aligned[i] = static_cast<float>(interpolated_pcm(reference, std::clamp(position, 0.0, last_sample)));
        }
        reference = clock_aligned;
        ref_emphasized = emphasized(reference);
    }
    // Short clips have fewer independent training samples. A shorter filter
    // limits fitting unrelated speech while still removing the direct echo.
    std::array<double, max_filter_taps> coefficients{};
    const auto tap_count = std::clamp(mic.size() / 64, std::size_t{160}, max_filter_taps);
    auto filter = std::span(coefficients).first(tap_count);
    const auto lookahead = std::clamp(tap_count / 5, std::size_t{48}, std::size_t{72});
    const auto anchor = alignment.offset + std::min(lookahead, max_offset - alignment.offset);
    if (!fit_filter(mic_emphasized, ref_emphasized, anchor, filter)) return no_match;

    double mic_power = 0.0;
    double predicted_power = 0.0;
    double cross = 0.0;
    for (std::size_t offset = validation_block; offset < mic.size(); offset += 3 * validation_block)
    {
        const auto count = std::min(validation_block, mic.size() - offset);
        for (std::size_t i = offset; i < offset + count; ++i)
        {
            const double estimate = predict(filter, reference, anchor + i);
            const double sample = mic[i];
            mic_power += sample * sample;
            predicted_power += estimate * estimate;
            cross += sample * estimate;
        }
    }
    if (predicted_power <= 1e-12 || mic_power <= 1e-12) return no_match;

    const double gain = 0.98 * std::clamp(cross / predicted_power, 0.0, 1.0);
    const double reduction = gain * (2.0 * cross - gain * predicted_power) / mic_power;
    if (stats) stats->validation_reduction = static_cast<float>(reduction);
    if (gain < 0.40 || reduction < 0.02 || !std::isfinite(reduction)) return no_match;

    for (std::size_t i = 0; i < mic.size(); ++i)
    {
        const double residual = mic[i] - gain * predict(filter, reference, anchor + i);
        mic[i] = static_cast<float>(std::clamp(residual, -1.0, 1.0));
    }
    return PlaybackEchoResult::Cancelled;
}

} // namespace hmi::audio
