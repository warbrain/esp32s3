#pragma once

#include <span>
#include <string_view>

namespace hmi::app
{
// Values match the watch's voice status protocol.
enum class VoiceEmotion { Unknown = 0, Happy = 1, Calm = 2, Sad = 3, Tense = 4, Surprised = 5, Angry = 6 };

// Estimates an audible speaking style from UTF-8 text and mono 16 kHz PCM.
// Unknown means there was insufficient evidence to choose a style.
VoiceEmotion estimate_voice_emotion(std::string_view transcript, std::span<const float> pcm16k);
}
