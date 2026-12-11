#include "app/voice_emotion.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>

namespace hmi::app
{
namespace
{
using Emotion = VoiceEmotion;

struct Cue
{
    std::string_view text;
    Emotion emotion;
    int weight = 2;
};

constexpr Cue cues[] = {
    {"开心", Emotion::Happy}, {"高兴", Emotion::Happy}, {"兴奋", Emotion::Happy},
    {"太棒了", Emotion::Happy}, {"happy", Emotion::Happy}, {"delighted", Emotion::Happy},
    {"excited", Emotion::Happy}, {"thrilled", Emotion::Happy},
    {"很平静", Emotion::Calm}, {"很放松", Emotion::Calm}, {"feel calm", Emotion::Calm},
    {"feeling calm", Emotion::Calm}, {"feel relaxed", Emotion::Calm},
    {"难过", Emotion::Sad}, {"伤心", Emotion::Sad}, {"悲伤", Emotion::Sad},
    {"沮丧", Emotion::Sad}, {"sad", Emotion::Sad}, {"heartbroken", Emotion::Sad},
    {"disappointed", Emotion::Sad},
    {"紧张", Emotion::Tense}, {"焦虑", Emotion::Tense}, {"生气", Emotion::Angry},
    {"nervous", Emotion::Tense}, {"anxious", Emotion::Tense}, {"tense", Emotion::Tense},
    {"愤怒", Emotion::Angry}, {"angry", Emotion::Angry}, {"furious", Emotion::Angry},
    {"惊讶", Emotion::Surprised}, {"没想到", Emotion::Surprised},
    {"surprised", Emotion::Surprised}, {"astonished", Emotion::Surprised},
    {"哇", Emotion::Surprised, 1}, {"wow", Emotion::Surprised, 1},
};

constexpr std::size_t emotion_count = static_cast<std::size_t>(Emotion::Angry) + 1;

bool ascii_word(char ch) noexcept
{
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '\'';
}

bool english_negated(std::string_view prefix) noexcept
{
    constexpr std::string_view negators[] = {
        "not", "never", "no", "cannot", "can't", "isn't", "wasn't", "aren't", "weren't",
        "don't", "doesn't", "didn't", "won't", "wouldn't", "shouldn't", "ain't",
    };
    for (int words = 0; words < 4; ++words)
    {
        const auto last = prefix.find_last_not_of(" \t");
        if (last == std::string_view::npos) break;
        const auto end = last + 1;
        auto begin = end;
        while (begin > 0 && ascii_word(prefix[begin - 1])) --begin;
        if (begin == end) break;
        const auto word = prefix.substr(begin, end - begin);
        if (word == "but" || word == "however" || word == "yet") break;
        if (std::ranges::find(negators, word) != std::end(negators)) return true;
        prefix = prefix.substr(0, begin);
    }
    return false;
}

bool chinese_negated(std::string_view prefix) noexcept
{
    constexpr std::string_view modifiers[] = {
        "怎么", "那么", "这么", "一点也", "特别", "非常", "真的", "觉得", "感到",
        "有点", "太", "很", "会", "再", "是", " ",
    };
    for (int step = 0; step < 4; ++step)
    {
        const auto modifier = std::ranges::find_if(modifiers,
            [prefix](std::string_view text) { return prefix.ends_with(text); });
        if (modifier == std::end(modifiers)) break;
        prefix.remove_suffix(modifier->size());
    }
    constexpr std::string_view negators[] = {"不", "没", "没有", "并非", "谈不上", "别", "不要", "不必", "不用", "未"};
    return std::ranges::any_of(negators, [prefix](std::string_view text) { return prefix.ends_with(text); });
}

std::array<int, emotion_count> transcript_scores(std::string_view transcript)
{
    std::string text(transcript.substr(0, 4096));
    constexpr std::string_view smart_apostrophe = "’";
    for (auto pos = text.find(smart_apostrophe); pos != std::string::npos; pos = text.find(smart_apostrophe, pos + 1))
        text.replace(pos, smart_apostrophe.size(), 1, '\'');
    for (char &ch : text)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    const std::string_view view(text);
    std::array<int, emotion_count> scores{};
    for (const auto &cue : cues)
    {
        const bool english = ascii_word(cue.text.front());
        for (auto pos = view.find(cue.text); pos != std::string_view::npos; pos = view.find(cue.text, pos + cue.text.size()))
        {
            const auto end = pos + cue.text.size();
            const auto prefix = view.substr(0, pos);
            if (english)
            {
                if ((pos > 0 && ascii_word(view[pos - 1])) ||
                    (end < view.size() && ascii_word(view[end])) || english_negated(prefix)) continue;
            }
            else if (chinese_negated(prefix)) continue;
            scores[static_cast<std::size_t>(cue.emotion)] += cue.weight;
            break;
        }
    }
    return scores;
}

constexpr std::size_t sample_rate = 16000;
constexpr std::size_t decimation = 4;
constexpr std::size_t pitch_samples = sample_rate / decimation * 40 / 1000;
constexpr std::size_t pitch_step = sample_rate / 10;
constexpr std::size_t maximum_windows = 40;
constexpr std::size_t first_lag = 10;
constexpr std::size_t last_lag = 53;

struct PitchWindow
{
    float hz;
    float rms;
};

std::optional<PitchWindow> pitch_window(std::span<const float> pcm) noexcept
{
    std::array<float, pitch_samples> samples{};
    float average = 0.0f;
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        const auto offset = i * decimation;
        const float sample = (pcm[offset] + pcm[offset + 1] + pcm[offset + 2] + pcm[offset + 3]) / 4.0f;
        if (!std::isfinite(sample) || std::abs(sample) > 1.0f) return std::nullopt;
        samples[i] = sample;
        average += sample;
    }
    average /= static_cast<float>(samples.size());
    float square = 0.0f;
    for (float &sample : samples)
    {
        sample -= average;
        square += sample * sample;
    }
    const float rms = std::sqrt(square / static_cast<float>(samples.size()));
    if (rms < 0.001f) return std::nullopt;

    std::array<float, last_lag + 2> correlations{};
    float strongest = 0.0f;
    for (std::size_t lag = first_lag - 1; lag <= last_lag + 1; ++lag)
    {
        float product = 0.0f, left_square = 0.0f, right_square = 0.0f;
        for (std::size_t i = 0; i + lag < samples.size(); ++i)
        {
            const float left = samples[i];
            const float right = samples[i + lag];
            product += left * right;
            left_square += left * left;
            right_square += right * right;
        }
        const float denominator = std::sqrt(left_square * right_square);
        if (denominator > 0) correlations[lag] = product / denominator;
        if (lag >= first_lag && lag <= last_lag &&
            correlations[lag] > strongest) strongest = correlations[lag];
    }
    // Prefer the first strong peak over a higher multiple of the pitch period.
    const float threshold = std::max(0.68f, strongest * 0.90f);
    for (std::size_t lag = first_lag; lag <= last_lag; ++lag)
    {
        if (correlations[lag] >= threshold && correlations[lag] > correlations[lag - 1] &&
            correlations[lag] >= correlations[lag + 1])
            return PitchWindow{static_cast<float>(sample_rate / decimation) / static_cast<float>(lag), rms};
    }
    return std::nullopt;
}

float quantile(std::span<const float> samples, float fraction) noexcept
{
    std::array<float, maximum_windows> sorted{};
    std::ranges::copy(samples, sorted.begin());
    std::span ordered(sorted.data(), samples.size());
    std::ranges::sort(ordered);
    return ordered[static_cast<std::size_t>(fraction * static_cast<float>(samples.size() - 1))];
}

struct Prosody
{
    bool animated;
    bool even;
    bool rising;
    bool falling;
    bool sustained;
};

std::optional<Prosody> estimate_prosody(std::span<const float> pcm) noexcept
{
    constexpr auto maximum_samples = maximum_windows * pitch_step;
    if (pcm.size() > maximum_samples) pcm = pcm.last(maximum_samples);
    std::array<float, maximum_windows> pitch{}, energy{};
    std::size_t count = 0;
    for (std::size_t start = 0; start + pitch_samples * decimation <= pcm.size(); start += pitch_step)
    {
        if (const auto window = pitch_window(pcm.subspan(start, pitch_samples * decimation)))
        {
            pitch[count] = window->hz;
            energy[count++] = window->rms;
        }
    }
    if (count < 4) return std::nullopt;

    const std::span pitch_values(pitch.data(), count);
    const std::span energy_values(energy.data(), count);
    const float pitch_span = quantile(pitch_values, 0.8f) / quantile(pitch_values, 0.2f);
    const float energy_span = quantile(energy_values, 0.8f) / quantile(energy_values, 0.2f);
    const auto third = count / 3;
    const float pitch_end = quantile(pitch_values.last(third), 0.5f) / quantile(pitch_values.first(third), 0.5f);
    const float energy_end = quantile(energy_values.last(third), 0.5f) / quantile(energy_values.first(third), 0.5f);
    return Prosody{
        pitch_span > 1.30f && energy_span > 1.45f,
        pitch_span < 1.16f && energy_span < 1.55f,
        pitch_end > 1.25f && energy_end > 1.22f,
        pitch_end < 0.87f && energy_end < 0.95f,
        pcm.size() >= sample_rate && count >= 7,
    };
}
}

VoiceEmotion estimate_voice_emotion(std::string_view transcript, std::span<const float> pcm16k)
{
    const auto prosody = estimate_prosody(pcm16k);
    if (!prosody) return Emotion::Unknown;

    auto scores = transcript_scores(transcript);
    auto &anger = scores[static_cast<std::size_t>(Emotion::Angry)];
    if (!prosody->animated) anger = 0;

    // Acoustic trends can drive a face before text is available. Reserve the
    // angry face for an explicit text cue with an emphatic delivery.
    const std::array supports{
        false, prosody->animated && !prosody->falling, prosody->even, prosody->falling,
        prosody->animated, prosody->rising, prosody->animated,
    };
    for (std::size_t i = 1; i < scores.size(); ++i)
        if (scores[i] > 0 && supports[i]) ++scores[i];

    const auto best = std::ranges::max_element(scores);
    if (*best >= 2)
        return std::ranges::count(scores, *best) == 1 ? static_cast<Emotion>(best - scores.begin()) : Emotion::Unknown;

    if (!prosody->sustained) return Emotion::Unknown;
    if (prosody->rising) return Emotion::Surprised;
    if (prosody->animated && !prosody->falling) return Emotion::Happy;
    if (prosody->falling) return Emotion::Sad;
    return prosody->even ? Emotion::Calm : Emotion::Unknown;
}
}
