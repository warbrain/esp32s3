#include "check.hpp"

#include "app/voice_emotion.hpp"

#include <cmath>
#include <numbers>
#include <vector>

using hmi::app::estimate_voice_emotion;
using hmi::app::VoiceEmotion;

namespace
{
std::vector<float> voiced_contour(float start_hz, float end_hz, float start_level, float end_level,
                                  bool return_to_start = false)
{
    constexpr int sample_rate = 16000;
    std::vector<float> samples(sample_rate * 2);
    double phase = 0.0;
    for (std::size_t i = 0; i < samples.size(); ++i)
    {
        const float elapsed = static_cast<float>(i) / static_cast<float>(samples.size() - 1);
        const float position = return_to_start ? 1.0f - std::abs(2.0f * elapsed - 1.0f) : elapsed;
        const float frequency = std::lerp(start_hz, end_hz, position);
        phase += 2.0 * std::numbers::pi * frequency / sample_rate;
        samples[i] = std::lerp(start_level, end_level, position) * static_cast<float>(std::sin(phase));
    }
    return samples;
}
}

HMI_TEST(voice_emotion_can_respond_before_transcript)
{
    CHECK(estimate_voice_emotion("", voiced_contour(140.0f, 140.0f, 0.12f, 0.12f)) == VoiceEmotion::Calm);
    CHECK(estimate_voice_emotion("", voiced_contour(125.0f, 260.0f, 0.06f, 0.26f)) == VoiceEmotion::Surprised);
    CHECK(estimate_voice_emotion("", voiced_contour(240.0f, 120.0f, 0.25f, 0.07f)) == VoiceEmotion::Sad);
    CHECK(estimate_voice_emotion("", voiced_contour(125.0f, 270.0f, 0.06f, 0.30f, true)) == VoiceEmotion::Happy);
    CHECK(estimate_voice_emotion("", std::vector<float>(32000)) == VoiceEmotion::Unknown);
}

HMI_TEST(voice_emotion_requires_expressive_speech_and_words_for_anger)
{
    const auto emphatic = voiced_contour(125.0f, 260.0f, 0.06f, 0.26f);
    CHECK(estimate_voice_emotion("我真的很生气", emphatic) == VoiceEmotion::Angry);
    CHECK(estimate_voice_emotion("I am angry", emphatic) == VoiceEmotion::Angry);
    CHECK(estimate_voice_emotion("我真的不生气", emphatic) == VoiceEmotion::Surprised);
    CHECK(estimate_voice_emotion("I am not angry", emphatic) == VoiceEmotion::Surprised);
    CHECK(estimate_voice_emotion("I am angry",
        voiced_contour(140.0f, 140.0f, 0.12f, 0.12f)) == VoiceEmotion::Calm);
}
