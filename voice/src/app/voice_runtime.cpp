#include "app/voice_runtime.hpp"
#include "app/captured_audio_sample.hpp"
#include "app/dictation_text.hpp"
#include "app/voice_emotion.hpp"

#include "action/actions.hpp"
#include "action/ui_input.hpp"
#include "capture/playback_reference.hpp"
#include "engine/native_client.hpp"
#include "engine/asr_session.hpp"
#include "engine/audio_duration.hpp"
#include "engine/audio_preprocessor.hpp"
#include "engine/speaker_embedding.hpp"
#include "engine/speaker_profile.hpp"
#include "engine/target_speaker_separator.hpp"
#include "engine/tts_session.hpp"
#include "engine/sdk_threads.hpp"
#include "base/logger.hpp"
#include "base/performance.hpp"
#include "base/project_paths.hpp"
#include "app/voice_archive.hpp"
#include "app/voice_history.hpp"
#include "audio/playback_diagnostics.hpp"
#include "audio/playback_echo.hpp"
#include "net/esp32_audio.hpp"
#include "voice_quic_live.h"

#include <windows.h>
#include <objbase.h>

#include <atomic>
#include <algorithm>
#include <array>
#include <cmath>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef HMI_AUDIOCPP_SDK_OPENMP_ENABLED
#define HMI_AUDIOCPP_SDK_OPENMP_ENABLED 0
#endif

namespace hmi::app
{
    namespace
    {
        const char *board_transport(const VoiceOptions::AudioSourceOptions &source) noexcept
        {
            return source.use_quic ? "wifi_quic" : "ble_relay";
        }

        constexpr unsigned kAudioSampleLimit = 6;
        constexpr std::size_t kAudioSampleInputRate = 16000;
        constexpr std::size_t kAudioSampleUplinkRate = 48000;

        std::int64_t milliseconds()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        std::string first_codepoint(const std::string &text)
        {
            if (text.empty())
                return "empty";
            const auto lead = static_cast<unsigned char>(text.front());
            const std::size_t bytes = lead < 0x80 ? 1 : (lead & 0xe0) == 0xc0 ? 2
                                                    : (lead & 0xf0) == 0xe0   ? 3
                                                    : (lead & 0xf8) == 0xf0   ? 4
                                                                              : 0;
            if (bytes == 0 || text.size() < bytes)
                return "invalid_utf8";
            wchar_t units[2]{};
            const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                                  static_cast<int>(bytes), units, 2);
            if (count <= 0)
                return "invalid_utf8";
            const unsigned int value = count == 2 ? 0x10000u +
                                                        ((static_cast<unsigned int>(units[0]) - 0xd800u) << 10) +
                                                        (static_cast<unsigned int>(units[1]) - 0xdc00u)
                                                  : static_cast<unsigned int>(units[0]);
            char label[16]{};
            std::snprintf(label, sizeof(label), "U+%04X", value);
            return label;
        }

        std::string environment(const char *name, std::string fallback)
        {
            char *value = nullptr;
            std::size_t size = 0;
            _dupenv_s(&value, &size, name);
            if (value && *value)
                fallback = value;
            std::free(value);
            return fallback;
        }

        std::filesystem::path executable_directory()
        {
            wchar_t path[32768]{};
            const DWORD count = GetModuleFileNameW(nullptr, path, 32768);
            return std::filesystem::path(std::wstring(path, count)).parent_path();
        }

        std::string path_utf8(const std::filesystem::path &path)
        {
            const auto text = path.u8string();
            return std::string(reinterpret_cast<const char *>(text.data()), text.size());
        }

        struct AudioRing
        {
            std::vector<float> storage;
            std::size_t read = 0;
            std::size_t write = 0;
            std::size_t queued = 0;
            std::size_t high_water = 0;

            void configure(std::size_t capacity)
            {
                storage.assign(capacity, 0.0f);
                clear();
            }

            void clear(bool reset_high_water = true)
            {
                read = write = queued = 0;
                if (reset_high_water)
                    high_water = 0;
            }

            void wipe() noexcept
            {
                if (!storage.empty())
                    SecureZeroMemory(storage.data(), storage.size() * sizeof(float));
                clear();
            }

            bool push(const float *samples, std::size_t frames)
            {
                if ((!samples && frames != 0) || frames > storage.size() - queued)
                    return false;
                if (frames == 0)
                    return true;
                const auto first = std::min(frames, storage.size() - write);
                std::copy_n(samples, first, storage.data() + write);
                std::copy_n(samples + first, frames - first, storage.data());
                write = (write + frames) % storage.size();
                queued += frames;
                high_water = std::max(high_water, queued);
                return true;
            }

            std::size_t pop(float *samples, std::size_t frames)
            {
                const auto count = std::min(frames, queued);
                if (count == 0)
                    return 0;
                const auto first = std::min(count, storage.size() - read);
                std::copy_n(storage.data() + read, first, samples);
                std::copy_n(storage.data(), count - first, samples + first);
                read = (read + count) % storage.size();
                queued -= count;
                return count;
            }

            std::size_t next_chunk(std::size_t preferred, bool ended) const
            {
                return queued >= preferred ? preferred : ended ? queued
                                                               : 0;
            }
        };

        class CaptureWaveform
        {
        public:
            void push(std::span<const float> samples) noexcept
            {
                for (float value : samples)
                {
                    value = std::isfinite(value) ? std::clamp(value, -1.0f, 1.0f) : 0.0f;
                    pending_.minimum = std::min(pending_.minimum, value);
                    pending_.maximum = std::max(pending_.maximum, value);
                    if (++pending_samples_ < 80)
                        continue; // 5 ms at the 16 kHz client sample rate.

                    bins_[next_] = pending_;
                    next_ = (next_ + 1) % bins_.size();
                    count_ = std::min(count_ + 1, bins_.size());
                    pending_ = {1.0f, -1.0f};
                    pending_samples_ = 0;
                }
            }

            void snapshot(CaptureHudState &state) const noexcept
            {
                state.waveform_count = count_;
                const auto oldest = (next_ + bins_.size() - count_) % bins_.size();
                for (std::size_t i = 0; i < count_; ++i)
                    state.waveform[i] = bins_[(oldest + i) % bins_.size()];
            }

        private:
            std::array<CaptureWaveSample, capture_waveform_bins> bins_{};
            CaptureWaveSample pending_{1.0f, -1.0f};
            std::size_t pending_samples_ = 0;
            std::size_t next_ = 0;
            std::size_t count_ = 0;
        };

        struct Recording
        {
            enum class Discard
            {
                None,
                Overrun,
                Inference,
                BoardLink,
                BoardTimeout,
                BoardFirstAudioTimeout,
                EchoReference,
                EchoPlayback,
                EchoSpeaker
            } discard = Discard::None;
            std::int64_t started_at_ms = 0;
            std::int64_t last_audio_at_ms = 0;
            std::optional<std::int64_t> first_pcm_at_ms;
            std::int64_t first_audio_qpc = 0;
            std::int64_t board_grant_qpc = 0;
            std::int64_t last_board_grant_ms = 0;
            unsigned board_grant_attempts = 0;
            std::int64_t released_at = 0;
            action::Target target;
            HWND window = nullptr;
            std::size_t frames = 0;
            float peak = 0.0f;
            double total_sum_squares = 0.0;
            std::size_t total_samples = 0;
            bool started = false;
            bool ended = false;
            bool limit_reached = false;
            std::uint64_t request_id = 0;
            bool save_audio_sample = false;
            std::optional<std::uint32_t> board_vad_id;
            std::optional<std::uint64_t> assistant_session;
            bool echo_cancelled = false;
            action::Target live_target;
            CaptureWaveform waveform;
            bool hud_speech_confirmed = false;
            bool preview_started = false;
            DictationPreview dictation_preview;

            bool awaiting_release() const noexcept { return limit_reached && released_at == 0; }

            CaptureHudState hud_state(CaptureHudPhase phase) const
            {
                CaptureHudState state;
                state.phase = phase;
                state.request_id = request_id;
                state.foreground = live_target.native_window;
                state.focus = live_target.native_focus;
                state.pid = live_target.pid;
                return state;
            }

            bool bind_release(std::int64_t when, action::Target released_target)
            {
                if (when <= 0 || released_at != 0)
                    return false;
                released_at = when;
                target = std::move(released_target);
                window = reinterpret_cast<HWND>(target.native_window);
                return true;
            }
        };

        struct PreviewPublication
        {
            std::size_t text_bytes = 0;
            bool nonempty = false;
            bool published = false;
            std::int64_t first_nonempty_ms = -1;
            std::int64_t nonempty_gap_ms = -1;
            std::optional<DictationRevision> dictation_revision;
            struct DecodeTiming
            {
                std::int64_t capture_started_ms;
                std::int64_t started_ms;
                std::size_t queued_samples;
                std::int64_t finished_ms = 0;
                std::int64_t released_ms = 0;
            };
            std::optional<DecodeTiming> decode;
        };

        class PreviewPublicationTiming
        {
        public:
            PreviewPublication observe(const engine::Transcript &event, bool published,
                                       std::int64_t started_at_ms, std::int64_t published_at_ms) noexcept
            {
                PreviewPublication result;
                result.text_bytes = event.text.size();
                result.nonempty = !event.text.empty();
                result.published = published && !event.final;
                if (started_at_ms <= 0 || published_at_ms < started_at_ms)
                    return result;
                if (result.published && result.nonempty)
                {
                    if (first_nonempty_at_ms_ == 0)
                        first_nonempty_at_ms_ = published_at_ms;
                    if (last_nonempty_at_ms_ > 0)
                        result.nonempty_gap_ms = std::max<std::int64_t>(0, published_at_ms - last_nonempty_at_ms_);
                    last_nonempty_at_ms_ = published_at_ms;
                }
                if (first_nonempty_at_ms_ > 0)
                    result.first_nonempty_ms = std::max<std::int64_t>(0, first_nonempty_at_ms_ - started_at_ms);
                return result;
            }

            void reset() noexcept { first_nonempty_at_ms_ = last_nonempty_at_ms_ = 0; }

        private:
            std::int64_t first_nonempty_at_ms_ = 0;
            std::int64_t last_nonempty_at_ms_ = 0;
        };

        VoiceEvent recording_terminal_event(const Recording &recording, std::string reason, std::string detail,
                                            bool cancelled = false, bool skipped = false)
        {
            VoiceEvent event;
            event.request_id = recording.request_id;
            event.at_ms = recording.released_at;
            event.confidence = -1.0f;
            event.rule = "语音转写";
            event.detail = std::move(detail);
            event.stop_reason = std::move(reason);
            event.ok = cancelled || skipped;
            event.cancelled = cancelled;
            event.skipped = skipped;
            event.latency_ms = recording.released_at > 0 ? static_cast<double>(std::max<std::int64_t>(0, milliseconds() - recording.released_at)) : -1.0;
            return event;
        }

        std::string recording_discard_reason(Recording::Discard discard)
        {
            if (discard == Recording::Discard::EchoReference)
                return "echo_reference_unreliable";
            if (discard == Recording::Discard::EchoPlayback)
                return "echo_playback_dominant";
            if (discard == Recording::Discard::EchoSpeaker)
                return "echo_speaker_unconfirmed";
            if (discard == Recording::Discard::Overrun)
                return "audio_overrun";
            if (discard == Recording::Discard::BoardLink)
                return "board_disconnected";
            if (discard == Recording::Discard::BoardTimeout)
                return "board_capture_timeout";
            if (discard == Recording::Discard::BoardFirstAudioTimeout)
                return "board_first_audio_timeout";
            return "asr_failed";
        }

        std::string_view board_discard_detail(Recording::Discard discard)
        {
            if (discard == Recording::Discard::EchoReference)
                return "这段录音的播放回声未能可靠消除，已跳过写入。";
            if (discard == Recording::Discard::EchoPlayback)
                return "这段录音主要来自本机播放，已跳过写入。";
            if (discard == Recording::Discard::EchoSpeaker)
                return "未确认是本人讲话，已跳过写入。";
            if (discard == Recording::Discard::BoardLink)
                return "板端连接已断开，本次录音已取消。";
            if (discard == Recording::Discard::BoardTimeout)
                return "板端录音超时，本次录音已取消。";
            if (discard == Recording::Discard::BoardFirstAudioTimeout)
                return "未收到手表的首个音频帧，本次录音已取消。";
            return {};
        }

        /* Final-pass level normalization. Quiet or distant speech reaches the
         * recognizer far below its comfortable range; the retained clip is scaled
         * once for the final pass only. The streaming preview is never modified. */
        constexpr float kAsrNormalizeTargetRms = 0.0501f;  /* -26 dBFS */
        constexpr float kAsrNormalizeTriggerRms = 0.0200f; /* -34 dBFS */
        constexpr float kAsrNormalizeGateRms = 0.0010f;    /* -60 dBFS */
        constexpr float kAsrNormalizeMaxGain = 4.0f;       /* +12 dB */
        constexpr float kPcmGainPeakLimit = 0.99f;
        constexpr std::size_t kEnrollmentClips = 3;
        constexpr std::size_t kEnrollmentMinimum = engine::kSpeakerSampleRate * 5 / 2;
        constexpr std::size_t kEnrollmentMaximum = engine::kSpeakerSampleRate * 6;
        constexpr float kEnrollmentConsistency = 0.65f;
        constexpr float kEchoPlaybackOnlyReduction = 0.90f;
        constexpr float kEchoSpeakerThreshold = 0.62f;
        constexpr float kEchoNearSpeechThreshold = 0.42f;
        constexpr float kEchoNearSpeechMaxReduction = 0.20f;
        constexpr float kEchoPlaybackSpeakerThreshold = 0.70f;
        constexpr std::size_t kEchoSpeakerMinimum = engine::kSpeakerSampleRate * 3 / 2;

        std::array<std::span<const float>, 2> echo_speaker_windows(std::span<const float> speech) noexcept
        {
            if (speech.size() < kEchoSpeakerMinimum)
                return {};
            if (speech.size() <= 2 * kEchoSpeakerMinimum)
                return {speech, {}};
            // Separate long utterances into disjoint sections so an accepted prefix cannot release its tail.
            const auto midpoint = speech.size() / 2;
            return {speech.first(midpoint), speech.subspan(midpoint)};
        }

        std::vector<float> pack_verified_echo_audio(std::span<const float> audio, std::span<const std::uint8_t> verified)
        {
            std::vector<float> packed;
            auto cursor = verified.begin();
            while (cursor != verified.end())
            {
                const auto first = std::find(cursor, verified.end(), 1);
                if (first == verified.end())
                    break;
                const auto last = std::find(first, verified.end(), 0);
                if (!packed.empty())
                    packed.insert(packed.end(), std::min(static_cast<std::size_t>(first - cursor), std::size_t{3200}), 0.0f);
                packed.insert(packed.end(), audio.begin() + (first - verified.begin()), audio.begin() + (last - verified.begin()));
                cursor = last;
            }
            return packed;
        }

        std::optional<std::size_t> echo_activity_lookback(std::int64_t arrival_qpc, std::int64_t grant_qpc,
                                                          std::optional<std::uint32_t> first_frame_age_ms) noexcept
        {
            if (grant_qpc <= 0 || arrival_qpc < grant_qpc)
                return std::nullopt;
            // Older firmware can retain up to 1.2 s of automatic capture before it receives our grant.
            // The margin covers audio read buffering, clock granularity and acoustic decay.
            constexpr std::int64_t margin_ms = 180;
            constexpr std::int64_t ticks_per_ms = 10000;
            constexpr std::int64_t ticks_per_sample = 625;
            const auto delay_ticks = arrival_qpc - grant_qpc +
                                     (first_frame_age_ms.value_or(1200) + margin_ms) * ticks_per_ms;
            return static_cast<std::size_t>((delay_ticks + ticks_per_sample - 1) / ticks_per_sample);
        }

        std::span<const float> speaker_trimmed_pcm(std::span<const float> pcm)
        {
            constexpr std::size_t frame = engine::kSpeakerSampleRate / 50;
            std::array<double, 30 * 50> energy{};
            const auto blocks = std::min(pcm.size() / frame, energy.size());
            for (std::size_t index = 0; index < blocks; ++index)
            {
                for (const float sample : pcm.subspan(index * frame, frame))
                    energy[index] += static_cast<double>(sample) * sample;
                energy[index] /= frame;
            }
            const auto end = energy.begin() + blocks;
            if (energy.begin() == end)
                return {};
            const double floor = std::max(0.0003 * 0.0003, *std::max_element(energy.begin(), end) * 0.0025);
            const auto voiced = [floor](double value)
            { return value >= floor; };
            const auto first = std::find_if(energy.begin(), end, voiced);
            if (first == end)
                return {};
            const auto after_last = std::find_if(std::make_reverse_iterator(end),
                                                 std::make_reverse_iterator(first), voiced)
                                        .base();
            const auto start = first == energy.begin() ? first : first - 1;
            return pcm.subspan(static_cast<std::size_t>(start - energy.begin()) * frame,
                               static_cast<std::size_t>(after_last - start) * frame);
        }

        float speaker_similarity(std::span<const float> a, std::span<const float> b) noexcept
        {
            if (a.empty() || a.size() != b.size())
                return -1.0f;
            double similarity = 0.0;
            for (std::size_t index = 0; index < a.size(); ++index)
                similarity += static_cast<double>(a[index]) * b[index];
            return std::clamp(static_cast<float>(similarity), -1.0f, 1.0f);
        }

        std::optional<std::size_t> select_target_track(const std::array<float, 2> &scores,
                                                       float minimum, float margin) noexcept
        {
            if (!std::isfinite(scores[0]) || !std::isfinite(scores[1]) ||
                !std::isfinite(minimum) || minimum < -1.0f || minimum > 1.0f ||
                !std::isfinite(margin) || margin <= 0.0f || margin > 2.0f)
                return std::nullopt;
            const std::size_t best = scores[0] >= scores[1] ? 0 : 1;
            if (scores[best] < minimum || scores[best] - scores[1 - best] < margin)
                return std::nullopt;
            return best;
        }

        struct TargetSpeakerState
        {
            engine::Client &client;
            std::string backend;
            int threads;
            engine::TargetSpeakerSeparator separator;
            engine::SpeakerEmbedding extractor;

            TargetSpeakerState(engine::Client &native, const std::string &requested_backend, int requested_threads)
                : client(native), backend(requested_backend), threads(requested_threads) {}
        };

        bool verified_speaker_clip(const Recording &recording, const net::Esp32Audio::CaptureStatistics &link) noexcept
        {
            return recording.discard == Recording::Discard::None && recording.board_vad_id.has_value() &&
                   link.indexed && link.have_final_status && link.frames_received != 0 &&
                   link.frames_missing == 0 && link.decode_errors == 0 && link.dma_overflows == 0;
        }

        bool echo_capture_timing_intact(const net::Esp32Audio::CaptureStatistics &link) noexcept
        {
            // Concealed Opus frames still occupy their original time on the reference timeline.
            constexpr std::size_t maximum_concealed_frames = 6;
            return link.indexed && link.have_final_status && link.frames_received != 0 &&
                   link.decode_errors == 0 && link.dma_overflows == 0 &&
                   link.frames_missing == link.frames_concealed && link.frames_missing <= maximum_concealed_frames;
        }

        Recording::Discard echo_reference_discard(audio::PlaybackEchoResult result, bool timing_intact,
                                                  const audio::PlaybackEchoStatistics &echo) noexcept
        {
            using Result = audio::PlaybackEchoResult;
            if (result == Result::QuietReference)
                return Recording::Discard::None;
            if (result == Result::Uncertain || !timing_intact)
                return Recording::Discard::EchoReference;
            if (echo.validation_reduction >= kEchoPlaybackOnlyReduction)
                return Recording::Discard::EchoPlayback;
            return Recording::Discard::None;
        }

        float echo_speaker_threshold(const audio::PlaybackEchoStatistics &echo) noexcept
        {
            // A validated reference that explains little of the microphone signal gives separate evidence of near speech.
            return echo.validation_reduction <= kEchoNearSpeechMaxReduction ? kEchoNearSpeechThreshold : kEchoSpeakerThreshold;
        }

        bool echo_speaker_matches(const audio::PlaybackEchoStatistics &echo, float owner_score,
                                  std::optional<float> playback_score) noexcept
        {
            if (playback_score && *playback_score >= kEchoPlaybackSpeakerThreshold)
                return false;
            if (owner_score >= kEchoSpeakerThreshold)
                return true;
            return playback_score && owner_score >= echo_speaker_threshold(echo);
        }

        bool open_speaker_extractor(engine::SpeakerEmbedding &extractor, std::string &error)
        {
            const auto assets = base::project_root(executable_directory()) / L"models/speaker";
            if (extractor.open(assets / L"sherpa-onnx-c-api.dll", assets / L"campplus-zh-16k.onnx", &error))
                return true;
            error = "声纹模型无法启动。请检查 models/speaker 下的模型和运行库。" + error;
            return false;
        }

        bool load_matching_speaker_profile(const std::filesystem::path &path, const engine::SpeakerEmbedding &extractor,
                                           engine::SpeakerProfile &profile, std::string &error)
        {
            const auto loaded = engine::load_speaker_profile(path, profile, &error);
            if (loaded == engine::SpeakerProfileStatus::Error)
            {
                error = "无法读取声纹档案。" + error;
                return false;
            }
            if (loaded == engine::SpeakerProfileStatus::Loaded && profile.model_id == extractor.model_id() &&
                profile.embedding.size() == engine::kSpeakerEmbeddingDimensions)
                return true;
            error = "暂无匹配此模型的声纹档案。请先运行 --enroll-speaker 登记。";
            return false;
        }

        float limit_pcm_gain(float gain, float peak) noexcept
        {
            if (!std::isfinite(peak) || peak <= 0.0f)
                return 1.0f;
            return std::min(gain, std::max(1.0f, kPcmGainPeakLimit / peak));
        }

        float asr_normalization_gain(std::span<const float> audio, float minimum_gain = 1.0f)
        {
            if (audio.empty())
                return 1.0f;
            double sum = 0.0;
            float peak = 0.0f;
            for (const float sample : audio)
            {
                if (!std::isfinite(sample))
                    return 1.0f;
                sum += static_cast<double>(sample) * sample;
                peak = std::max(peak, std::abs(sample));
            }
            const double rms = std::sqrt(sum / static_cast<double>(audio.size()));
            float gain = std::min(minimum_gain, kAsrNormalizeMaxGain);
            if (rms >= kAsrNormalizeGateRms && rms < kAsrNormalizeTriggerRms)
                gain = std::max(gain, std::min(kAsrNormalizeMaxGain, static_cast<float>(kAsrNormalizeTargetRms / rms)));
            return limit_pcm_gain(gain, peak);
        }

        bool asr_normalization_enabled()
        {
            char *value = nullptr;
            std::size_t size = 0;
            bool enabled = true;
            if (_dupenv_s(&value, &size, "HMI_ASR_NORMALIZE") == 0 && value != nullptr)
                enabled = !(value[0] == '0');
            std::free(value);
            return enabled;
        }

        enum class AudioFeed
        {
            Accepted,
            LimitReached,
            Failed
        };

        AudioFeed append_recording_audio(Recording &recording, AudioRing &ring,
                                         const float *samples, std::size_t frames, std::size_t maximum_frames)
        {
            if (recording.discard != Recording::Discard::None)
                return AudioFeed::Failed;
            const auto remaining = maximum_frames > recording.frames ? maximum_frames - recording.frames : 0;
            const auto accepted = std::min(frames, remaining);
            if (!ring.push(samples, accepted))
            {
                recording.discard = Recording::Discard::Overrun;
                return AudioFeed::Failed;
            }
            recording.frames += accepted;
            for (std::size_t index = 0; index < accepted; ++index)
            {
                recording.peak = std::max(recording.peak, std::abs(samples[index]));
                const double sample = static_cast<double>(samples[index]);
                recording.total_sum_squares += sample * sample;
                ++recording.total_samples;
            }
            if (recording.frames >= maximum_frames)
            {
                recording.limit_reached = true;
                return AudioFeed::LimitReached;
            }
            return AudioFeed::Accepted;
        }

        // Protected by the runtime queue lock. Device ownership stays on the capture
        // controller; these transitions never perform device or inference operations.
        enum class CaptureEvent { HoldBegin, HoldEnd, Toggle };

        struct CaptureGate
        {
            enum class Phase
            {
                Idle,
                Opening,
                Recording,
                Processing
            } phase = Phase::Idle;
            enum class Request
            {
                None,
                Start,
                Stop,
                Rejected
            };
            bool available = false;
            bool toggled = false;
            bool held = false;
            bool requested = false;
            bool stop_requested = false;

            Request update(CaptureEvent event)
            {
                const bool previous_toggle = toggled;
                if (event == CaptureEvent::Toggle)
                    toggled = !toggled;
                if (event == CaptureEvent::HoldBegin)
                    held = true;
                if (event == CaptureEvent::HoldEnd)
                    held = false;
                const bool wanted = toggled || held;
                if (wanted == requested)
                    return Request::None;
                requested = wanted;
                if (!wanted)
                {
                    if (phase != Phase::Opening && phase != Phase::Recording)
                        return Request::None;
                    stop_requested = true;
                    return Request::Stop;
                }
                if (!available || phase != Phase::Idle)
                {
                    if (event == CaptureEvent::Toggle)
                    {
                        toggled = previous_toggle;
                        requested = toggled || held;
                    }
                    return Request::Rejected;
                }
                phase = Phase::Opening;
                stop_requested = false;
                return Request::Start;
            }

            void finish(bool processing = false)
            {
                phase = processing ? Phase::Processing : Phase::Idle;
                stop_requested = false;
            }
        };

        bool recording_allows_preview(const Recording &recording, const CaptureGate &gate, bool accepting) noexcept
        {
            // Release disables new inference before the capture controller finishes closing.
            return !recording.ended && accepting && !gate.stop_requested;
        }

        bool defer_board_preview(const Recording &recording, std::size_t queued_samples) noexcept
        {
            constexpr std::size_t backlog_samples = 16000 / 5; // 200 ms at the ASR sample rate.
            return recording.preview_started && queued_samples >= backlog_samples;
        }

        CaptureHudPhase capture_hud_phase(const Recording &recording, const CaptureGate &gate,
                                          bool accepting, bool echo_cancel, std::int64_t now) noexcept
        {
            if (!recording.started || !recording.hud_speech_confirmed || recording.frames == 0 || !recording.live_target.native_window ||
                recording.discard != Recording::Discard::None)
                return CaptureHudPhase::Hidden;
            if (gate.phase == CaptureGate::Phase::Processing ||
                (gate.phase == CaptureGate::Phase::Recording && !recording_allows_preview(recording, gate, accepting)))
                return CaptureHudPhase::Finalizing;
            if (gate.phase != CaptureGate::Phase::Recording || now - recording.last_audio_at_ms > 300)
                return CaptureHudPhase::Hidden;
            if (echo_cancel)
                return CaptureHudPhase::CapturingForFinal;
            if (!recording.dictation_preview.latest().empty())
                return CaptureHudPhase::Streaming;
            return recording.preview_started ? CaptureHudPhase::Recognizing : CaptureHudPhase::Listening;
        }

        template <class ResolveTarget>
        bool bind_recording_release(Recording &recording, const CaptureGate &gate, CaptureGate::Request request,
                                    std::int64_t when, ResolveTarget &&resolve_target)
        {
            if (when <= 0 || recording.released_at != 0)
                return false;
            if (request != CaptureGate::Request::Stop &&
                !(recording.started && recording.awaiting_release() && !gate.requested))
                return false;
            return recording.bind_release(when, resolve_target());
        }

        template <class ResolveTarget>
        void release_board_capture_at_limit(Recording &recording, CaptureGate &gate, std::int64_t when,
                                            ResolveTarget &&resolve_target)
        {
            if (!recording.awaiting_release() || recording.discard != Recording::Discard::None)
                return;
            // Bind the editor at the duration limit, before the board drains its tail.
            gate.held = gate.toggled = gate.requested = false;
            bind_recording_release(recording, gate, CaptureGate::Request::None, when, resolve_target);
        }

        bool release_pending(const Recording &recording, const CaptureGate &gate, bool stopping) noexcept
        {
            return !stopping && gate.available && recording.discard == Recording::Discard::None &&
                   recording.awaiting_release();
        }

        bool board_capture_ready(const CaptureGate &gate, bool output_pending) noexcept
        {
            return gate.available && gate.phase == CaptureGate::Phase::Idle && !gate.requested && !output_pending;
        }

        bool board_barge_ready(const CaptureGate &gate, bool playback, bool pending,
                               bool executing, bool speaking) noexcept
        {
            return playback && (!executing || speaking) && board_capture_ready(gate, pending);
        }

        enum class BoardVadStart
        {
            New,
            Pending,
            ReplayGrant,
            ReplayRejection
        };

        BoardVadStart board_vad_start(std::uint32_t id, std::optional<std::uint32_t> last,
                                      const CaptureGate &gate, const Recording &recording) noexcept
        {
            if (last != id)
                return BoardVadStart::New;
            if (recording.board_vad_id != id || !gate.available || gate.stop_requested ||
                recording.ended || recording.discard != Recording::Discard::None)
                return BoardVadStart::ReplayRejection;
            if (gate.phase == CaptureGate::Phase::Opening)
                return BoardVadStart::Pending;
            if (gate.phase == CaptureGate::Phase::Recording)
                return BoardVadStart::ReplayGrant;
            return BoardVadStart::ReplayRejection;
        }

        bool wifi_grant_retry_due(const CaptureGate &gate, const Recording &recording, std::int64_t now) noexcept
        {
            constexpr std::int64_t spacing_ms = 100;
            constexpr std::int64_t retry_window_ms = 600;
            constexpr unsigned max_total_attempts = 4;
            return recording.board_vad_id && recording.started && recording.frames == 0 &&
                   recording.board_grant_attempts > 0 && recording.board_grant_attempts < max_total_attempts &&
                   now - recording.started_at_ms < retry_window_ms && now - recording.last_board_grant_ms >= spacing_ms &&
                   board_vad_start(*recording.board_vad_id, recording.board_vad_id, gate, recording) == BoardVadStart::ReplayGrant;
        }

        std::optional<std::uint32_t> parse_board_vad_id(std::string_view command, std::string_view prefix)
        {
            if (!command.starts_with(prefix))
                return std::nullopt;
            command.remove_prefix(prefix.size());
            std::uint32_t id;
            const char *const end = command.data() + command.size();
            const auto result = std::from_chars(command.data(), end, id);
            if (result.ec != std::errc{} || result.ptr != end)
                return std::nullopt;
            return id;
        }

        enum class CaptureIntent
        {
            Dictation,
            Assistant,
            BargeIn,
            AssistantBargeIn,
            OnlineAssistant,
            OnlineAssistantBargeIn
        };

        bool uses_online_assistant(CaptureIntent intent) noexcept
        {
            return intent == CaptureIntent::OnlineAssistant || intent == CaptureIntent::OnlineAssistantBargeIn;
        }

        bool uses_assistant(CaptureIntent intent) noexcept
        {
            return intent == CaptureIntent::Assistant || intent == CaptureIntent::AssistantBargeIn ||
                   uses_online_assistant(intent);
        }

        bool interrupts_playback(CaptureIntent intent) noexcept
        {
            return intent == CaptureIntent::BargeIn || intent == CaptureIntent::AssistantBargeIn ||
                   intent == CaptureIntent::OnlineAssistantBargeIn;
        }

        struct BoardCaptureStart
        {
            std::uint32_t id;
            CaptureIntent intent;
        };

        std::optional<BoardCaptureStart> parse_board_capture_start(std::string_view command)
        {
            constexpr std::pair<std::string_view, CaptureIntent> starts[] = {
                {"vad_start:", CaptureIntent::Dictation},
                {"assistant_start:", CaptureIntent::Assistant},
                {"barge_start:", CaptureIntent::BargeIn},
                {"assistant_barge_start:", CaptureIntent::AssistantBargeIn},
                {"online_assistant_start:", CaptureIntent::OnlineAssistant},
                {"online_assistant_barge_start:", CaptureIntent::OnlineAssistantBargeIn},
            };
            for (const auto &[prefix, intent] : starts)
                if (const auto id = parse_board_vad_id(command, prefix))
                    return BoardCaptureStart{*id, intent};
            return std::nullopt;
        }

        struct AssistantSelection
        {
            std::uint32_t id;
            std::uint32_t index;
        };

        std::optional<AssistantSelection> parse_assistant_choice(std::string_view value)
        {
            const auto separator = value.find(':');
            if (separator == std::string_view::npos)
                return std::nullopt;
            const auto id = parse_board_vad_id(value.substr(0, separator), "");
            const auto index = parse_board_vad_id(value.substr(separator + 1), "");
            if (!id || *id == 0 || !index || *index >= 4)
                return std::nullopt;
            return AssistantSelection{*id, *index};
        }

        std::optional<AssistantSelection> parse_assistant_selection(std::string_view command)
        {
            constexpr std::string_view prefix = "assistant_choice:";
            return command.starts_with(prefix) ? parse_assistant_choice(command.substr(prefix.size())) : std::nullopt;
        }

        struct AssistantControl
        {
            std::uint32_t ticket;
            std::optional<AssistantSelection> choice;
        };

        std::optional<AssistantControl> parse_assistant_control(std::string_view command)
        {
            constexpr std::string_view reset = "assistant_reset2:";
            constexpr std::string_view select = "assistant_choice2:";
            constexpr std::uint32_t max_ticket = UINT32_MAX >> 2;
            if (command.starts_with(reset))
            {
                const auto id = parse_board_vad_id(command, reset);
                if (id && *id != 0 && *id <= max_ticket)
                    return AssistantControl{*id, std::nullopt};
            }
            else if (command.starts_with(select))
            {
                const auto separator = command.find(':', select.size());
                if (separator == std::string_view::npos)
                    return std::nullopt;
                const auto id = parse_board_vad_id(command.substr(0, separator), select);
                const auto choice = parse_assistant_choice(command.substr(separator + 1));
                if (id && *id != 0 && *id <= max_ticket && choice)
                    return AssistantControl{*id, choice};
            }
            return std::nullopt;
        }

        template <class Session>
        bool finish_recording(Session &asr, const Recording &recording, engine::Transcript &out, std::string *error)
        {
            if (!recording.ended || recording.frames == 0 || recording.discard != Recording::Discard::None)
            {
                if (error)
                    *error = "Recording is not complete or audio was discarded";
                return false;
            }
            return asr.finish(out, error);
        }

        template <class Session>
        bool prepare_recognition(Session &asr, std::string *error)
        {
            // Exercise the SDK before opening a real device. Warmup output is discarded
            // here and can never reach the transcript or action queues.
            const std::vector<float> silence(16000, 0.0f);
            std::vector<engine::Transcript> events;
            engine::Transcript ignored;
            if (!asr.begin(error))
                return false;
            try
            {
                const bool ready = asr.push(silence.data(), silence.size(), events, error, false) && asr.finish(ignored, error);
                asr.reset();
                return ready;
            }
            catch (...)
            {
                asr.reset();
                throw;
            }
        }

        template <class Session, class Cancelled>
        bool replay_recording_audio(Session &asr, std::span<const float> audio, std::size_t chunk,
                                    std::uint64_t request_id, std::string *error, Cancelled cancelled)
        {
            if (audio.empty() || audio.size() > static_cast<std::size_t>(engine::kMaximumAudioSeconds) * 16000 || chunk == 0)
            {
                if (error)
                    *error = "invalid full-recording replay buffer";
                return false;
            }
            asr.reset();
            if (cancelled() || !asr.begin(error, request_id))
                return false;
            for (std::size_t offset = 0; offset < audio.size(); offset += chunk)
            {
                if (cancelled())
                    return false;
                std::vector<engine::Transcript> ignored;
                if (!asr.push(audio.data() + offset, std::min(chunk, audio.size() - offset), ignored, error, false))
                    return false;
            }
            return true;
        }

        struct QuicArchivePolicy
        {
            bool recover_tail;
            bool incomplete_without_archive;
        };

        QuicArchivePolicy quic_archive_policy(const net::Esp32Audio::CaptureStatistics &link,
                                              std::size_t retained_limit) noexcept
        {
            constexpr std::size_t samples_per_frame = 320;
            // The board can flush past the host cap. Request that tail only
            // when the complete board capture fits the archive protocol.
            const bool recover_tail = link.have_final_status && link.frames_offered > retained_limit / samples_per_frame &&
                link.frames_offered <= VOICE_QUIC_ARCHIVE_MAX_FRAMES;
            return {recover_tail, recover_tail || !link.have_final_status || link.frames_unrecovered != 0 ||
                link.frames_plc_concealed != 0 || link.decode_errors != 0};
        }

        // Split at the quietest 20 ms interval near the model limit. Windows
        // partition the source timeline, so the final merge never repeats audio.
        std::size_t archive_window_boundary(std::span<const float> audio, std::size_t maximum)
        {
            constexpr std::size_t frame = 320;
            if (audio.size() <= maximum || maximum < frame) return std::min(audio.size(), maximum);
            const auto end = maximum - maximum % frame;
            const auto search = std::min<std::size_t>(16000, end / 4) / frame * frame;
            auto boundary = end;
            double minimum = std::numeric_limits<double>::infinity();
            for (auto cut = end; cut > end - search; cut -= frame)
            {
                double energy = 0.0;
                for (const auto sample : audio.subspan(cut - frame, frame)) energy += sample * sample;
                if (energy < minimum)
                {
                    minimum = energy;
                    boundary = cut;
                }
            }
            return boundary;
        }

        void apply_preview(VoiceSnapshot &view, const engine::Transcript &event)
        {
            if (event.final)
                return;
            view.last_transcript = event.text;
            view.last_confidence = event.confidence;
            view.transcript_final = false;
            ++view.partial_revision;
        }

        struct Pending
        {
            engine::Transcript transcript;
            std::int64_t released_at = 0;
            action::Target target;
            HWND window = nullptr;
            std::uint64_t speech_generation = 0;
            double asr_ms = -1.0;
            std::uint64_t request_id = 0;
            std::optional<std::uint64_t> assistant_session;
        };

        struct AssistantTurn
        {
            std::uint64_t session;
            std::string text;
        };

        struct AssistantChoices
        {
            std::uint32_t id;
            std::uint64_t session;
            std::vector<std::string> labels;
        };

        struct AssistantEarlySpeech
        {
            std::size_t prefix_bytes;
            bool finished = false; // Speech executor only.
            double tts_ms = -1.0;
            engine::TtsStatistics statistics;
        };

        struct ActionJob
        {
            VoiceEvent event;
            std::vector<action::Action> actions;
            action::Target target;
            HWND window = nullptr;
            std::uint64_t speech_generation = 0;
            bool fallback_dictation = false;
            bool automatic_readback = false;
            std::int64_t queued_at_ms = 0;
            engine::TtsStatistics speech_statistics;
            std::optional<AssistantTurn> assistant;
            std::shared_ptr<AssistantEarlySpeech> assistant_early_speech;
            bool assistant_speech_draft = false;
        };

        action::InputDelivery merge_input_delivery(action::InputDelivery previous, action::InputDelivery next) noexcept
        {
            using Delivery = action::InputDelivery;
            if (previous == Delivery::Mismatch || next == Delivery::Mismatch)
                return Delivery::Mismatch;
            if (previous == Delivery::Unknown || next == Delivery::Unknown)
                return Delivery::Unknown;
            if ((previous == Delivery::NotSent) != (next == Delivery::NotSent))
                return Delivery::Unknown;
            if (previous == Delivery::NotSent)
                return Delivery::NotSent;
            if (previous == Delivery::DeliveredUnverified || next == Delivery::DeliveredUnverified)
                return Delivery::DeliveredUnverified;
            return Delivery::Verified;
        }

        void accumulate_input_result(action::InsertResult &total, const action::InsertResult &input, std::size_t prior_attempts)
        {
            const bool input_ok = input.ok && input.delivery != action::InputDelivery::Mismatch;
            if (prior_attempts == 0)
            {
                total = input;
                total.ok = input_ok;
                return;
            }
            const auto merged = merge_input_delivery(total.delivery, input.delivery);
            if (merged != total.delivery)
            {
                if (merged == input.delivery)
                {
                    total.verification_reason = input.verification_reason;
                    total.detail = input.detail;
                    total.path = input.path;
                }
                else
                    total.verification_reason = "multiple text actions have different delivery outcomes";
            }
            const auto accumulate = [](double &sum, double value)
            {
                if (std::isfinite(value) && value >= 0.0)
                    sum = std::max(0.0, sum) + value;
            };
            accumulate(total.total_ms, input.total_ms);
            accumulate(total.uia_ms, input.uia_ms);
            accumulate(total.uia_worker_ms, input.uia_worker_ms);
            accumulate(total.send_input_ms, input.send_input_ms);
            accumulate(total.clipboard_ms, input.clipboard_ms);
            // Time to deliver is measured from one insert call, so it is not additive.
            total.delivery_ms = -1.0;
            const auto unknown = [](double value)
            { return !std::isfinite(value) || value < 0.0; };
            const bool before_unknown = (total.verification_attempted && unknown(total.verification_before_ms)) ||
                                        (input.verification_attempted && unknown(input.verification_before_ms));
            const bool after_unknown = (total.verification_attempted && unknown(total.verification_after_ms)) ||
                                       (input.verification_attempted && unknown(input.verification_after_ms));
            accumulate(total.verification_before_ms, input.verification_before_ms);
            accumulate(total.verification_after_ms, input.verification_after_ms);
            if (before_unknown)
                total.verification_before_ms = -1.0;
            if (after_unknown)
                total.verification_after_ms = -1.0;
            total.ok = total.ok && input_ok;
            total.delivery = merged;
            total.uia_attempted = total.uia_attempted || input.uia_attempted;
            total.uia_timed_out = total.uia_timed_out || input.uia_timed_out;
            total.send_input_attempted = total.send_input_attempted || input.send_input_attempted;
            total.clipboard_attempted = total.clipboard_attempted || input.clipboard_attempted;
            total.send_input_calls += input.send_input_calls;
            total.verification_attempted = total.verification_attempted || input.verification_attempted;
            total.modifiers |= input.modifiers;
            total.modifiers_observed = total.modifiers_observed && input.modifiers_observed;
            if (total.control_class != input.control_class)
                total.control_class.clear();
            if (total.focus_reason != input.focus_reason)
                total.focus_reason.clear();
            if (total.automation_control_type != input.automation_control_type)
                total.automation_control_type = -1;
            if (total.control_unicode != input.control_unicode)
                total.control_unicode = -1;
            if (total.font_name != input.font_name)
                total.font_name.clear();
        }

        util::json::Value input_result_fields(const action::InsertResult &input, std::size_t attempts)
        {
            using util::json::Value;
            const auto text = [](const std::string &value)
            { return value.empty() ? Value{} : Value(value); };
            return Value(Value::Object{
                {"attempts", Value(static_cast<double>(attempts))},
                {"delivery", Value(std::string(action::input_delivery_name(input.delivery)))},
                {"total_ms", detail::history_number(input.total_ms)},
                {"delivery_ms", detail::history_number(input.delivery_ms)},
                {"uia_ms", detail::history_number(input.uia_ms)},
                {"uia_worker_ms", detail::history_number(input.uia_worker_ms)},
                {"send_input_ms", detail::history_number(input.send_input_ms)},
                {"clipboard_ms", detail::history_number(input.clipboard_ms)},
                {"uia_attempted", Value(input.uia_attempted)},
                {"uia_timed_out", Value(input.uia_timed_out)},
                {"send_input_attempted", Value(input.send_input_attempted)},
                {"clipboard_attempted", Value(input.clipboard_attempted)},
                {"send_input_calls", Value(static_cast<double>(input.send_input_calls))},
                {"verification_attempted", Value(input.verification_attempted)},
                {"verification_before_ms", detail::history_number(input.verification_before_ms)},
                {"verification_after_ms", detail::history_number(input.verification_after_ms)},
                {"verification_reason", text(input.verification_reason)},
                {"focus_reason", text(input.focus_reason)},
                {"automation_control_type", detail::history_number(input.automation_control_type)},
                {"control_class", text(input.control_class)},
                {"control_unicode", input.control_unicode == 0 || input.control_unicode == 1 ? Value(input.control_unicode != 0) : Value{}},
                {"modifiers", input.modifiers_observed ? Value(static_cast<double>(input.modifiers)) : Value{}},
                {"font_name", text(input.font_name)},
                {"font_evidence", input.font_name.empty() ? Value{} : Value("provider_report_only")}});
        }

        void remove_pending_speech(std::deque<ActionJob> &jobs, std::vector<VoiceEvent> *removed = nullptr)
        {
            for (auto &job : jobs)
            {
                std::erase_if(job.actions, [](const action::Action &item)
                              { return item.kind == "speak"; });
                if (job.actions.empty() && removed && !job.assistant_speech_draft)
                    removed->push_back(std::move(job.event));
            }
            std::erase_if(jobs, [](const ActionJob &job)
                          { return job.actions.empty(); });
        }

        bool valid_speech_text(std::string_view text)
        {
            return !text.empty() && text.size() <= 4096 && text.find('\0') == std::string_view::npos &&
                   MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0) > 0 &&
                   !action::normalize(text).empty();
        }

        std::size_t assistant_sentence_end(std::string_view text)
        {
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                for (const std::string_view punctuation : {"。", "！", "？"})
                    if (text.substr(i).starts_with(punctuation))
                        return i + punctuation.size();
                const char ch = text[i];
                if ((ch == '.' || ch == '!' || ch == '?') && i + 1 < text.size() &&
                    (text[i + 1] == ' ' || text[i + 1] == '\n' || text[i + 1] == '\t'))
                    return i + 1;
            }
            return 0;
        }

        template <class Busy, class Cancelled, class Progress, class Wait>
        bool wait_for_speech(Busy busy, Cancelled cancelled, Progress progress, Wait wait)
        {
            while (!cancelled() && busy())
            {
                progress();
                wait();
            }
            // Cancellation can finish the engine between polls, making busy() false.
            return cancelled();
        }

        bool recording_allows_tts_preparation(const Recording &recording, const CaptureGate &gate,
                                              bool accepting, bool enabled, bool requested,
                                              std::span<const engine::Transcript> events,
                                              bool host_speech_confirmed = false)
        {
            return enabled && !requested && recording.started && !recording.limit_reached &&
                   recording.discard == Recording::Discard::None && gate.phase == CaptureGate::Phase::Recording &&
                   recording_allows_preview(recording, gate, accepting) &&
                   (host_speech_confirmed || std::any_of(events.begin(), events.end(), [](const engine::Transcript &event)
                                                        { return !event.final && valid_speech_text(event.text); }));
        }

        enum class AudioGateDecision
        {
            TooShort,
            Silent,
            Quiet,
            Refine,
            RefineQuiet,
            NoSpeech,
            RefineVad,
            RefineUncertain,
            UnconfirmedBoardSpeech
        };
        enum class AutomaticBoardSpeech
        {
            NotRequired,
            Unconfirmed,
            Confirmed
        };
        constexpr float kQuietPeakThreshold = 0.003f;
        constexpr std::uint64_t kMinimumBoardVoicedFrames = 1536; // 96 ms of PCM at 16 kHz.
        constexpr std::uint64_t kWeakBoardVoicedFrames = 4096;    // 256 ms of PCM at 16 kHz.
        constexpr std::uint64_t kShortBoardVoicedFrames = 1024;   // Two complete Silero windows.
        constexpr std::uint64_t kShortBoardMaxInputFrames = 32000; // 2 s of PCM at 16 kHz.
        constexpr float kStrongHostSpeechProbability = 0.50f;
        constexpr double kQuietSpeechLowRmsLimit = 0.0035;
        constexpr double kQuietSpeechMaximumRms = 0.0065;
        constexpr double kQuietSpeechRepeatedEvidenceMaximumRms = 0.007;
        constexpr double kQuietSpeechRecheckTargetRms = kQuietSpeechLowRmsLimit * kAsrNormalizeMaxGain;
        constexpr std::uint64_t kBoardSpeechFinalMinimumInputFrames = 16000; // 1 s of PCM at 16 kHz.
        constexpr std::uint64_t kQuietSpeechMinimumVoicedFrames = 4096; // 256 ms of PCM at 16 kHz.
        constexpr std::int64_t kBoardLinkTimeoutMs = 8000;
        constexpr std::int64_t kBoardAudioTimeoutMs = 2500;
        constexpr std::int64_t kBoardWifiFirstAudioTimeoutMs = 4000;
        constexpr std::int64_t kBoardReadbackRefreshMs = 2000;
        constexpr auto kQuicCaptureFinishWait = std::chrono::milliseconds(1200);

        bool recording_has_board_speech(const Recording &recording) noexcept
        {
            constexpr double minimum_rms = kAsrNormalizeGateRms;
            return !recording.echo_cancelled && recording.board_vad_id.has_value() && recording.frames >= 1600 &&
                   recording.peak >= kQuietPeakThreshold && recording.total_samples != 0 &&
                   recording.total_sum_squares >= minimum_rms * minimum_rms * recording.total_samples;
        }

        bool host_vad_available(const engine::AudioPreprocessorStatistics &frontend) noexcept
        {
            return frontend.ready && frontend.vad_enabled && !frontend.failed && !frontend.raw_fallback;
        }

        std::size_t archive_window_final_frames(const engine::AudioPreprocessorStatistics &frontend,
                                                std::span<const float> pcm, bool gain_recheck)
        {
            if (gain_recheck) return pcm.size();
            const bool confident_silence = host_vad_available(frontend) && frontend.finished &&
                frontend.input_frames == pcm.size() && frontend.output_frames == pcm.size() &&
                frontend.input_frames >= 8000 && frontend.vad_chunks >= 16 &&
                !frontend.speech_seen && frontend.uncertain_chunks == 0;
            if (confident_silence || std::none_of(pcm.begin(), pcm.end(), [](float sample) { return sample != 0.0f; }))
                return 0;
            return engine::retain_final_speech_frames(frontend, pcm.size());
        }

        void store_asr_sample_frames(std::vector<float> &saved, std::span<const float> pcm, std::size_t limit, bool append)
        {
            if (append)
            {
                const auto count = std::min(pcm.size(), limit - std::min(limit, saved.size()));
                saved.insert(saved.end(), pcm.begin(), pcm.begin() + count);
            }
            else
            {
                const auto bounded = pcm.first(std::min(pcm.size(), limit));
                saved.assign(bounded.begin(), bounded.end());
            }
        }

        bool has_confirmed_host_speech(const engine::AudioPreprocessorStatistics &frontend) noexcept
        {
            return host_vad_available(frontend) && frontend.speech_seen &&
                   frontend.voiced_frames >= kMinimumBoardVoicedFrames &&
                   (frontend.max_vad_probability >= kStrongHostSpeechProbability || frontend.voiced_frames >= kWeakBoardVoicedFrames);
        }

        bool has_confirmed_short_board_speech(const Recording &recording,
                                              const engine::AudioPreprocessorStatistics &frontend) noexcept
        {
            // Use the whole short capture before accepting brief voiced evidence.
            return frontend.finished && frontend.input_frames == recording.frames &&
                   recording.frames >= kBoardSpeechFinalMinimumInputFrames &&
                   recording.frames <= kShortBoardMaxInputFrames && recording_has_board_speech(recording) &&
                   host_vad_available(frontend) && frontend.speech_seen &&
                   frontend.voiced_frames >= kShortBoardVoicedFrames && frontend.uncertain_chunks >= 3 &&
                   frontend.max_vad_probability >= kStrongHostSpeechProbability;
        }

        float quiet_board_speech_recheck_gain(const Recording &recording,
                                              const engine::AudioPreprocessorStatistics &frontend) noexcept
        {
            if (!host_vad_available(frontend) || !frontend.finished || recording.frames < kBoardSpeechFinalMinimumInputFrames ||
                recording.total_samples == 0 || frontend.max_vad_probability < 0.15f || frontend.uncertain_chunks < 3)
                return 1.0f;
            const double rms = std::sqrt(recording.total_sum_squares / recording.total_samples);
            const bool repeated_evidence = !recording.echo_cancelled &&
                frontend.max_vad_probability >= 0.25f && frontend.uncertain_chunks >= 8;
            const double maximum_rms = repeated_evidence ? kQuietSpeechRepeatedEvidenceMaximumRms : kQuietSpeechMaximumRms;
            if (!(rms >= 0.0004 && rms <= maximum_rms))
                return 1.0f;
            if (rms > kQuietSpeechLowRmsLimit &&
                (frontend.max_vad_probability < 0.20f || frontend.uncertain_chunks < 4))
                return 1.0f;
            const float gain = std::min(kAsrNormalizeMaxGain, static_cast<float>(kQuietSpeechRecheckTargetRms / rms));
            return limit_pcm_gain(gain, recording.peak);
        }

        bool has_confirmed_quiet_board_speech(const engine::AudioPreprocessorStatistics &frontend) noexcept
        {
            // A gain-assisted pass needs stronger evidence because it also amplifies noise.
            return host_vad_available(frontend) && frontend.finished && frontend.speech_seen &&
                   frontend.max_vad_probability >= 0.62f && frontend.voiced_frames >= kQuietSpeechMinimumVoicedFrames &&
                   frontend.voiced_frames * 10 >= frontend.input_frames;
        }

        std::size_t current_draft_bytes(const VoiceSnapshot &view)
        {
            return !view.transcript_final && view.partial_revision > 0 && valid_speech_text(view.last_transcript)
                       ? view.last_transcript.size()
                       : 0;
        }

        AudioGateDecision recording_audio_decision(const Recording &recording, const VoiceSnapshot &view,
                                                   std::size_t *draft_bytes = nullptr,
                                                   const engine::AudioPreprocessorStatistics *frontend = nullptr,
                                                   AutomaticBoardSpeech board_speech = AutomaticBoardSpeech::NotRequired)
        {
            const auto bytes = current_draft_bytes(view);
            if (draft_bytes)
                *draft_bytes = bytes;
            if (recording.frames < 1600)
                return AudioGateDecision::TooShort;
            if (!std::isfinite(recording.peak) || recording.peak <= 0.0f)
                return AudioGateDecision::Silent;
            if (board_speech == AutomaticBoardSpeech::Unconfirmed)
                return AudioGateDecision::UnconfirmedBoardSpeech;
            if (board_speech == AutomaticBoardSpeech::Confirmed)
                return recording.peak >= kQuietPeakThreshold ? AudioGateDecision::Refine : AudioGateDecision::RefineVad;
            const bool vad_valid = frontend && host_vad_available(*frontend) && frontend->finished;
            if (vad_valid && bytes == 0 && !frontend->speech_seen && frontend->input_frames >= 8000 &&
                frontend->vad_chunks >= 16 && frontend->uncertain_chunks == 0)
                return AudioGateDecision::NoSpeech;
            if (recording.peak >= kQuietPeakThreshold)
                return AudioGateDecision::Refine;
            if (bytes > 0)
                return AudioGateDecision::RefineQuiet;
            if (vad_valid && frontend->speech_seen)
                return AudioGateDecision::RefineVad;
            // Ambiguous and short detector windows must not discard quiet speech.
            if (vad_valid && (frontend->uncertain_chunks > 0 || frontend->vad_chunks < 16))
                return AudioGateDecision::RefineUncertain;
            return AudioGateDecision::Quiet;
        }

        bool audio_requires_refinement(AudioGateDecision decision) noexcept
        {
            return decision == AudioGateDecision::Refine || decision == AudioGateDecision::RefineQuiet ||
                   decision == AudioGateDecision::RefineVad || decision == AudioGateDecision::RefineUncertain;
        }

        const char *audio_gate_reason(AudioGateDecision decision) noexcept
        {
            switch (decision)
            {
            case AudioGateDecision::TooShort:
                return "too_short";
            case AudioGateDecision::Silent:
                return "zero_or_invalid_peak";
            case AudioGateDecision::Quiet:
                return "quiet_without_current_draft";
            case AudioGateDecision::RefineQuiet:
                return "quiet_with_current_draft";
            case AudioGateDecision::NoSpeech:
                return "vad_confident_no_speech";
            case AudioGateDecision::RefineVad:
                return "quiet_with_vad_speech";
            case AudioGateDecision::RefineUncertain:
                return "vad_uncertain_or_short";
            case AudioGateDecision::UnconfirmedBoardSpeech:
                return "board_speech_unconfirmed";
            default:
                return "normal_peak";
            }
        }

        const char *audio_gate_detail(AudioGateDecision decision) noexcept
        {
            switch (decision)
            {
            case AudioGateDecision::TooShort:
                return "recording is too short to detect speech, please try again.";
            case AudioGateDecision::Silent:
                return "no speech detected, please try again.";
            case AudioGateDecision::NoSpeech:
                return "no speech detected, please try again.";
            case AudioGateDecision::UnconfirmedBoardSpeech:
                return "unconfirmed board speech, please try again.";
            default:
                return "The recording is too quiet to detect speech, please try again.";
            }
        }

        ActionJob transcript_job(const Pending &item, std::int64_t now)
        {
            ActionJob job;
            job.event.at_ms = item.released_at;
            job.queued_at_ms = now;
            job.event.request_id = item.request_id;
            job.event.transcript = item.transcript.text;
            job.event.confidence = item.transcript.confidence;
            job.event.asr_ms = item.asr_ms;
            job.target = item.target;
            job.window = item.window;
            if (!item.transcript.final)
            {
                job.event.detail = "Draft transcription is display-only";
                return job;
            }
            job.event.transcript = finish_dictation(job.event.transcript);
            // An empty final can still replace a draft this request already owns.
            if (job.event.transcript.empty())
            {
                job.fallback_dictation = true;
                job.event.detail = "本句没有可写入的文字。";
                return job;
            }
            if (action::normalize(job.event.transcript).empty())
                return job;
            job.event.rule = "Dictation";
            job.fallback_dictation = true;
            // Unicode input inserts at the caret without replacing a draft or submitting it.
            job.actions.push_back({"text", {{"text", job.event.transcript}, {"target", "sendinput"}}});
            return job;
        }

        bool transcript_readback_allowed(const Pending &item, const CaptureGate &gate,
                                         bool enabled, std::uint64_t generation)
        {
            return enabled && item.transcript.final && item.speech_generation == generation &&
                   gate.phase == CaptureGate::Phase::Idle && !gate.requested;
        }

        bool enqueue_transcript_actions(std::deque<ActionJob> &jobs, ActionJob job,
                                        bool readback_enabled, std::uint64_t generation, bool text_processed = false)
        {
            if (job.actions.empty() || jobs.size() >= 16)
                return false;
            job.speech_generation = generation;
            const bool readback = readback_enabled && job.fallback_dictation &&
                                  valid_speech_text(job.event.transcript) && (text_processed || jobs.size() < 15);
            ActionJob speech;
            if (readback)
            {
                speech.event.at_ms = job.event.at_ms;
                speech.event.transcript = job.event.transcript;
                speech.event.confidence = job.event.confidence;
                speech.event.asr_ms = job.event.asr_ms;
                speech.event.request_id = job.event.request_id;
                speech.queued_at_ms = job.queued_at_ms;
                speech.event.rule = "转写朗读";
                speech.target = job.target;
                speech.window = job.window;
                speech.speech_generation = generation;
                speech.automatic_readback = true;
                speech.actions.push_back({"speak", {{"text", job.event.transcript}}});
            }
            // Keep typing and playback in distinct jobs so text latency excludes TTS.
            if (!text_processed)
                jobs.push_back(std::move(job));
            if (readback)
                jobs.push_back(std::move(speech));
            return readback;
        }
    }

    struct VoiceRuntime::Impl
    {
        // Owned by the control thread. The microphone and ASR workers only publish data.
        struct LiveDictation
        {
            std::uint64_t request_id = 0;
            bool paused = false;
            action::Target target;
            std::string written_prefix;
            action::LiveDraft draft;
        } live;

        void update_live_preview()
        {
            std::uint64_t request_id = 0;
            action::Target target;
            std::string text;
            {
                std::lock_guard capture_lock(queue_mutex);
                if (gate.phase != CaptureGate::Phase::Recording || gate.stop_requested ||
                    recording.ended || recording.discard != Recording::Discard::None)
                    return;
                request_id = recording.request_id;
                const bool same_request = live.request_id == request_id;
                if (same_request && live.paused)
                    return;
                const auto prefix = recording.dictation_preview.stable_extension(
                    same_request ? std::string_view(live.written_prefix) : std::string_view{});
                if (prefix.empty())
                    return;
                text.assign(prefix);
                target = recording.live_target;
            }
            if (!valid_speech_text(text))
                return;
            if (live.request_id != request_id)
            {
                live = {};
                live.request_id = request_id;
                live.target = std::move(target);
            }
            const auto revision = dictation_revision(live.written_prefix, text);
            const auto result = text_input.update_live_draft(text, live.target, live.draft);
            live.paused = result != action::LiveDraftResult::Updated;
            if (!live.paused)
                live.written_prefix = std::move(text);
            if (logger)
                logger->write(base::LogLevel::Info, "voice",
                              "event=live_draft_write request_id=" + std::to_string(request_id) +
                                  " added_codepoints=" + std::to_string(revision.added_codepoints) +
                                  " outcome=" + (!live.paused ? "verified" : result == action::LiveDraftResult::Unsupported
                                                                              ? "unsupported" : "ownership_lost"));
        }

        bool finish_live_draft(ActionJob &job)
        {
            if (!job.fallback_dictation || job.event.request_id != live.request_id || !live.draft.may_have_written())
                return false;
            const bool release_matches = live.target.pid == job.target.pid &&
                                         live.target.native_window == job.target.native_window &&
                                         live.target.native_focus == job.target.native_focus;
            const bool updated = !live.paused && release_matches &&
                                 text_input.update_live_draft(job.event.transcript, live.target, live.draft) ==
                                     action::LiveDraftResult::Updated;
            job.event.action = "text";
            job.event.ok = updated;
            job.event.detail = !updated ? "输入焦点或文字已变化，实时草稿保留在原位置。" : job.event.transcript.empty() ? "已清除只含语气词的实时草稿。"
                                                                                                                        : "实时草稿已更新为终稿";
            job.event.stop_reason = updated ? "completed" : "live_draft_ownership_lost";
            job.event.input_delivery = updated ? "verified" : "unknown";
            job.event.latency_ms = static_cast<double>(milliseconds() - job.event.at_ms);
            if (updated)
                job.event.text_ready_ms = job.event.latency_ms;
            if (logger)
            {
                const auto revision = dictation_revision(live.written_prefix, job.event.transcript);
                logger->write(base::LogLevel::Info, "voice",
                              "event=live_draft_final request_id=" + std::to_string(job.event.request_id) +
                                  " removed_codepoints=" + std::to_string(revision.removed_codepoints) +
                                  " added_codepoints=" + std::to_string(revision.added_codepoints) +
                                  " outcome=" + job.event.input_delivery);
            }
            publish_board_result(job.event, updated ? action::InputDelivery::Verified : action::InputDelivery::Unknown,
                                 live.target.process);
            live = {};
            return true;
        }

        void update_link_capture()
        {
            if (!board_audio)
                return;
            const auto request_id = active_request_id.load();
            const auto link = board_audio->capture_statistics();
            if (request_id != active_request_id.load())
                return;
            std::lock_guard lock(state_mutex);
            if (!link.indexed || view.transcription_request_id != request_id)
            {
                view.link_capture = {};
                return;
            }
            view.link_capture = {request_id, link.frames_received, link.frames_missing, link.frames_concealed,
                                 link.decode_errors, link.dma_overflows, link.have_final_status};
        }

        base::Logger *logger = nullptr;
        VoiceOptions options;
        mutable std::mutex state_mutex;
        VoiceSnapshot view;
        bool tts_warming_up = false;      // Protected by state_mutex.
        std::uint64_t event_sequence = 0; // Protected by state_mutex.
        std::atomic<std::uint64_t> next_request_id{1};
        std::atomic<std::uint64_t> active_request_id{0};
        static constexpr unsigned barge_cancel_reason = 5;
        std::atomic<unsigned> speech_cancel_reason{0}; // 1=capture, 2=switch, 3=shutdown, 4=replacement, 5=barge.
        std::string run_id = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        bool history_restored = false;
        std::mutex queue_mutex;
        std::condition_variable queue_ready;
        std::condition_variable capture_ready;
        std::deque<Pending> transcripts;
        bool dispatching_transcripts = false; // Protected by queue_mutex.
        CaptureGate gate;
        Recording recording;
        std::optional<std::uint32_t> last_board_vad_id; // Protected by queue_mutex.
        struct AudioSample
        {
            std::vector<float> uplink;
            std::vector<float> asr;
            std::size_t asr_source_frames = 0;
            net::Esp32Audio::CaptureStatistics board;
        };
        unsigned audio_sample_attempts = 0; // Protected by queue_mutex.
        std::vector<float> audio_sample_uplink; // Protected by queue_mutex.
        AudioRing ring;
        std::string ready_status;
        std::atomic<bool> stopping{false};
        std::atomic<bool> accepting{false};
        std::atomic<bool> tts_enabled{false};
        std::atomic<std::uint64_t> speech_generation{0};
        std::thread pipeline;
        std::thread capture_controller;
        std::mutex action_mutex;
        std::condition_variable action_ready;
        std::deque<ActionJob> jobs;
        bool executing_job = false;    // Protected by action_mutex.
        bool executing_speech = false; // Protected by action_mutex.
        std::thread executor;
        LocalAssistant assistant;
        std::atomic<bool> assistant_backend_ready{false};
        std::condition_variable assistant_ready;
        std::deque<ActionJob> assistant_jobs;               // Protected by action_mutex.
        bool executing_assistant = false;                   // Protected by action_mutex.
        bool assistant_output = false;                      // Protected by action_mutex. Also covers queued board PCM.
        std::atomic<std::uint64_t> board_speech_request{0}; // Nonzero only for assistant speech.
        std::thread assistant_worker;
        std::atomic<std::uint64_t> assistant_session{0};
        std::optional<AssistantChoices> assistant_choices; // Protected by queue_mutex.
        std::uint32_t next_assistant_choice_id = 0;
        // Spatial board mic (ESP32-S3 bridge) as an alternative capture source.
        std::unique_ptr<net::Esp32Audio> board_audio;
        std::atomic<std::int64_t> board_last_seen{0};
        std::atomic<std::int64_t> board_relay_last_seen{0};
        std::atomic<bool> board_wifi_diagnostics_requested{false};
        std::int64_t next_board_link_telemetry_ms = 0; // Capture controller only.
        std::atomic<std::int64_t> last_readback_hint{0};
        std::int64_t last_assistant_announcement = 0; // Board control thread.
        bool last_assistant_advertised = false;       // Board control thread.
        std::string_view last_vad_block;              // Board control thread.
        std::uint32_t last_assistant_control = 0;     // Board control thread.
        bool last_assistant_control_accepted = false;
        std::mutex board_result_mutex;
        std::uint64_t last_board_result_request_id = 0; // Protected by board_result_mutex.
        // The final result can outlive Recording briefly. Protected by queue_mutex.
        CaptureHudState finished_hud;
        std::int64_t finished_hud_until = 0;
        action::TextInput text_input{&stopping};
        engine::TtsSession speech_session;
        base::PerformanceSampler performance_sampler;

        void update_tts_enabled(bool enabled);

        // Both the action and capture queue locks must be held.
        void reset_assistant_locked()
        {
            assistant_session.fetch_add(1);
            assistant.cancel();
            assistant_choices.reset();
            if (assistant_output)
            {
                speech_cancel_reason.store(4);
                speech_generation.fetch_add(1);
                speech_session.cancel("assistant_reset");
                if (board_audio)
                    board_audio->cancel_playback();
                assistant_output = false;
            }
        }

        // queue_mutex must be held so the capture worker sees the discard before
        // it starts another utterance or publishes a final result.
        void discard_board_capture(Recording::Discard reason)
        {
            gate.held = gate.toggled = gate.requested = false;
            if (gate.phase == CaptureGate::Phase::Idle || recording.discard != Recording::Discard::None)
                return;
            recording.discard = reason;
            accepting.store(false);
            gate.stop_requested = true;
            ring.clear(false);
            capture_ready.notify_one();
            queue_ready.notify_all();
        }

        void board_disconnected(std::string_view reason)
        {
            board_wifi_diagnostics_requested.store(false);
            {
                std::scoped_lock lock(action_mutex, queue_mutex);
                reset_assistant_locked();
                last_board_vad_id.reset();
                discard_board_capture(Recording::Discard::BoardLink);
                finished_hud = {};
                finished_hud_until = 0;
            }
            update_tts_enabled(false);
            if (logger)
                logger->write(base::LogLevel::Warning, "net", "event=board_disconnected reason=" + std::string(reason));
        }

        void check_board(std::int64_t now)
        {
            auto seen = board_last_seen.load();
            if (seen != 0 && now - seen > kBoardLinkTimeoutMs && board_last_seen.compare_exchange_strong(seen, 0))
                board_disconnected("heartbeat_timeout");
            std::lock_guard lock(queue_mutex);
            const bool waiting_for_audio = gate.phase == CaptureGate::Phase::Recording && !gate.stop_requested;
            const bool waiting_for_release = gate.phase == CaptureGate::Phase::Processing && recording.awaiting_release();
            const bool direct_wifi = options.audio_source.use_quic;
            // On Wi-Fi the watch can still be waiting for a retried grant when
            // packet cadence has not started. Keep the ordinary stall timeout once it has.
            const auto audio_timeout = recording.board_vad_id && recording.frames == 0 && direct_wifi ? kBoardWifiFirstAudioTimeoutMs : kBoardAudioTimeoutMs;
            if (waiting_for_audio && now - recording.last_audio_at_ms > audio_timeout)
                discard_board_capture(recording.frames == 0 ? Recording::Discard::BoardFirstAudioTimeout : Recording::Discard::BoardTimeout);
            else if (waiting_for_release && now - recording.started_at_ms > options.maximum_audio_seconds * 1000LL + 5000)
                discard_board_capture(Recording::Discard::BoardTimeout);
            else if (direct_wifi && !stopping.load() && board_audio && wifi_grant_retry_due(gate, recording, now))
                send_board_vad_grant_locked(*recording.board_vad_id, true);
        }

        void refresh_board_readback(std::int64_t now, bool starting = false)
        {
            if (!board_audio || stopping.load() || !tts_enabled.load())
                return;
            if (starting)
                last_readback_hint.store(now);
            else
            {
                auto last = last_readback_hint.load();
                if (now - last < kBoardReadbackRefreshMs || !last_readback_hint.compare_exchange_strong(last, now))
                    return;
            }
            board_audio->refresh_readback_pending();
        }

        // queue_mutex is held so a concurrent stop cannot follow a stale grant decision.
        bool send_board_vad_grant_locked(std::uint32_t id, bool indexed_retry = false)
        {
            const auto grant_qpc = (options.echo_cancel || options.echo_shadow) && recording.board_grant_qpc == 0
                ? capture::PlaybackReference::now_100ns() : 0;
            const auto sent = indexed_retry ? board_audio->retry_indexed_vad_grant(id) : std::optional<bool>(board_audio->reply_vad_capture(id, true));
            if (!sent)
                return false;
            recording.last_board_grant_ms = milliseconds();
            ++recording.board_grant_attempts;
            // Keep the earliest possible grant as the conservative echo alignment bound.
            if (*sent && grant_qpc != 0)
                recording.board_grant_qpc = grant_qpc;
            return *sent;
        }

        bool accepts_assistant_capture(CaptureIntent intent) const
        {
            const bool online = options.assistant.provider == AssistantProvider::DeepSeek;
            return online == uses_online_assistant(intent) && assistant_backend_ready.load() &&
                   (!online || (board_audio && board_audio->supports_online_assistant()));
        }

        // Both the action and capture queue locks must be held.
        std::string_view board_vad_block_locked(CaptureIntent intent) const
        {
            if (stopping.load() || !board_audio)
                return "unavailable";
            if (executing_assistant || !assistant_jobs.empty())
                return "assistant_busy";
            const bool assistant_intent = uses_assistant(intent);
            if (assistant_intent && !accepts_assistant_capture(intent))
                return "assistant_unavailable";
            const bool pending_capture = dispatching_transcripts || !transcripts.empty();
            const bool playback = board_audio->playback_active();
            if (interrupts_playback(intent))
            {
                const bool pending = pending_capture ||
                                     std::any_of(jobs.begin(), jobs.end(), [](const ActionJob &job)
                                                 { return !job.assistant; });
                if (options.speaker_mode == SpeakerMode::Disabled && tts_enabled.load() &&
                    board_barge_ready(gate, playback, pending, executing_job, executing_speech))
                    return {};
                return "barge_unavailable";
            }
            if (playback) return "playback_active";
            return board_capture_ready(gate, pending_capture || !jobs.empty() || executing_job)
                ? std::string_view{} : "capture_busy";
        }

        bool board_vad_ready_locked(CaptureIntent intent = CaptureIntent::Dictation) const
        {
            return board_vad_block_locked(intent).empty();
        }

        void reply_board_vad_status(CaptureIntent intent)
        {
            std::string_view blocked;
            {
                std::scoped_lock lock(action_mutex, queue_mutex);
                blocked = board_vad_block_locked(intent);
            }
            if (logger && blocked != last_vad_block &&
                (blocked == "assistant_busy" || blocked == "playback_active" ||
                 last_vad_block == "assistant_busy" || last_vad_block == "playback_active"))
                logger->write(base::LogLevel::Info, "capture", "event=board_vad_status reason=" +
                    std::string(blocked.empty() ? "ready" : blocked));
            last_vad_block = blocked;
            board_audio->reply_vad_status(blocked.empty());
        }

        void announce_assistant()
        {
            const auto now = milliseconds();
            const bool online = options.assistant.provider == AssistantProvider::DeepSeek;
            const bool board_supported = board_audio->supports_transcript_results() &&
                                         (!online || board_audio->supports_online_assistant());
            const bool available = assistant_backend_ready.load() && board_supported;
            const bool changed = last_assistant_announcement == 0 || available != last_assistant_advertised;
            if (!changed && now - last_assistant_announcement < 3000)
                return;
            if (!board_audio->set_assistant_ready(available, online))
                return;
            if (changed && logger)
                logger->write(base::LogLevel::Info, "assistant", std::string("event=board_readiness ready=") +
                    (available ? "1" : "0") + " board_supported=" + (board_supported ? "1" : "0"));
            last_assistant_announcement = now;
            last_assistant_advertised = available;
        }

        // One long-lived link: the board keeps its peer registration, so TTS can
        // play back after the microphone has been released.
        bool ensure_board(std::string *error)
        {
            if (board_audio)
                return board_audio->running();
            net::AudioLinkConfig board_config;
            const auto &source = options.audio_source;
            board_config.quic = source.use_quic;
            board_config.host = source.use_quic ? source.quic_bind : net::kBleRelayHost;
            board_config.port = source.use_quic ? source.quic_port : source.ble_relay_port;
            board_config.quic_mdns_host = source.quic_mdns_host;
            board_config.quic_server_name = source.quic_server_name;
            board_config.quic_certificate = source.quic_certificate;
            board_config.quic_device_key = source.quic_device_key;
            board_config.quic_pcm16_uplink = source.use_quic && source.quic_pcm16_uplink;
            board_config.quic_adaptive_opus_jitter = source.use_quic && source.quic_adaptive_opus_jitter;
            board_config.quic_playback_rate_hz = source.quic_playback_rate_hz;
            if (source.use_quic && logger)
                board_config.quic_diagnostic = [log = logger](bool warning, std::string_view message) {
                    log->write(warning ? base::LogLevel::Warning : base::LogLevel::Info, "net", message);
                };
            const bool using_relay = !source.use_quic;
            board_audio = std::make_unique<net::Esp32Audio>();
            if (!board_audio->set_microphone_calibration(source.stereo_calibration))
            {
                if (error) *error = "invalid stereo microphone calibration";
                return false;
            }
            if (!board_audio->set_direction_diagnostics(source.capture_direction_diagnostics))
            {
                if (error) *error = "cannot configure an active board microphone";
                return false;
            }
            if (!board_audio->set_directional_mix(source.directional_mix))
            {
                if (error) *error = "invalid board directional mix calibration";
                return false;
            }
            if (options.save_capture_samples && !options.audio_sample_directory.empty() &&
                !board_audio->set_uplink_probe_sink([this](const float *stereo, std::size_t frames) {
                    sample_board_uplink(stereo, frames);
                }))
            {
                if (error) *error = "cannot configure board audio sampling";
                return false;
            }
            const bool opened = board_audio->start(board_config, [this](const float *mono, std::size_t frames, std::int64_t)
                                                               {
            board_last_seen.store(milliseconds());
            audio(mono, frames); }, [this, using_relay](const char *text, std::size_t size)
                                                               {
            if (stopping.load()) return;
            const std::string_view command(text, size);
            if (using_relay && (command == "link_ready" || command == "link_lost" || command == "volume_request"))
                board_relay_last_seen.store(milliseconds());
            if (command == "volume_request")
            {
                board_audio->set_volume(options.audio_source.volume);
                return;
            }
            if (command == "link_lost")
            {
                if (board_last_seen.exchange(0) != 0) board_disconnected("transport_lost");
                return;
            }
            if (command == "board_hello")
            {
                board_wifi_diagnostics_requested.store(false);
                {
                    std::scoped_lock lock(action_mutex, queue_mutex);
                    reset_assistant_locked();
                    last_board_vad_id.reset();
                    discard_board_capture(Recording::Discard::BoardLink);
                }
                last_assistant_announcement = 0;
                last_vad_block = {};
                last_assistant_control = 0;
                announce_assistant();
                return;
            }
            constexpr std::string_view wifi_diagnostics_prefix = "wifi_diag:";
            if (command.starts_with(wifi_diagnostics_prefix))
            {
                if (!using_relay && logger && command.size() <= 480 &&
                    command.substr(wifi_diagnostics_prefix.size()).starts_with("uptime_ms=") &&
                    std::all_of(command.begin(), command.end(), [](unsigned char ch) { return ch >= 32 && ch <= 126; }))
                    logger->write(base::LogLevel::Info, "net", "event=board_wifi_diagnostics " +
                                  std::string(command.substr(wifi_diagnostics_prefix.size())));
                return;
            }
            if (command == "key_enter")
            {
                const auto result = action::send_key_chord("enter");
                if (logger)
                    logger->write(result.ok ? base::LogLevel::Info : base::LogLevel::Warning,
                                  "board_input", "command=key_enter result=" + result.detail);
                return;
            }
            const auto now = milliseconds();
            const auto start = parse_board_capture_start(command);
            if (start && interrupts_playback(start->intent))
            {
                // AudioLink checks the source address and port. A barge request
                // cannot itself revive a timed-out peer or grant its own retry.
                const auto seen = board_last_seen.load();
                if (seen == 0 || now - seen > kBoardLinkTimeoutMs)
                {
                    board_audio->reply_vad_capture(start->id, false);
                    return;
                }
            }
            board_last_seen.store(now);
            // The regular heartbeat repairs a missed readiness notification even
            // when automatic dictation is off and the watch doesn't poll VAD.
            if (command == "tts:0" || command == "tts:1" || command == "link_ready")
            {
                if (!using_relay && !board_wifi_diagnostics_requested.exchange(true) &&
                    !board_audio->request_wifi_diagnostics())
                    board_wifi_diagnostics_requested.store(false);
                announce_assistant();
            }
            if (command == "vad_status" || command == "assistant_vad_status" || command == "online_assistant_vad_status")
            {
                const auto intent = command == "online_assistant_vad_status" ? CaptureIntent::OnlineAssistant :
                    command == "assistant_vad_status" ? CaptureIntent::Assistant : CaptureIntent::Dictation;
                reply_board_vad_status(intent);
                announce_assistant();
                return;
            }
            if (const auto request = parse_assistant_control(command))
            {
                if (request->ticket != last_assistant_control)
                {
                    // The board retries the same ticket. Ignore a delayed older
                    // datagram and accept the counter wrapping after its maximum.
                    constexpr std::uint32_t mask = UINT32_MAX >> 2;
                    const auto age = (request->ticket - last_assistant_control) & mask;
                    if (last_assistant_control != 0 && age > mask / 2) return;
                    last_assistant_control = request->ticket;
                    if (request->choice)
                    {
                        last_assistant_control_accepted = choose_assistant_option(*request->choice);
                    }
                    else
                    {
                        std::scoped_lock lock(action_mutex, queue_mutex);
                        reset_assistant_locked();
                        last_assistant_control_accepted = true;
                    }
                }
                board_audio->acknowledge_assistant_control(request->ticket, last_assistant_control_accepted);
                return;
            }
            if (command == "assistant_reset")
            {
                std::scoped_lock lock(action_mutex, queue_mutex);
                reset_assistant_locked();
                return;
            }
            if (const auto selected = parse_assistant_selection(command))
            {
                if (options.assistant.provider != AssistantProvider::DeepSeek) choose_assistant_option(*selected);
                return;
            }
            if (options.speaker_mode == SpeakerMode::Disabled &&
                (command == "tts:0" || command == "tts:1"))
                update_tts_enabled(command == "tts:1");
            if (start) handle_capture_control(CaptureEvent::HoldBegin, start->id, start->intent);
            else if (command == "assistant_ptt_down")
                handle_capture_control(CaptureEvent::HoldBegin, std::nullopt, CaptureIntent::Assistant);
            else if (command == "online_assistant_ptt_down")
                handle_capture_control(CaptureEvent::HoldBegin, std::nullopt, CaptureIntent::OnlineAssistant);
            else if (const auto end_id = parse_board_vad_id(command, "vad_end:"))
                handle_capture_control(CaptureEvent::HoldEnd, end_id);
            else if (command == "ptt_down") handle_capture_control(CaptureEvent::HoldBegin);
            else if (command == "ptt_up") handle_capture_control(CaptureEvent::HoldEnd);
            else if (command == "ptt_toggle") handle_capture_control(CaptureEvent::Toggle); }, error);
            if (opened)
                board_audio->set_volume(options.audio_source.volume);
            else
                board_audio.reset();
            return opened;
        }

        void status(VoiceState state, std::string text, std::string_view log_text = {})
        {
            bool changed = false;
            {
                std::lock_guard lock(state_mutex);
                changed = view.state != state || view.status != text;
                view.state = state;
                view.status = text;
            }
            if (changed && logger)
                logger->write_repeated(state == VoiceState::Error || state == VoiceState::Unavailable ? base::LogLevel::Error : base::LogLevel::Info, "voice", "request_id=" + std::to_string(active_request_id.load()) + " status=" + std::string(log_text.empty() ? std::string_view(text) : log_text));
        }

        void archive_turn(const VoiceArchiveTurn &turn)
        {
            if (!options.history_enabled)
                return;
            std::string error;
            try
            {
                if (append_voice_archive(base::process_directory(), run_id, turn, &error))
                    return;
            }
            catch (const std::exception &)
            {
                error = "cannot serialize the completed voice turn";
            }
            if (logger)
                logger->write(base::LogLevel::Warning, "history", error);
        }

        void archive_transcript(const VoiceEvent &event, action::InputDelivery delivery, std::string_view application)
        {
            if (event.cancelled || event.skipped || event.request_id == 0 ||
                !valid_speech_text(event.transcript))
                return;
            constexpr std::string_view suffix = ".exe";
            if (application.size() >= suffix.size() &&
                _memicmp(application.data() + application.size() - suffix.size(), suffix.data(), suffix.size()) == 0)
                application.remove_suffix(suffix.size());
            archive_turn({VoiceArchiveTurn::Kind::Transcript, event.request_id, event.transcript,
                          application, action::input_delivery_name(delivery)});
        }

        void publish_board_result(const VoiceEvent &event, action::InputDelivery delivery, std::string_view application = {})
        {
            if (event.cancelled || event.request_id == 0 || !valid_speech_text(event.transcript))
                return;
            if (!stopping.load())
            {
                using Result = net::Esp32Audio::TranscriptDelivery;
                const auto status = delivery == action::InputDelivery::Verified ? Result::Written : delivery == action::InputDelivery::NotSent ? Result::NotWritten
                                                                                                                                               : Result::Unconfirmed;
                // A live-draft completion may overtake an older queued insertion.
                std::lock_guard lock(board_result_mutex);
                if (board_audio && event.request_id > last_board_result_request_id)
                {
                    last_board_result_request_id = event.request_id;
                    board_audio->send_transcript_result(status, event.transcript, application);
                }
            }
            archive_transcript(event, delivery, application);
        }

        void record(VoiceEvent event, const engine::TtsStatistics *speech = nullptr,
                    const action::InsertResult *input_result = nullptr, std::size_t input_attempts = 0)
        {
            detail::normalize_voice_outcome(event);
            event.recorded_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count();
            {
                std::lock_guard lock(state_mutex);
                event.sequence = ++event_sequence;
                // Publish in sequence order even when several workers log at once.
                view.recent.push_back(event);
                if (view.recent.size() > 20)
                    view.recent.pop_front();
            }
            if (logger)
            {
                try
                {
                    using util::json::Value;
                    auto fields = detail::voice_event_fields(event, run_id);
                    if (input_result)
                    {
                        fields.emplace("input", input_result_fields(*input_result, input_attempts));
                    }
                    if (speech && event.tts_ms >= 0.0 && speech->request_id == event.request_id)
                    {
                        const auto &play = speech->playback;
                        fields.emplace("tts", Value(Value::Object{
                                                  {"model_family", Value(speech->model_family)},
                                                  {"backend", Value(speech->backend)},
                                                  {"normal_sampling", Value(speech->sampling_enabled)},
                                                  {"sampling_fallbacks", Value(static_cast<double>(speech->sampling_fallbacks))},
                                                  {"statistics_final", Value(!speech->pipeline_finish_reason.empty())},
                                                  {"segments", Value(static_cast<double>(speech->segments))},
                                                  {"generated_segments", Value(static_cast<double>(speech->generated_segments))},
                                                  {"audio_seconds", detail::history_number(speech->audio_seconds)},
                                                  {"first_pcm_ms", speech->generated_segments ? detail::history_number(speech->first_audio_ms) : Value{}},
                                                  {"first_pcm_origin", Value("speak_accepted")},
                                                  {"playback_timing_origin", Value("play_stream_started")},
                                                  {"queue_ms", detail::history_number(speech->queue_ms)},
                                                  {"model_load_ms", detail::history_number(speech->model_load_ms)},
                                                  {"producer_wait_ms", detail::history_number(speech->producer_wait_ms)},
                                                  {"consumer_wait_ms", detail::history_number(speech->consumer_wait_ms)},
                                                  {"queue_high_water", Value(static_cast<double>(speech->queue_high_water))},
                                                  {"retries", Value(static_cast<double>(speech->generation_retries))},
                                                  {"limit_hits", Value(static_cast<double>(speech->limit_hits))},
                                                  {"recovery_splits", Value(static_cast<double>(speech->recovery_splits))},
                                                  {"recovery_attempts", Value(static_cast<double>(speech->recovery_attempts))},
                                                  {"recovery_exhausted", Value(speech->recovery_exhausted)},
                                                  {"finish_reason", Value(speech->last_finish_reason)},
                                                  {"pipeline_finish_reason", Value(speech->pipeline_finish_reason)},
                                                  {"cache_hits", Value(static_cast<double>(speech->utterance_cache_hits))},
                                                  {"last_budget", Value(static_cast<double>(speech->max_tokens))}}));
                        fields.emplace("playback_final", Value(play.finalized));
                        fields.emplace("playback", audio::detail::playback_fields(play));
                    }
                    logger->write(event.ok ? base::LogLevel::Info : base::LogLevel::Error, "history",
                                  "event=voice_result " + util::json::stringify(Value(std::move(fields))));
                }
                catch (const std::exception &failure)
                {
                    logger->write(base::LogLevel::Error, "history", "event=persist_failed request_id=" + std::to_string(event.request_id) + " detail=" + failure.what());
                }
            }
        }

        void handle_capture_control(CaptureEvent event, std::optional<std::uint32_t> board_vad_id = std::nullopt,
                    CaptureIntent intent = CaptureIntent::Dictation)
        {
            const bool speaker_capture = options.speaker_mode != SpeakerMode::Disabled;
            const bool assistant_requested = uses_assistant(intent);
            const bool barge_requested = interrupts_playback(intent);
            if (assistant_requested && !accepts_assistant_capture(intent))
            {
                if (board_vad_id && board_audio)
                    board_audio->reply_vad_capture(*board_vad_id, false);
                else if (board_audio)
                    board_audio->request_capture(false);
                return;
            }
            if (speaker_capture && !board_vad_id)
            {
                if (!stopping.load() && event == CaptureEvent::HoldBegin && board_audio)
                    board_audio->request_capture(false);
                return;
            }
            CaptureGate::Request request;
            bool released = false;
            bool lease_requested = false;
            bool lease_accepted = false;
            bool stop_rejected_board_capture = false;
            std::vector<VoiceEvent> removed;
            {
                std::scoped_lock lock(action_mutex, queue_mutex);
                if (stopping.load())
                    return;
                if (event == CaptureEvent::HoldEnd && recording.board_vad_id != board_vad_id)
                    return;
                if (board_vad_id && event == CaptureEvent::HoldBegin)
                {
                    const auto replay = board_vad_start(*board_vad_id, last_board_vad_id, gate, recording);
                    if (replay != BoardVadStart::New)
                    {
                        if (replay != BoardVadStart::Pending)
                        {
                            const bool grant = replay == BoardVadStart::ReplayGrant;
                            const bool sent = grant ? send_board_vad_grant_locked(*board_vad_id) : board_audio->reply_vad_capture(*board_vad_id, false);
                            if (logger)
                                logger->write_repeated(base::LogLevel::Debug, "vad",
                                                       "event=vad_reply_replay capture_id=" + std::to_string(*board_vad_id) +
                                                           " accepted=" + (grant ? "1" : "0") + " sent=" + (sent ? "1" : "0"));
                        }
                        return;
                    }
                    last_board_vad_id = board_vad_id;
                }
                request = board_vad_id && event == CaptureEvent::HoldBegin && !board_vad_ready_locked(intent) ? CaptureGate::Request::Rejected : gate.update(event);
                if (!board_vad_id && request == CaptureGate::Request::Rejected && event == CaptureEvent::HoldBegin)
                {
                    gate.held = false;
                    gate.requested = gate.toggled;
                    stop_rejected_board_capture = true;
                }
                if (request == CaptureGate::Request::Start)
                {
                    // Invalidate playback before waking the microphone thread.
                    speech_cancel_reason.store(barge_requested ? barge_cancel_reason : 1);
                    speech_generation.fetch_add(1);
                    assistant.cancel();
                    speech_session.cancel("capture_started");
                    if ((barge_requested || assistant_output) && board_audio)
                        board_audio->cancel_playback(!barge_requested);
                    assistant_output = false;
                    remove_pending_speech(jobs, &removed);
                    if (tts_enabled.load())
                    {
                        lease_requested = true;
                        lease_accepted = speech_session.defer_idle_unload(45);
                    }
                    recording = {};
                    assistant_choices.reset();
                    finished_hud = {};
                    finished_hud_until = 0;
                    recording.board_vad_id = board_vad_id;
                    if (assistant_requested)
                        recording.assistant_session = assistant_session.load();
                    if (!speaker_capture && !assistant_requested)
                        recording.live_target = action::foreground_target();
                    recording.request_id = next_request_id.fetch_add(1);
                    if (!options.audio_sample_directory.empty() && (options.save_capture_samples || options.save_asr_samples) &&
                        audio_sample_attempts < kAudioSampleLimit)
                    {
                        ++audio_sample_attempts;
                        recording.save_audio_sample = true;
                        audio_sample_uplink.clear();
                        if (options.save_capture_samples)
                        {
                            try
                            {
                                audio_sample_uplink.reserve(2 * kAudioSampleUplinkRate * options.maximum_audio_seconds);
                            }
                            catch (const std::bad_alloc &)
                            {
                                if (logger)
                                    logger->write(base::LogLevel::Warning, "capture", "event=audio_sample_uplink_buffer_unavailable");
                            }
                        }
                    }
                    active_request_id.store(recording.request_id);
                    ring.clear();
                }
                released = bind_recording_release(recording, gate, request, milliseconds(), [this, speaker_capture]
                                                  {
                if (speaker_capture || recording.assistant_session) return action::Target{};
                return text_input.capture_focused_target(); });
                if (released)
                    accepting.store(false);
            }
            if (released)
                queue_ready.notify_one();
            if (request == CaptureGate::Request::Start || request == CaptureGate::Request::Stop)
                capture_ready.notify_one();
            if (logger)
                logger->write(base::LogLevel::Info, board_vad_id ? "vad" : "capture", "request_id=" + std::to_string(active_request_id.load()) + " event=" + (event == CaptureEvent::HoldBegin ? (barge_requested ? "vad_barge_detected" : board_vad_id ? "vad_detected"
                                                                                                                                                                                                                                                             : "hold_pressed")
                                                                                                                                                             : event == CaptureEvent::HoldEnd ? (board_vad_id ? "vad_silence" : "hold_released")
                                                                                                                                                                                                    : "toggle_pressed"));
            for (auto &cancelled : removed)
            {
                cancelled.ok = cancelled.cancelled = true;
                cancelled.action = "speak";
                cancelled.detail = "Queued speech cancelled before playback";
                cancelled.stop_reason = "capture_started";
                cancelled.latency_ms = static_cast<double>(milliseconds() - cancelled.at_ms);
                record(std::move(cancelled));
            }
            if (lease_requested && logger)
                logger->write(base::LogLevel::Debug, "tts",
                              "request_id=" + std::to_string(active_request_id.load()) +
                                  " capture_idle_lease_seconds=45 accepted=" + (lease_accepted ? "1" : "0"));
            if (request == CaptureGate::Request::Rejected)
            {
                if (board_vad_id)
                    board_audio->reply_vad_capture(*board_vad_id, false);
                else if (stop_rejected_board_capture && board_audio)
                    board_audio->request_capture(false);
                if (logger)
                    logger->write(base::LogLevel::Warning, "capture",
                                  "recording rejected: engine unavailable or previous utterance is still processing; microphone stays off");
                return;
            }
        }

        void sample_board_uplink(const float *stereo, std::size_t frames)
        {
            if (!accepting.load() || stopping.load()) return;
            std::lock_guard lock(queue_mutex);
            if (!accepting.load() || !recording.save_audio_sample) return;
            const auto limit = std::min(audio_sample_uplink.capacity(),
                                        2 * kAudioSampleUplinkRate * options.maximum_audio_seconds);
            const auto count = std::min(frames, (limit - audio_sample_uplink.size()) / 2) * 2;
            audio_sample_uplink.insert(audio_sample_uplink.end(), stereo, stereo + count);
        }

        std::optional<AudioSample> take_audio_sample_locked(const Recording &completed)
        {
            if (!completed.save_audio_sample) return std::nullopt;
            AudioSample sample;
            sample.uplink.swap(audio_sample_uplink);
            if (board_audio) sample.board = board_audio->capture_statistics();
            return sample;
        }

        void snapshot_asr_sample(std::optional<AudioSample> &sample, std::span<const float> pcm, bool append = false)
        {
            if (!sample || !options.save_asr_samples) return;
            sample->asr_source_frames = (append ? sample->asr_source_frames : 0) + pcm.size();
            try
            {
                store_asr_sample_frames(sample->asr, pcm, kAudioSampleInputRate * options.maximum_audio_seconds, append);
            }
            catch (const std::bad_alloc &)
            {
                if (logger)
                    logger->write(base::LogLevel::Warning, "asr", "event=audio_sample_asr_buffer_unavailable");
            }
        }

        void save_audio_sample(const Recording &completed, const std::optional<AudioSample> &sample,
                               std::span<const float> input, std::string_view outcome, std::int64_t final_at = 0)
        {
            if (!sample) return;
            bool saved = false;
            try
            {
                const auto name = std::to_string(completed.request_id);
                const auto file = [&](std::string_view suffix) { return options.audio_sample_directory / (name + std::string(suffix)); };
                const auto save_wave = [&](std::string_view suffix, std::span<const float> pcm, std::uint16_t channels,
                                           std::uint32_t rate) {
                    return !pcm.empty() && detail::write_sample_wave(file(suffix), pcm, channels, rate);
                };
                const auto mono = input.first(std::min(input.size(), kAudioSampleInputRate * options.maximum_audio_seconds));
                const bool uplink_saved = options.save_capture_samples && save_wave("-uplink.wav", sample->uplink, 2, kAudioSampleUplinkRate);
                const bool input_saved = options.save_capture_samples && save_wave("-input.wav", mono, 1, kAudioSampleInputRate);
                const bool asr_saved = options.save_asr_samples && save_wave("-asr.wav", sample->asr, 1, kAudioSampleInputRate);
                using util::json::Value;
                Value::Object meta{
                    {"request_id", Value(static_cast<double>(completed.request_id))}, {"run_id", Value(run_id)},
                    {"transport", Value(board_transport(options.audio_source))},
                    {"uplink_format", Value(sample->board.pcm16_uplink ? "pcm16" : "opus")},
                    {"disposition", Value(std::string(outcome))},
                    {"uplink_frames", Value(static_cast<double>(uplink_saved ? sample->uplink.size() / 2 : 0))},
                    {"input_frames", Value(static_cast<double>(input_saved ? mono.size() : 0))},
                    {"asr_frames", Value(static_cast<double>(asr_saved ? sample->asr.size() : 0))},
                    {"asr_source_frames", Value(static_cast<double>(sample->asr_source_frames))},
                    {"asr_sample_capped", Value(sample->asr_source_frames > kAudioSampleInputRate * options.maximum_audio_seconds)},
                    {"received", Value(static_cast<double>(sample->board.frames_received))},
                    {"missing", Value(static_cast<double>(sample->board.frames_missing))},
                    {"unrecovered", Value(static_cast<double>(sample->board.frames_unrecovered))},
                    {"dma_overflows", Value(static_cast<double>(sample->board.dma_overflows))}
                };
                if (completed.board_vad_id) meta.emplace("capture_id", Value(static_cast<double>(*completed.board_vad_id)));
                if (sample->board.have_final_status) meta.emplace("offered", Value(static_cast<double>(sample->board.frames_offered)));
                if (completed.started_at_ms > 0 && final_at >= completed.started_at_ms)
                    meta.emplace("final_ms", Value(static_cast<double>(final_at - completed.started_at_ms)));
                std::ofstream metadata(file(".json"), std::ios::binary | std::ios::trunc);
                metadata << util::json::stringify(Value(std::move(meta))) << '\n';
                metadata.close();
                saved = metadata.good() && (!options.save_capture_samples ||
                    ((sample->uplink.empty() || uplink_saved) && (mono.empty() || input_saved))) &&
                    (sample->asr.empty() || asr_saved);
            }
            catch (const std::exception &)
            {
                // Diagnostic I/O must not interrupt dictation.
            }
            if (logger)
                logger->write(saved ? base::LogLevel::Info : base::LogLevel::Warning, "capture",
                              "event=audio_sample_saved request_id=" + std::to_string(completed.request_id) +
                              " ok=" + (saved ? "1" : "0"));
        }

        void audio(const float *samples, std::size_t frames)
        {
            if (!accepting.load() || stopping.load())
                return;
            std::lock_guard lock(queue_mutex);
            if (!accepting.load())
                return;
            const auto maximum_frames = static_cast<std::size_t>(options.maximum_audio_seconds) * 16000;
            const auto before = recording.frames;
            const auto feed = append_recording_audio(recording, ring, samples, frames, maximum_frames);
            const auto accepted = recording.frames - before;
            if (accepted > 0)
            {
                recording.last_audio_at_ms = milliseconds();
                if (before == 0)
                    recording.first_pcm_at_ms = recording.last_audio_at_ms;
                if (recording.live_target.native_window)
                    recording.waveform.push(std::span<const float>(samples, accepted));
            }
            if ((options.echo_cancel || options.echo_shadow) && before == 0 && accepted > 0)
                recording.first_audio_qpc = capture::PlaybackReference::now_100ns();
            if (feed != AudioFeed::Accepted)
            {
                accepting.store(false);
                gate.stop_requested = true;
                capture_ready.notify_one();
            }
            queue_ready.notify_one();
        }

        void log_board_link_telemetry()
        {
            const auto now = milliseconds();
            if (now < next_board_link_telemetry_ms)
                return;
            next_board_link_telemetry_ms = now + 5000;

            const auto link = board_audio->statistics();
            const auto last_seen = board_last_seen.load();
            std::string counters = " tx_submit_total=" + std::to_string(link.frames_sent) +
                                   " tx_send_error_total=" + std::to_string(link.send_errors) +
                                   " playback_pacing_resets_total=" + std::to_string(link.playback_pacing_resets) +
                                   " rx_decode_error_total=" + std::to_string(link.decode_errors);
            if (link.quic)
            {
                counters += " quic_rx_audio_queue_drops_total=" + std::to_string(link.quic->rx_audio_queue_drops) +
                            " quic_tx_datagrams_acked_total=" + std::to_string(link.quic->tx_datagrams_acked) +
                            " quic_tx_datagrams_lost_total=" + std::to_string(link.quic->tx_datagrams_lost) +
                            " quic_tx_datagrams_canceled_total=" + std::to_string(link.quic->tx_datagrams_canceled);
            }
            logger->write(base::LogLevel::Info, "net", std::string("event=board_link_telemetry transport=") +
                              board_transport(options.audio_source) + " board_last_seen_age_ms=" +
                              (last_seen > 0 ? std::to_string(std::max<std::int64_t>(0, now - last_seen)) : "N/A") + counters);
        }

        void log_capture_statistics(bool final)
        {
            if (!logger || !board_audio)
                return;
            if (!final)
            {
                log_board_link_telemetry();
                return;
            }
            std::optional<std::uint32_t> capture_id;
            std::uint64_t request_id;
            std::string timing;
            {
                std::lock_guard lock(queue_mutex);
                capture_id = recording.board_vad_id;
                request_id = recording.request_id != 0 ? recording.request_id : active_request_id.load();
                if (capture_id)
                {
                    timing += " capture_id=" + std::to_string(*capture_id);
                    timing += " grant_attempts=" + std::to_string(recording.board_grant_attempts);
                }
                if (recording.first_pcm_at_ms && recording.started && *recording.first_pcm_at_ms >= recording.started_at_ms)
                    timing += " first_pcm_arrival_ms=" +
                              std::to_string(*recording.first_pcm_at_ms - recording.started_at_ms);
                if (recording.started && recording.last_board_grant_ms >= recording.started_at_ms)
                    timing += " host_last_grant_ms=" +
                              std::to_string(recording.last_board_grant_ms - recording.started_at_ms);
                if (recording.started && recording.released_at >= recording.started_at_ms)
                    timing += " host_release_ms=" + std::to_string(recording.released_at - recording.started_at_ms);
                timing += " host_pcm_samples=" + std::to_string(recording.frames) +
                          " host_ring_peak_samples=" + std::to_string(ring.high_water);
                if (recording.discard != Recording::Discard::None)
                    timing += " discard_reason=" + recording_discard_reason(recording.discard);
            }
            const auto snapshot = board_audio->capture_statistics(capture_id);
            if (!snapshot)
            {
                logger->write(base::LogLevel::Info, "capture",
                              "event=board_capture_statistics_unavailable request_id=" + std::to_string(request_id) +
                                  " transport=" + board_transport(options.audio_source) +
                                  " capture_id=" + std::to_string(*capture_id) + " reason=capture_changed");
                return;
            }
            const auto &link = *snapshot;
            if (link.have_final_status) timing += " offered=" + std::to_string(link.frames_offered);
            if (link.stereo_samples != 0)
            {
                const auto n = static_cast<double>(link.stereo_samples);
                const auto left = std::sqrt(link.left_sum_squares / n);
                const auto right = std::sqrt(link.right_sum_squares / n);
                const auto mixed = 0.5 * std::sqrt(std::max(0.0,
                                                            (link.left_sum_squares + link.right_sum_squares + 2 * link.stereo_sum_products) / n));
                timing += " stereo_samples=" + std::to_string(link.stereo_samples) +
                          " left_rms=" + std::to_string(left) + " right_rms=" + std::to_string(right) +
                          " mix_rms=" + std::to_string(mixed);
                const auto spatial_input = std::sqrt(link.spatial_input_sum_squares / n);
                const auto spatial_output = std::sqrt(link.spatial_output_sum_squares / n);
                const auto spatial_correction = std::sqrt(link.spatial_correction_sum_squares / n);
                const char *spatial_filter = "stereo_average";
                if (link.board_filtered_stereo_uplink) spatial_filter = "board_wiener_calibrated";
                else if (link.raw_stereo_uplink) spatial_filter = "dual_mic_guarded_gsc";
                timing += " spatial_filter=" + std::string(spatial_filter) +
                          " raw_stereo=" + std::string(link.raw_stereo_uplink ? "1" : "0") +
                          " spatial_in_rms=" + std::to_string(spatial_input) +
                          " spatial_out_rms=" + std::to_string(spatial_output) +
                          " spatial_correction_rms=" + std::to_string(spatial_correction) +
                          " spatial_speech_blocks=" + std::to_string(link.spatial_speech_blocks) +
                          " spatial_noise_blocks=" + std::to_string(link.spatial_noise_blocks) +
                          " spatial_fallback_blocks=" + std::to_string(link.spatial_fallback_blocks) +
                          " spatial_synthetic_blocks=" + std::to_string(link.spatial_synthetic_blocks);
                if (left > 0 && right > 0)
                    timing += " stereo_correlation=" + std::to_string(std::clamp(
                                                           link.stereo_sum_products / (n * left * right), -1.0, 1.0));
            }
            if (options.audio_source.directional_mix)
                timing += " directional_mix_blocks=" + std::to_string(link.directional_mix_blocks);
            if (options.audio_source.capture_direction_diagnostics || options.audio_source.directional_mix)
            {
                timing += " direction_blocks=" + std::to_string(link.direction_blocks);
                if (link.direction_blocks != 0)
                {
                    const auto n = static_cast<double>(link.direction_blocks);
                    const double lag = link.direction_lag_sum / n;
                    const double variance = std::max(0.0, link.direction_lag_sum_squares / n - lag * lag);
                    timing += " direction_lag_samples_16k=" + std::to_string(lag) +
                              " direction_lag_sd_samples_16k=" + std::to_string(std::sqrt(variance)) +
                              " direction_coherence=" + std::to_string(link.direction_coherence_sum / n);
                }
            }
            const char *uplink_format = link.pcm16_uplink ? "pcm16" : (link.frames_received != 0 ? "opus" : "unknown");
            logger->write(link.frames_received == 0 || link.frames_missing != 0 || link.dma_overflows != 0 || link.decode_errors != 0 ? base::LogLevel::Warning : base::LogLevel::Info, "capture",
                          "event=board_capture_statistics request_id=" + std::to_string(request_id) +
                              " transport=" + board_transport(options.audio_source) +
                              " uplink_format=" + uplink_format +
                              " pcm16_incomplete_frames=" + std::to_string(link.pcm16_incomplete_frames) +
                              " opus_jitter_samples=" + std::to_string(link.adaptive_jitter_samples) +
                              " opus_jitter_peak_ms=" + std::to_string(link.adaptive_jitter_peak_ms) +
                              " opus_jitter_wait_max_ms=" + std::to_string(link.adaptive_jitter_wait_max_ms) +
                              " indexed=" + (link.indexed ? "1" : "0") +
                              " end_report=" + (link.have_final_status ? "1" : "0") +
                              " received=" + std::to_string(link.frames_received) +
                              " missing=" + std::to_string(link.frames_missing) +
                              " missing_ms=" + std::to_string(link.frames_missing * 20) +
                              " longest_opus_gap_frames=" + std::to_string(link.longest_opus_gap_frames) +
                              " longest_opus_gap_start_sequence=" + std::to_string(link.longest_opus_gap_start_sequence) +
                              " decode_errors=" + std::to_string(link.decode_errors) +
                              " concealed=" + std::to_string(link.frames_concealed) +
                              " fec_decode_output=" + std::to_string(link.frames_fec_decode_output) +
                              " plc_concealed=" + std::to_string(link.frames_plc_concealed) +
                              " fec_decode_attempts=" + std::to_string(link.fec_decode_attempts) +
                              " fec_decode_us=" + std::to_string(link.fec_decode_us) +
                              " plc_decode_attempts=" + std::to_string(link.plc_decode_attempts) +
                              " plc_decode_us=" + std::to_string(link.plc_decode_us) +
                              " unrecovered=" + std::to_string(link.frames_unrecovered) +
                              " dma_overflows=" + std::to_string(link.dma_overflows) +
                              " late_or_duplicate=" + std::to_string(link.late_or_duplicate) +
                              " reordered=" + std::to_string(link.frames_reordered) +
                              " reorder_timeouts=" + std::to_string(link.reorder_timeouts) +
                              " repair_requests=" + std::to_string(link.repair_requests) +
                              " retransmitted=" + std::to_string(link.frames_retransmitted) + timing);
        }

        void control_capture()
        {
            const bool speaker_capture = options.speaker_mode != SpeakerMode::Disabled;
            try
            {
                while (!stopping.load())
                {
                    bool open = false;
                    std::optional<std::uint32_t> board_vad_id;
                    {
                        std::unique_lock lock(queue_mutex);
                        const bool ready = capture_ready.wait_for(lock, std::chrono::seconds(1), [this]
                                                                  { return stopping.load() || gate.phase == CaptureGate::Phase::Opening ||
                                                                           (gate.phase == CaptureGate::Phase::Recording && gate.stop_requested); });
                        if (!ready)
                        {
                            lock.unlock();
                            log_capture_statistics(false);
                            continue;
                        }
                        if (stopping.load())
                            break;
                        open = gate.phase == CaptureGate::Phase::Opening;
                        if (open && gate.stop_requested)
                        {
                            const Recording completed = recording;
                            const auto cancelled = board_discard_detail(completed.discard);
                            speech_session.defer_idle_unload(0);
                            recording = {};
                            if (gate.available)
                                status(VoiceState::Stopped, cancelled.empty() ? "No audio captured before release. " + ready_status : std::string(cancelled));
                            gate.finish();
                            lock.unlock();
                            if (completed.request_id != 0)
                                record(recording_terminal_event(completed, cancelled.empty() ? "early_release" : recording_discard_reason(completed.discard), cancelled.empty() ? "按键已松开，本次未采集声音。" : std::string(cancelled), !cancelled.empty(), cancelled.empty()));
                            continue;
                        }
                        if (open)
                        {
                            board_vad_id = recording.board_vad_id;
                            accepting.store(true);
                        }
                        else
                        {
                            if (options.audio_source.use_quic && recording.limit_reached &&
                                recording.discard == Recording::Discard::None)
                                board_vad_id = recording.board_vad_id;
                            release_board_capture_at_limit(recording, gate, milliseconds(), [this, speaker_capture]
                                                           { return speaker_capture || recording.assistant_session ? action::Target{} : text_input.capture_focused_target(); });
                        }
                    }
                    if (open)
                    {
                        status(VoiceState::Starting, speaker_capture ? "正在等待手表开始录音。" : "Opening microphone...");
                        std::string error;
                        bool started = ensure_board(&error);
                        std::optional<bool> grant_sent;
                        if (started && !board_vad_id && !board_audio->request_capture(true))
                        {
                            started = false;
                            error = "无法向板端发送录音请求";
                        }
                        bool released = false;
                        Recording failed;
                        {
                            std::lock_guard lock(queue_mutex);
                            if (started)
                            {
                                gate.phase = CaptureGate::Phase::Recording;
                                recording.started = true;
                                recording.started_at_ms = milliseconds();
                                recording.last_audio_at_ms = recording.started_at_ms;
                                released = gate.stop_requested;
                                if (board_vad_id && !released && !stopping.load())
                                    grant_sent = send_board_vad_grant_locked(*board_vad_id);
                                std::lock_guard state_lock(state_mutex);
                                view.last_transcript.clear();
                                view.transcription_request_id = recording.request_id;
                                view.last_confidence = -1.0f;
                                view.transcript_final = false;
                                view.awaiting_release = false;
                                view.partial_revision = 0;
                            }
                            else
                            {
                                failed = recording;
                                speech_session.defer_idle_unload(0);
                                accepting.store(false);
                                status(VoiceState::Error, error + "; microphone off; start a new recording to retry");
                                if (board_vad_id)
                                    gate.held = gate.toggled = gate.requested = false;
                                gate.finish();
                                recording = {};
                            }
                        }
                        if (!started)
                        {
                            if (board_vad_id && board_audio)
                                board_audio->reply_vad_capture(*board_vad_id, false);
                            if (failed.request_id != 0)
                            {
                                if (logger && board_audio)
                                    logger->write(base::LogLevel::Info, "capture",
                                                  "event=board_capture_statistics_unavailable request_id=" + std::to_string(failed.request_id) +
                                                      " transport=" + board_transport(options.audio_source) +
                                                      " capture_id=" + (board_vad_id ? std::to_string(*board_vad_id) : "N/A") +
                                                      " reason=mic_open_failed");
                                record(recording_terminal_event(failed, "mic_open_failed", "麦克风未能打开，本次录音未完成。"));
                            }
                            continue;
                        }
                        if (grant_sent && logger)
                            logger->write_repeated(
                                *grant_sent ? base::LogLevel::Debug : base::LogLevel::Warning, "vad",
                                "event=vad_grant capture_id=" + std::to_string(*board_vad_id) +
                                    " sent=" + (*grant_sent ? "1" : "0"));
                        if (logger)
                            logger->write(base::LogLevel::Info, "capture", "request_id=" + std::to_string(active_request_id.load()) +
                                " capture started from the board transport=" + board_transport(options.audio_source) +
                                " requested_uplink=" + (options.audio_source.use_quic && options.audio_source.quic_pcm16_uplink ?
                                                        "pcm16" : "opus"));
                        if (!released && !stopping.load())
                            status(VoiceState::Listening, speaker_capture ? "Recording for speaker verification."
                                : options.echo_cancel ? "Recording with echo cancellation." : "Recording.");
                        queue_ready.notify_one();
                        continue;
                    }
                    accepting.store(false);
                    if (board_audio)
                    {
                        using Finish = net::Esp32Audio::CaptureFinishResult;
                        auto result = Finish::Unsupported;
                        if (board_vad_id)
                        {
                            // The receiver remains active for the end report and repairs. ASR keeps its duration cap.
                            const auto finish_started = milliseconds();
                            result = board_audio->finish_quic_vad_capture(*board_vad_id, kQuicCaptureFinishWait);
                            const char *outcome = "unsupported";
                            switch (result)
                            {
                            case Finish::Unsupported: break;
                            case Finish::Interrupted: outcome = "interrupted"; break;
                            case Finish::SendFailed: outcome = "send_failed"; break;
                            case Finish::Reported: outcome = "reported"; break;
                            case Finish::TimedOut: outcome = "timed_out"; break;
                            }
                            if (logger)
                                logger->write(base::LogLevel::Info, "capture",
                                              "event=quic_capture_finish request_id=" + std::to_string(active_request_id.load()) +
                                                  " transport=wifi_quic capture_id=" + std::to_string(*board_vad_id) + " outcome=" + outcome +
                                                  " wait_ms=" + std::to_string(milliseconds() - finish_started));
                        }
                        if (result == Finish::Unsupported)
                            board_audio->request_capture(false);
                    }
                    log_capture_statistics(true);
                    Recording completed;
                    {
                        std::lock_guard lock(queue_mutex);
                        recording.ended = true;
                        completed = recording;
                        const auto cancelled = board_discard_detail(completed.discard);
                        gate.finish(true);
                        if (!gate.available)
                            status(VoiceState::Error, "Capture is unavailable. Microphone off.");
                        else if (!cancelled.empty())
                            status(VoiceState::Stopped, std::string(cancelled));
                        else if (completed.discard == Recording::Discard::Overrun)
                            status(VoiceState::Error, "Microphone off. Audio ring overrun; start a new recording to retry.");
                        else if (completed.discard == Recording::Discard::Inference)
                            status(VoiceState::Error, "Microphone off. Recognition failed; utterance discarded.");
                        else if (speaker_capture)
                            status(VoiceState::Starting, "Processing the captured speaker audio.");
                        else if (completed.awaiting_release())
                            status(VoiceState::Starting, "Recording limit reached. Wait for the board to end recording.");
                        else if (completed.limit_reached)
                            status(VoiceState::Starting, "Recording limit reached; finalizing transcription... Wait for Ready.",
                                   "Recording limit reached; finalizing transcription");
                        else
                            status(VoiceState::Starting, "Microphone off. Finalizing transcription... Wait for Ready.");
                    }
                    if (logger)
                        logger->write(base::LogLevel::Info, "capture", "request_id=" + std::to_string(completed.request_id) + " microphone stopped; frames=" + std::to_string(completed.frames) + " audio_ms=" + std::to_string(completed.frames / 16) + " peak=" + std::to_string(completed.peak) + " rms=" + std::to_string(completed.total_samples ? std::sqrt(completed.total_sum_squares / static_cast<double>(completed.total_samples)) : 0.0) + " rms_dbfs=" + std::to_string(completed.total_samples ? 20.0 * std::log10(std::sqrt(completed.total_sum_squares / static_cast<double>(completed.total_samples)) + 1e-9) : -180.0) + " target_pid=" + std::to_string(completed.target.pid) + " stop_reason=" + (completed.discard != Recording::Discard::None ? recording_discard_reason(completed.discard) : completed.limit_reached ? std::string("duration_limit_retained")
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            : std::string("capture_release")));
                    queue_ready.notify_one();
                }
            }
            catch (const std::exception &exception)
            {
                status(VoiceState::Error, exception.what());
            }
            catch (...)
            {
                status(VoiceState::Error, "microphone controller failed");
            }
            accepting.store(false);
            if (board_audio)
                board_audio->request_capture(false);
            {
                std::lock_guard lock(queue_mutex);
                gate.available = false;
                if (recording.started)
                {
                    if (recording.discard == Recording::Discard::None)
                        recording.discard = Recording::Discard::Inference;
                    recording.ended = true;
                }
                else
                    gate.finish();
            }
            queue_ready.notify_all();
            if (logger)
                logger->write(base::LogLevel::Info, "capture", "microphone controller stopped; device closed");
        }

        void update_statistics(const engine::AsrStatistics &statistics)
        {
            std::lock_guard lock(state_mutex);
            view.backend = statistics.backend;
            view.inference_threads = statistics.threads;
        }

        void log_statistics(const char *stage, const engine::AsrStatistics &statistics,
                            base::LogLevel level = base::LogLevel::Info,
                            const PreviewPublication *publication = nullptr)
        {
            if (!logger)
                return;
            std::size_t queued = 0;
            std::size_t high_water = 0;
            std::size_t capacity = 0;
            {
                std::lock_guard lock(queue_mutex);
                queued = ring.queued;
                high_water = ring.high_water;
                capacity = ring.storage.size();
            }
            std::uint64_t revision = 0;
            std::size_t chunk = 0;
            {
                std::lock_guard lock(state_mutex);
                revision = view.partial_revision;
                chunk = view.chunk_samples;
            }
            const double rtf = statistics.audio_frames == 0 ? 0.0 : (statistics.preview_ms + statistics.refine_ms) / (static_cast<double>(statistics.audio_frames) / 16.0);
            std::string publication_fields;
            if (publication)
            {
                const auto duration = [](std::int64_t value)
                {
                    return value >= 0 ? std::to_string(value) : std::string("N/A");
                };
                publication_fields = " preview_text_bytes=" + std::to_string(publication->text_bytes) +
                                     " preview_nonempty=" + (publication->nonempty ? "true" : "false") +
                                     " preview_published=" + (publication->published ? "true" : "false") +
                                     " first_nonempty_preview_ms=" + duration(publication->first_nonempty_ms) +
                                     " nonempty_preview_gap_ms=" + duration(publication->nonempty_gap_ms) +
                                     " preview_timing_origin=mic_started";
                if (const auto &delta = publication->dictation_revision; delta)
                    publication_fields += " preview_removed_codepoints=" + std::to_string(delta->removed_codepoints) +
                                          " preview_added_codepoints=" + std::to_string(delta->added_codepoints);
                if (const auto &decode = publication->decode; decode)
                {
                    publication_fields += " preview_decode_ms=" + duration(decode->finished_ms - decode->started_ms) +
                                          " preview_start_queue_samples=" + std::to_string(decode->queued_samples);
                    if (decode->capture_started_ms > 0)
                        publication_fields += " preview_decode_started_ms=" +
                                              duration(decode->started_ms - decode->capture_started_ms);
                    if (decode->released_ms > 0 && decode->released_ms <= decode->finished_ms)
                        publication_fields += " preview_wait_after_release_ms=" +
                                              duration(decode->finished_ms - std::max(decode->started_ms, decode->released_ms));
                }
            }
            logger->write(level, "asr", std::string(stage) + " request_id=" + std::to_string(active_request_id.load()) + " backend=" + statistics.backend + " threads=" + std::to_string(statistics.threads) + " sdk_openmp=" + (HMI_AUDIOCPP_SDK_OPENMP_ENABLED ? "on" : "off") + " chunk=" + std::to_string(chunk) + " ring_queued=" + std::to_string(queued) + " ring_capacity=" + std::to_string(capacity) + " ring_high_water=" + std::to_string(high_water) + " audio_frames=" + std::to_string(statistics.audio_frames) + " revision=" + std::to_string(revision) + " preview_ms=" + std::to_string(statistics.preview_ms) + " refine_ms=" + std::to_string(statistics.refine_ms) + " rtf=" + std::to_string(rtf) + publication_fields);
        }

        bool perform_speech(engine::TtsSession &tts, std::string_view text, std::string_view source,
                            std::uint64_t generation,
                            std::string &speech_error, bool &was_cancelled, VoiceEvent &event,
                            engine::TtsStatistics &out_statistics, std::optional<std::uint64_t> session = std::nullopt)
        {
            was_cancelled = false;
            event.tts_ms = -1.0;
            out_statistics = {};
            std::string failure;
            bool cancelled = false;
            unsigned cancellation_reason = 0;
            const auto mark_cancelled = [&]
            {
                cancelled = true;
                if (cancellation_reason == 0)
                    cancellation_reason = stopping.load() ? 3 : speech_cancel_reason.load();
            };
            const auto superseded = [&]
            {
                return stopping.load() || !tts_enabled.load() || generation != speech_generation.load() ||
                       (session && !assistant_request_current(event.request_id, *session));
            };
            {
                std::lock_guard lock(state_mutex);
                if (superseded())
                {
                    failure = "late speech request superseded by newer request or runtime stopped";
                    mark_cancelled();
                }
                else if (!view.tts_available)
                    failure = view.tts_error.empty() ? "voice synthesis unavailable" : view.tts_error;
                else
                {
                    view.tts_busy = true;
                    view.tts_error.clear();
                    tts_warming_up = false;
                }
            }
            bool accepted = false;
            try
            {
                if (failure.empty())
                {
                    if (stopping.load())
                    {
                        failure = "Speech cancelled: voice runtime stopped";
                        mark_cancelled();
                    }
                    else
                    {
                        // Serialize gate changes with queueing, never with SDK inference.
                        std::lock_guard lock(action_mutex);
                        if (superseded())
                        {
                            failure = "late speech request superseded by newer request or runtime stopped";
                            mark_cancelled();
                        }
                        else
                        {
                            board_speech_request.store(session ? event.request_id : 0);
                            if (!tts.speak(text, event.request_id))
                                failure = tts.last_error();
                            else
                            {
                                accepted = true;
                                executing_speech = true;
                                assistant_output = session.has_value();
                            }
                        }
                    }
                    if (accepted)
                    {
                        if (!superseded())
                            refresh_board_readback(milliseconds(), true);
                        if (logger)
                            logger->write(base::LogLevel::Info, "tts", "event=speech_started request_id=" + std::to_string(event.request_id) + " source=" + std::string(source) + " text_bytes=" + std::to_string(text.size()));
                        bool model_logged = false;
                        const bool interrupted = wait_for_speech([&tts]
                                                                 { return tts.busy(); }, superseded,
                                                                 [this, &tts, &model_logged]
                                                                 {
                                                                     refresh_board_readback(milliseconds());
                                                                     if (model_logged || !logger)
                                                                         return;
                                                                     const auto statistics = tts.statistics();
                                                                     if (statistics.model_ready)
                                                                     {
                                                                         logger->write(base::LogLevel::Debug, "tts",
                                                                                       "model ready; backend=" + statistics.backend + " threads=" + std::to_string(options.threads));
                                                                         model_logged = true;
                                                                     }
                                                                 },
                                                                 []
                                                                 { std::this_thread::sleep_for(std::chrono::milliseconds(20)); });
                        // The gate already cancelled the engine; never cancel a newer preparation here.
                        if (interrupted)
                            mark_cancelled();
                        failure = stopping.load() ? "Speech cancelled: voice runtime stopped" : cancelled ? "late speech request superseded by newer request or runtime stopped"
                                                                                                          : tts.last_error();
                    }
                }
            }
            catch (const std::exception &exception)
            {
                failure = exception.what();
            }
            catch (...)
            {
                failure = "Unexpected speech request failure";
            }
            if (!accepted && failure.empty())
                failure = "Speech request was not accepted";
            const auto statistics = accepted ? tts.statistics() : engine::TtsStatistics{};
            if (accepted)
            {
                if (std::isfinite(statistics.synthesis_ms) && statistics.synthesis_ms >= 0.0)
                    event.tts_ms = statistics.synthesis_ms;
                out_statistics = statistics;
            }
            bool queued = false;
            {
                std::lock_guard lock(action_mutex);
                if (accepted)
                    executing_speech = false;
                // Commit the outcome against the same gate used by capture, switch and stop.
                if (superseded())
                {
                    mark_cancelled();
                    failure = stopping.load() ? "Speech cancelled: voice runtime stopped" : "late speech request superseded by newer request or runtime stopped";
                }
                for (const auto &pending : jobs)
                {
                    queued = queued || pending.assistant.has_value();
                    for (const auto &item : pending.actions)
                        queued = queued || item.kind == "speak";
                }
                std::lock_guard state_lock(state_mutex);
                view.tts_busy = queued && tts_enabled.load() && !stopping.load();
                view.tts_error = cancelled ? std::string{} : failure;
                tts_warming_up = false;
            }
            if (cancelled)
            {
                event.stop_reason = cancellation_reason == 3 ? "runtime_stopped" : cancellation_reason == 2                 ? "tts_disabled"
                                                                               : cancellation_reason == barge_cancel_reason ? "barge_started"
                                                                               : cancellation_reason == 1                   ? "capture_started"
                                                                                                                            : "request_replaced";
            }
            else if (!failure.empty())
                event.stop_reason = !accepted ? "request_rejected" : !statistics.pipeline_finish_reason.empty() && statistics.pipeline_finish_reason != "completed" ? statistics.pipeline_finish_reason
                                                                                                                                                                    : "generation_or_playback_failed";
            else
                event.stop_reason = "completed";
            speech_error = failure;
            was_cancelled = cancelled;
            return cancelled || (accepted && failure.empty());
        }

        bool assistant_request_current(std::uint64_t request, std::uint64_t session) const
        {
            return !stopping.load() && active_request_id.load() == request && assistant_session.load() == session;
        }

        bool publish_assistant_draft(const ActionJob &job, std::string_view draft)
        {
            const auto request = job.event.request_id;
            const auto session = job.assistant->session;
            std::lock_guard lock(queue_mutex);
            if (!assistant_request_current(request, session) || !board_audio)
                return false;
            std::lock_guard result_lock(board_result_mutex);
            return request > last_board_result_request_id && board_audio->send_assistant_draft(draft, [this, request, session]
                                                                                               { return assistant_request_current(request, session); });
        }

        std::shared_ptr<AssistantEarlySpeech> queue_early_assistant_speech(const ActionJob &job, std::string_view sentence)
        {
            if (!valid_speech_text(sentence))
                return {};
            std::lock_guard lock(action_mutex);
            if (!assistant_request_current(job.event.request_id, job.assistant->session) || !tts_enabled.load() ||
                jobs.size() >= 15)
                return {};
            auto progress = std::make_shared<AssistantEarlySpeech>(sentence.size());
            auto speech = assistant_job(job.event.request_id, job.assistant->session, std::string(sentence), job.event.at_ms);
            speech.speech_generation = speech_generation.load();
            speech.assistant_speech_draft = true;
            speech.assistant_early_speech = progress;
            jobs.push_back(std::move(speech));
            action_ready.notify_one();
            return progress;
        }

        void cancel_early_assistant_speech(const ActionJob &job)
        {
            std::lock_guard lock(action_mutex);
            if (!assistant_request_current(job.event.request_id, job.assistant->session))
                return;
            std::erase_if(jobs, [&](const ActionJob &queued)
                          { return queued.assistant_speech_draft && queued.event.request_id == job.event.request_id; });
            if (assistant_output && board_speech_request.load() == job.event.request_id)
            {
                speech_cancel_reason.store(4);
                speech_generation.fetch_add(1);
                speech_session.cancel("assistant_stream_failed");
                if (board_audio)
                    board_audio->cancel_playback();
                assistant_output = false;
            }
        }

        bool publish_assistant_result(const VoiceEvent &event, std::uint64_t session, const AssistantReply &reply)
        {
            const bool answered = !reply.text.empty();
            const auto &message = answered ? reply.text : reply.error;
            using Result = net::Esp32Audio::TranscriptDelivery;
            std::uint32_t choice_id = 0;
            std::string payload;
            {
                std::lock_guard lock(queue_mutex);
                if (!assistant_request_current(event.request_id, session) || !board_audio || message.empty())
                    return false;
                std::lock_guard result_lock(board_result_mutex);
                if (event.request_id <= last_board_result_request_id)
                    return false;
                assistant_choices.reset();
                last_board_result_request_id = event.request_id;
                if (!answered)
                    return board_audio->send_transcript_result(Result::NotWritten, message, "@assistant");
                if (!reply.choices.empty())
                {
                    if (++next_assistant_choice_id == 0)
                        ++next_assistant_choice_id;
                    payload = assistant_choice_payload(next_assistant_choice_id, reply);
                    if (!payload.empty())
                    {
                        choice_id = next_assistant_choice_id;
                        assistant_choices = AssistantChoices{choice_id, session, reply.choices};
                    }
                }
            }
            const auto active_session = [this, session]
            {
                return !stopping.load() && assistant_session.load() == session;
            };
            // A selection can arrive while its question's final ACK is in flight.
            // Finish this confirmation before the assistant worker begins that turn.
            const bool delivered = board_audio->send_confirmed_transcript_result(Result::Written,
                                                                                 payload.empty() ? std::string_view(message) : std::string_view(payload),
                                                                                 choice_id == 0 ? "@assistant" : "@assistant.options", active_session);
            if (!delivered && choice_id != 0)
            {
                std::lock_guard lock(queue_mutex);
                if (assistant_choices && assistant_choices->id == choice_id)
                    assistant_choices.reset();
            }
            return delivered;
        }

        static ActionJob assistant_job(std::uint64_t request, std::uint64_t session,
                                       std::string prompt, std::int64_t released_at, double asr_ms = -1.0)
        {
            ActionJob job;
            job.assistant = AssistantTurn{session, std::move(prompt)};
            job.event.at_ms = released_at;
            job.event.request_id = request;
            job.event.asr_ms = asr_ms;
            job.event.action = "assistant";
            job.queued_at_ms = milliseconds();
            return job;
        }

        bool choose_assistant_option(AssistantSelection selected)
        {
            {
                std::scoped_lock lock(action_mutex, queue_mutex);
                if (stopping.load() || !assistant_choices || assistant_choices->id != selected.id ||
                    assistant_choices->session != assistant_session.load() || selected.index >= assistant_choices->labels.size() ||
                    !gate.available || gate.phase != CaptureGate::Phase::Idle || assistant_jobs.size() >= 16)
                    return false;

                auto choice = std::move(assistant_choices->labels[selected.index]);
                const auto session = assistant_choices->session;
                assistant_choices.reset();
                const auto request = next_request_id.fetch_add(1);
                active_request_id.store(request);
                speech_cancel_reason.store(4);
                speech_generation.fetch_add(1);
                assistant.cancel();
                speech_session.cancel("assistant_choice");
                if (assistant_output && board_audio)
                    board_audio->cancel_playback();
                assistant_output = false;
                assistant_jobs.push_back(assistant_job(request, session, std::move(choice), milliseconds()));
            }
            assistant_ready.notify_one();
            return true;
        }

        void queue_assistant(Pending &item)
        {
            auto job = assistant_job(item.request_id, *item.assistant_session, clean_dictation(item.transcript.text),
                                     item.released_at, item.asr_ms);
            {
                std::lock_guard lock(action_mutex);
                if (!assistant_request_current(item.request_id, *item.assistant_session))
                    return;
                if (assistant_jobs.size() < 16)
                {
                    assistant_jobs.push_back(std::move(job));
                    assistant_ready.notify_one();
                    return;
                }
            }
            job.event.detail = "语音会话忙，请重试";
            job.event.stop_reason = "action_queue_full";
            publish_assistant_result(job.event, *item.assistant_session, {{}, job.event.detail, {}});
            record(std::move(job.event));
        }

        void complete_assistant(ActionJob &job)
        {
            {
                std::lock_guard lock(action_mutex);
                if (!stopping.load() && active_request_id.load() == job.event.request_id)
                    status(VoiceState::Stopped, ready_status);
            }
            job.event.latency_ms = static_cast<double>(milliseconds() - job.event.at_ms);
            record(std::move(job.event), &job.speech_statistics);
        }

        void execute_assistant(ActionJob &job)
        {
            const auto current = [this, &job]
            {
                return assistant_request_current(job.event.request_id, job.assistant->session);
            };
            const auto started = std::chrono::steady_clock::now();
            AssistantReply reply;
            std::shared_ptr<AssistantEarlySpeech> early_speech;
            auto last_draft = std::chrono::steady_clock::time_point{};
            bool draft_queued = false;
            const auto on_draft = [&](std::string_view draft)
            {
                if (!current())
                    return;
                const auto now = std::chrono::steady_clock::now();
                if (last_draft == std::chrono::steady_clock::time_point{} && logger)
                    logger->write(base::LogLevel::Info, "assistant", "event=first_visible_text request_id=" + std::to_string(job.event.request_id) + " latency_ms=" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count()));
                if (now - last_draft >= std::chrono::milliseconds(180))
                {
                    draft_queued = publish_assistant_draft(job, draft) || draft_queued;
                    last_draft = now;
                }
                if (draft_queued && !early_speech && tts_enabled.load())
                {
                    const auto sentence = assistant_sentence_end(draft);
                    if (sentence != 0)
                        early_speech = queue_early_assistant_speech(job, draft.substr(0, sentence));
                }
            };
            bool start = false;
            {
                std::lock_guard lock(action_mutex);
                start = current();
                if (start)
                    status(VoiceState::Starting, "voice assistant processing...");
            }
            if (start)
            {
                try
                {
                    reply = valid_speech_text(job.assistant->text)
                                ? assistant.reply(options.assistant, job.assistant->session,
                                                  job.assistant->text, current, on_draft, logger, job.event.request_id)
                                : AssistantReply{{}, "没有听清，请重试"};
                }
                catch (const std::exception &)
                {
                    reply = {{}, "voice assistant processing failed"};
                }
            }
            job.event.action_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            job.event.cancelled = !current();
            job.event.ok = job.event.cancelled || !reply.text.empty();
            job.event.stop_reason = job.event.cancelled ? "assistant_cancelled" : job.event.ok ? "completed"
                                                                                               : "assistant_unavailable";
            job.event.detail = job.event.cancelled ? "assistant conversation cancelled" : job.event.ok ? "voice session replied"
                                                                                     : reply.error;
            if (!job.event.cancelled)
            {
                const bool answered = !reply.text.empty();
                if (!answered && early_speech)
                    cancel_early_assistant_speech(job);
                const auto delivered = publish_assistant_result(job.event, job.assistant->session, reply);
                if (answered && delivered)
                {
                    archive_turn({.kind = VoiceArchiveTurn::Kind::Assistant, .request_id = job.event.request_id, .text = reply.text, .question = job.assistant->text, .choices = reply.choices});
                    if (assistant_session.load() == job.assistant->session)
                    {
                        auto context = reply.text;
                        for (const auto &choice : reply.choices)
                            context.append("\n- ").append(choice);
                        assistant.remember(job.assistant->session, job.assistant->text, context);
                    }
                    std::lock_guard lock(action_mutex);
                    if (current() && tts_enabled.load())
                    {
                        if (jobs.size() < 16)
                        {
                            job.assistant->text = std::move(reply.text);
                            job.assistant_early_speech = std::move(early_speech);
                            job.speech_generation = speech_generation.load();
                            job.queued_at_ms = milliseconds();
                            jobs.push_back(std::move(job));
                            action_ready.notify_one();
                            return;
                        }
                        job.event.detail += ", assistant speech queue full";
                    }
                }
                if (answered && !delivered)
                {
                    if (early_speech)
                        cancel_early_assistant_speech(job);
                    job.event.ok = false;
                    job.event.stop_reason = "assistant_reply_not_sent";
                    job.event.detail = "voice session reply not sent to board";
                }
            }
            complete_assistant(job);
        }

        void execute_assistant_jobs(const engine::Client &client)
        {
            using Clock = std::chrono::steady_clock;
            auto next_probe = Clock::now();
            std::optional<AssistantBackendState> previous;
            while (!stopping.load())
            {
                if (Clock::now() >= next_probe)
                {
                    const auto state = assistant.probe(options.assistant, client, options.threads, stopping, logger);
                    if (stopping.load())
                        return;
                    assistant_backend_ready.store(state == AssistantBackendState::Ready);
                    next_probe = Clock::now() + std::chrono::seconds(state == AssistantBackendState::NativeModelFailed ? 60 : 5);
                    if (state != previous && logger)
                    {
                        const char *status = "unconfigured";
                        switch (state)
                        {
                        case AssistantBackendState::Unconfigured: break;
                        case AssistantBackendState::ServiceUnavailable: status = "service_unavailable"; break;
                        case AssistantBackendState::ModelUnavailable: status = "model_unavailable"; break;
                        case AssistantBackendState::NativeModelFailed: status = "model_load_failed"; break;
                        case AssistantBackendState::Ready: status = "ready"; break;
                        }
                        const bool online = options.assistant.provider == AssistantProvider::DeepSeek;
                        const bool native = assistant_uses_native_model(options.assistant);
                        logger->write(base::LogLevel::Info, "assistant", std::string("event=backend_status provider=") +
                            (online ? "deepseek" : "local") + " status=" + status +
                            (native ? " backend=ggml_cpu" :
                             !online && options.assistant.local_server.empty() ? " port=" + std::to_string(options.assistant.port) : ""));
                    }
                    previous = state;
                }
                ActionJob job;
                {
                    std::unique_lock lock(action_mutex);
                    if (!assistant_ready.wait_until(lock, next_probe, [this]
                                                    { return stopping.load() || !assistant_jobs.empty(); }))
                        continue;
                    if (stopping.load())
                        return;
                    job = std::move(assistant_jobs.front());
                    assistant_jobs.pop_front();
                    executing_assistant = true;
                }
                job.event.queue_ms = static_cast<double>(std::max<std::int64_t>(0, milliseconds() - job.queued_at_ms));
                execute_assistant(job);
                std::lock_guard lock(action_mutex);
                executing_assistant = false;
            }
        }

        void execute_assistant_speech(ActionJob &job, engine::TtsSession &tts)
        {
            const auto &early = job.assistant_early_speech;
            auto text = std::string_view(job.assistant->text);
            if (!job.assistant_speech_draft && early && early->finished && early->prefix_bytes <= text.size())
            {
                text.remove_prefix(early->prefix_bytes);
                if (!valid_speech_text(text))
                {
                    job.event.tts_ms = early->tts_ms;
                    job.speech_statistics = early->statistics;
                    complete_assistant(job);
                    return;
                }
            }
            std::string error;
            bool cancelled = false;
            const auto result = perform_speech(tts, text, job.assistant_speech_draft ? "assistant_stream" : "assistant", job.speech_generation,
                                               error, cancelled, job.event, job.speech_statistics, job.assistant->session);
            if (job.assistant_speech_draft)
            {
                early->finished = result && !cancelled;
                early->tts_ms = job.event.tts_ms;
                early->statistics = std::move(job.speech_statistics);
                return;
            }
            if (cancelled)
                job.event.detail += ", speech cancelled";
            else if (!result)
                job.event.detail += ", speech unavailable: " + error;
            job.event.stop_reason = "completed";
            complete_assistant(job);
        }

        void execute_jobs(engine::TtsSession &tts)
        {
            std::uint64_t observed_idle_unloads = 0;
            while (!stopping.load())
            {
                ActionJob job;
                {
                    std::unique_lock lock(action_mutex);
                    action_ready.wait_for(lock, std::chrono::seconds(1), [this]
                                          { return stopping.load() || !jobs.empty(); });
                    if (stopping.load())
                        break;
                    if (jobs.empty())
                    {
                        lock.unlock();
                        const auto statistics = tts.statistics();
                        if (statistics.idle_unloads != observed_idle_unloads)
                        {
                            observed_idle_unloads = statistics.idle_unloads;
                            if (logger)
                                logger->write(base::LogLevel::Info, "tts", "idle model released; count=" + std::to_string(statistics.idle_unloads) + " idle_timeout_seconds=" + std::to_string(statistics.idle_timeout_seconds) + " model_ready=" + (statistics.model_ready ? "1" : "0") + " cache_entries=" + std::to_string(statistics.cache_entries) + " cache_bytes=" + std::to_string(statistics.cache_bytes));
                        }
                        continue;
                    }
                    job = std::move(jobs.front());
                    jobs.pop_front();
                    executing_job = true;
                }
                const auto action_started = std::chrono::steady_clock::now();
                const auto waited = job.queued_at_ms > 0 ? static_cast<double>(std::max<std::int64_t>(0, milliseconds() - job.queued_at_ms)) : -1.0;
                job.event.queue_ms = job.assistant ? std::max(0.0, job.event.queue_ms) + waited : waited;
                if (job.assistant)
                {
                    execute_assistant_speech(job, tts);
                    std::lock_guard lock(action_mutex);
                    executing_job = false;
                    continue;
                }
                action::Context context;
                action::InsertResult inserted;
                action::InsertResult input_totals;
                std::size_t input_attempts = 0;
                std::string routing = "auto";
                std::string speech_error;
                bool speech_cancelled = false;
                context.insert_text = [this, &inserted, &routing, &job, &input_totals, &input_attempts](std::string_view text)
                {
                    const auto scope = options.allow_wechat_input
                        ? (options.allow_terminal_input ? action::InputScope::FocusedEditOrTerminalOrWeChat : action::InputScope::FocusedEditOrWeChat)
                        : (options.allow_terminal_input ? action::InputScope::FocusedEditOrTerminal : action::InputScope::FocusedEdit);
                    const auto input_started = milliseconds();
                    inserted = text_input.insert(text, job.target, routing, scope);
                    if (logger && job.event.at_ms > 0)
                    {
                        const auto before_input = input_started - job.event.at_ms;
                        const double delivery_after_release = inserted.delivery_ms >= 0.0
                            ? static_cast<double>(before_input) + inserted.delivery_ms : -1.0;
                        logger->write(base::LogLevel::Info, "voice",
                                      "event=editor_input_timing request_id=" + std::to_string(job.event.request_id) +
                                          " release_to_delivery_ms=" + std::to_string(delivery_after_release) +
                                          " release_to_completion_ms=" + std::to_string(milliseconds() - job.event.at_ms) +
                                          " outcome=" + std::string(action::input_delivery_name(inserted.delivery)));
                    }
                    if (inserted.delivery == action::InputDelivery::Mismatch)
                        inserted.ok = false;
                    accumulate_input_result(input_totals, inserted, input_attempts);
                    ++input_attempts;
                    job.event.input_delivery = action::input_delivery_name(input_totals.delivery);
                    return inserted.ok;
                };
                context.speak = [this, &tts, &job, &speech_error, &speech_cancelled](std::string_view text)
                {
                    job.event.speech_text = text;
                    return perform_speech(tts, text, job.automatic_readback ? std::string_view("asr_final") : std::string_view(job.event.rule), job.speech_generation, speech_error, speech_cancelled,
                                          job.event, job.speech_statistics);
                };
                job.event.ok = true;
                if (job.automatic_readback)
                    job.event.detail = "ESP32-S3 readback";
                else
                    job.event.detail = job.target.process + " (PID " + std::to_string(job.target.pid) + ")";
                for (const action::Action &item : job.actions)
                {
                    if (stopping.load())
                    {
                        job.event.ok = true;
                        job.event.cancelled = true;
                        job.event.stop_reason = "runtime_stopped";
                        job.event.detail += "; cancelled";
                        break;
                    }
                    if (item.kind == "key" || item.kind == "text")
                    {
                        const auto deadline = milliseconds() + 1500;
                        while (!stopping.load() && milliseconds() < deadline &&
                               ((GetAsyncKeyState(VK_CONTROL) & 0x8000) ||
                                (GetAsyncKeyState(VK_MENU) & 0x8000) ||
                                (GetAsyncKeyState(VK_SHIFT) & 0x8000) ||
                                (GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)))
                            std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        const bool stopped = stopping.load();
                        if (stopped || milliseconds() >= deadline || GetForegroundWindow() != job.window ||
                            action::foreground_target().pid != job.target.pid)
                        {
                            job.event.action = item.kind;
                            job.event.cancelled = stopped;
                            job.event.ok = job.event.cancelled;
                            job.event.stop_reason = stopped ? "runtime_stopped" : "target_or_modifiers_changed";
                            job.event.detail += "; foreground changed or modifiers held; action cancelled";
                            break;
                        }
                    }
                    action::Result result;
                    if (item.kind == "text")
                    {
                        const auto target = item.params.find("target");
                        routing = target == item.params.end() ? "auto" : target->second;
                    }
                    result = action::execute(item, context);
                    if (item.kind == "text")
                    {
                        result.detail = inserted.detail;
                        switch (inserted.path)
                        {
                        case action::InputPath::UiaValue:
                            result.via = "uia:value";
                            break;
                        case action::InputPath::UiaLegacy:
                            result.via = "uia:legacy";
                            break;
                        case action::InputPath::SendInput:
                            result.via = "sendinput";
                            break;
                        default:
                            result.via = "none";
                            break;
                        }
                    }
                    if (item.kind == "speak")
                    {
                        job.event.cancelled = job.event.cancelled || speech_cancelled;
                        if (result.ok)
                            result.detail = speech_error.empty() ? "speech completed" : speech_error;
                        else if (!speech_error.empty())
                            result.detail = speech_error;
                    }
                    if (item.kind == "text" && result.ok && job.event.text_ready_ms < 0)
                    {
                        job.event.text_ready_ms = static_cast<double>(milliseconds() - job.event.at_ms);
                    }
                    if (item.kind == "speak" && job.event.speech_end_ms < 0)
                    {
                        // With the board as the sink this is "reply audio handed to the
                        // player thread": the real-time pacing happens there, not here.
                        job.event.speech_end_ms = static_cast<double>(milliseconds() - job.event.at_ms);
                    }
                    if (!job.event.action.empty())
                        job.event.action += " -> ";
                    job.event.action += item.kind;
                    job.event.detail += "; " + result.via + ": " + result.detail;
                    if (!result.ok)
                    {
                        job.event.cancelled = false;
                        job.event.skipped = false;
                        job.event.ok = false;
                        if (item.kind != "speak" || job.event.stop_reason.empty() || job.event.stop_reason == "completed")
                            job.event.stop_reason = "action_failed";
                        break;
                    }
                }
                job.event.action_ms = std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - action_started)
                                          .count();
                if (job.event.stop_reason.empty())
                    job.event.stop_reason = "completed";
                job.event.latency_ms = static_cast<double>(milliseconds() - job.event.at_ms);
                if (job.fallback_dictation)
                    publish_board_result(job.event, input_totals.delivery,
                                         input_attempts ? std::string_view(job.target.process) : std::string_view{});
                else if (input_attempts)
                    archive_transcript(job.event, input_totals.delivery, job.target.process);
                record(std::move(job.event), &job.speech_statistics, input_attempts ? &input_totals : nullptr, input_attempts);
                std::lock_guard lock(action_mutex);
                executing_job = false;
            }
        }

        void log_frontend(const char *phase, const engine::AudioPreprocessorStatistics &statistics,
                          std::size_t raw_frames, const std::string &fallback_reason = {})
        {
            if (!logger)
                return;
            using util::json::Value;
            logger->write(std::string_view(phase) == "fallback" ? base::LogLevel::Warning : base::LogLevel::Info, "audio",
                          "event=audio_frontend " + util::json::stringify(Value(Value::Object{
                                                        {"phase", Value(phase)}, {"request_id", Value(static_cast<double>(statistics.request_id))}, {"ready", Value(statistics.ready)}, {"vad_enabled", Value(statistics.vad_enabled)}, {"cpu_threads", Value(1.0)}, {"finished", Value(statistics.finished)}, {"failed", Value(statistics.failed)}, {"raw_fallback", Value(statistics.raw_fallback)}, {"fallback_reason", Value(fallback_reason)}, {"raw_frames", Value(static_cast<double>(raw_frames))}, {"input_frames", Value(static_cast<double>(statistics.input_frames))}, {"output_frames", Value(static_cast<double>(statistics.output_frames))}, {"pending_frames", Value(static_cast<double>(statistics.pending_frames))}, {"vad_chunks", Value(static_cast<double>(statistics.vad_chunks))}, {"voiced_chunks", Value(static_cast<double>(statistics.voiced_chunks))}, {"uncertain_chunks", Value(static_cast<double>(statistics.uncertain_chunks))}, {"voiced_frames", Value(static_cast<double>(statistics.voiced_frames))}, {"speech_seen", Value(statistics.speech_seen)}, {"speech_active", Value(statistics.speech_active)}, {"latest_vad_probability", detail::history_number(statistics.latest_vad_probability)}, {"max_vad_probability", detail::history_number(statistics.max_vad_probability)}, {"vad_ms", detail::history_number(statistics.vad_ms)}, {"wall_ms", detail::history_number(statistics.wall_ms)}})));
        }

        bool finish_with_target_speaker(TargetSpeakerState &target, engine::AsrSession &asr,
                                        const Recording &completed, engine::Transcript &final, std::string &error,
                                        std::optional<AudioSample> &sample, bool append_sample = false)
        {
            const auto &config = options.target_speaker;
            const auto started = milliseconds();
            std::array<std::vector<float>, 2> tracks;
            std::array<std::optional<float>, 2> scores;
            const char *decision = "original";
            const char *reason = "uncertain";
            std::string detail;
            std::int64_t setup_ms = 0;
            std::int64_t separation_ms = 0;
            std::int64_t scoring_ms = 0;
            const auto cancelled = [&]
            {
                if (stopping.load()) return true;
                std::lock_guard lock(queue_mutex);
                return recording.request_id != completed.request_id || recording.discard != Recording::Discard::None;
            };
            const auto choose = [&]() -> std::optional<std::size_t>
            {
                const auto original = asr.pending_audio();
                if (original.size() < engine::kSpeakerMinimumFrames)
                {
                    reason = "clip_too_short";
                    return std::nullopt;
                }
                if (original.size() > engine::kTargetSpeakerMaximumFrames)
                {
                    reason = "clip_too_long";
                    return std::nullopt;
                }
                const auto setup_started = milliseconds();
                engine::SpeakerProfile profile;
                const auto path = engine::default_whisper_speaker_profile_path(&detail);
                // The encrypted profile can be re-enrolled or deleted while Voice is running.
                if (path.empty() ||
                    (!target.extractor.ready() && !open_speaker_extractor(target.extractor, detail)) ||
                    !load_matching_speaker_profile(path, target.extractor, profile, detail))
                {
                    setup_ms = milliseconds() - setup_started;
                    reason = "whisper_profile_unavailable";
                    return std::nullopt;
                }
                if (cancelled()) return std::nullopt;
                const bool ready = target.separator.ready() || target.separator.open(
                    target.client, config.separator_model, target.backend, target.threads, &detail);
                setup_ms = milliseconds() - setup_started;
                if (!ready)
                {
                    reason = "separator_unavailable";
                    return std::nullopt;
                }
                const auto separation_started = milliseconds();
                const bool separated = !cancelled() && target.separator.separate(original, tracks, &detail);
                separation_ms = milliseconds() - separation_started;
                if (!separated)
                {
                    reason = "separation_failed";
                    return std::nullopt;
                }
                const auto scoring_started = milliseconds();
                for (std::size_t index = 0; index < tracks.size() && !cancelled(); ++index)
                {
                    std::vector<float> embedding;
                    if (!target.extractor.run(speaker_trimmed_pcm(tracks[index]), embedding, &detail))
                        break;
                    scores[index] = speaker_similarity(profile.embedding, embedding);
                }
                scoring_ms = milliseconds() - scoring_started;
                if (!scores[0] || !scores[1])
                {
                    reason = "embedding_unavailable";
                    return std::nullopt;
                }
                return select_target_track({*scores[0], *scores[1]}, *config.min_score, *config.min_margin);
            };

            const auto selected = cancelled() ? std::nullopt : choose();
            bool recognized = false;
            const auto decode_started = milliseconds();
            if (selected && !cancelled())
            {
                recognized = asr.try_finish_alternate(tracks[*selected], final, &detail, [&](std::string_view text)
                                                      { return !cancelled() && valid_speech_text(text) && has_dictation_content(text); });
                if (recognized)
                {
                    decision = "target";
                    snapshot_asr_sample(sample, tracks[*selected], append_sample);
                }
                reason = recognized ? "accepted" : "target_decode_failed";
            }
            if (!recognized && !cancelled())
            {
                snapshot_asr_sample(sample, asr.pending_audio(), append_sample);
                recognized = finish_recording(asr, completed, final, &error);
            }
            if (cancelled())
            {
                decision = "cancelled";
                reason = "recording_cancelled";
                recognized = false;
            }

            if (logger)
            {
                const auto score = [](std::optional<float> value) { return value ? std::to_string(*value) : "N/A"; };
                const auto backend = target.separator.backend();
                logger->write(recognized ? base::LogLevel::Info : base::LogLevel::Warning, "asr",
                              "event=target_speaker_final request_id=" + std::to_string(completed.request_id) +
                                  " decision=" + decision + " reason=" + reason +
                                  " backend=" + std::string(backend.empty() ? "N/A" : backend) +
                                  " score_1=" + score(scores[0]) + " score_2=" + score(scores[1]) +
                                  " setup_ms=" + std::to_string(setup_ms) +
                                  " separator_ms=" + std::to_string(separation_ms) + " scoring_ms=" + std::to_string(scoring_ms) +
                                  " target_and_retry_ms=" + std::to_string(selected ? milliseconds() - decode_started : 0) +
                                  " final_stage_ms=" + std::to_string(milliseconds() - started) +
                                  " recognized=" + (recognized ? "1" : "0"));
            }
            return recognized;
        }

        void consume_recording(engine::AsrSession &asr, engine::AudioPreprocessor &frontend,
                               std::vector<float> &chunk,
                               const capture::PlaybackReference *echo_reference, TargetSpeakerState *target_speaker)
        {
            std::string error;
            const auto request_id = active_request_id.load();
            PreviewPublicationTiming publication_timing;
            std::optional<PreviewPublication::DecodeTiming> preview_decode;
            std::size_t preview_backlog_deferrals = 0;
            const std::function<bool()> may_start_preview = [&]
            {
                std::lock_guard lock(queue_mutex);
                if (stopping.load() || recording.request_id != request_id || recording.discard != Recording::Discard::None ||
                    !recording_allows_preview(recording, gate, accepting.load()))
                    return false;
                if (defer_board_preview(recording, ring.queued))
                {
                    ++preview_backlog_deferrals;
                    return false;
                }
                preview_decode = PreviewPublication::DecodeTiming{recording.started_at_ms, milliseconds(), ring.queued};
                recording.preview_started = true;
                return true;
            };
            bool recognized = asr.begin(&error, request_id);
            auto frontend_statistics = frontend.statistics();
            bool using_frontend = frontend.ready() && frontend_statistics.vad_enabled;
            std::string fallback_reason;
            if (!frontend.ready() && options.vad_enabled)
            {
                frontend_statistics.raw_fallback = true;
                fallback_reason = "startup_unavailable";
            }
            if (using_frontend)
            {
                std::string detail;
                if (!frontend.begin(request_id, &detail))
                {
                    using_frontend = false;
                    fallback_reason = std::move(detail);
                }
                frontend_statistics = frontend.statistics();
                frontend_statistics.raw_fallback = !using_frontend;
            }
            frontend_statistics.request_id = request_id;
            std::optional<std::uint32_t> board_capture_id;
            if (board_audio)
            {
                std::lock_guard lock(queue_mutex);
                board_capture_id = recording.board_vad_id;
            }
            auto board_speech = board_capture_id && options.vad_enabled ? AutomaticBoardSpeech::Unconfirmed : AutomaticBoardSpeech::NotRequired;
            const auto hud_vad_available = [&]
            {
                return using_frontend && host_vad_available(frontend_statistics);
            };
            std::int64_t host_speech_at_ms = 0;
            const auto confirm_hud_speech = [&]
            {
                if (board_speech == AutomaticBoardSpeech::Unconfirmed && has_confirmed_host_speech(frontend_statistics))
                    board_speech = AutomaticBoardSpeech::Confirmed;
                if (!host_vad_available(frontend_statistics) || !frontend_statistics.speech_seen ||
                    board_speech == AutomaticBoardSpeech::Unconfirmed)
                    return;
                std::lock_guard lock(queue_mutex);
                if (recording.request_id == request_id)
                {
                    if (host_speech_at_ms == 0)
                        host_speech_at_ms = milliseconds();
                    recording.hud_speech_confirmed = true;
                }
            };
            std::size_t raw_frames = 0;
            struct Summary
            {
                Impl &runtime;
                engine::AudioPreprocessorStatistics &statistics;
                std::size_t &frames;
                std::string &reason;
                ~Summary()
                {
                    try
                    {
                        runtime.log_frontend("end", statistics, frames, reason);
                    }
                    catch (...)
                    {
                    }
                }
            } summary{*this, frontend_statistics, raw_frames, fallback_reason};
            log_frontend("start", frontend_statistics, 0, fallback_reason);
            constexpr std::size_t samples_per_second = 16000;
            std::vector<float> raw;
            raw.reserve(static_cast<std::size_t>(options.maximum_audio_seconds) * samples_per_second);
            auto sent_emotion = VoiceEmotion::Unknown;
            std::int64_t emotion_sent_at = 0;
            std::int64_t next_emotion_at = 0;
            const auto send_emotion = [&](VoiceEmotion emotion, bool final)
            {
                const auto now = milliseconds();
                if (emotion == sent_emotion && (emotion == VoiceEmotion::Unknown || now - emotion_sent_at < 2000) && !final)
                    return;
                if (board_audio->set_voice_emotion(*board_capture_id, static_cast<std::uint8_t>(emotion)))
                {
                    sent_emotion = emotion;
                    emotion_sent_at = now;
                }
            };
            std::vector<float> processed;
            double previous_preview_ms = 0.0;
            double previous_refine_ms = 0.0;
            std::size_t previous_preview_count = 0;
            const auto save_statistics = [&]
            {
                const auto statistics = asr.statistics();
                previous_preview_ms += statistics.preview_ms;
                previous_preview_count += statistics.preview_count;
                previous_refine_ms += statistics.refine_ms;
            };
            const auto recognition_statistics = [&]
            {
                auto statistics = asr.statistics();
                statistics.preview_ms += previous_preview_ms;
                statistics.refine_ms += previous_refine_ms;
                statistics.preview_count += previous_preview_count;
                return statistics;
            };
            // Recover the cumulative ASR prefix if VAD or a replay failed.
            const auto fallback_to_raw = [&](const std::string &reason, bool preserve_draft = false)
            {
                fallback_reason = reason;
                frontend_statistics = frontend.statistics();
                frontend_statistics.raw_fallback = true;
                using_frontend = false;
                processed.clear();
                save_statistics();
                const bool replayed = replay_recording_audio(asr, raw, chunk.size(), request_id, &error,
                                                             [this]
                                                             { return stopping.load(); });
                if (!preserve_draft)
                {
                    std::lock_guard lock(queue_mutex);
                    recording.dictation_preview = {};
                    std::lock_guard state_lock(state_mutex);
                    view.last_transcript.clear();
                    view.partial_revision = 0;
                    view.transcript_final = false;
                }
                log_frontend("fallback", frontend_statistics, raw_frames, fallback_reason);
                return replayed;
            };
            bool discarded = false;
            bool preparation_requested = false;
            const auto prepare_readout = [&](std::span<const engine::Transcript> events, bool host_speech_confirmed)
            {
                if (preparation_requested || !tts_enabled.load())
                    return;
                bool accepted = false;
                {
                    // The loader runs on the TTS worker. Serialize only the request with cancellation.
                    std::scoped_lock lock(action_mutex, queue_mutex);
                    if (stopping.load() || recording.request_id != request_id ||
                        (recording.assistant_session && !assistant_request_current(request_id, *recording.assistant_session)) ||
                        !recording_allows_tts_preparation(recording, gate, accepting.load(), tts_enabled.load(),
                                                          preparation_requested, events, host_speech_confirmed))
                        return;
                    preparation_requested = true;
                    accepted = speech_session.prepare(request_id);
                }
                if (logger)
                    logger->write(base::LogLevel::Info, "tts", "event=prepare_requested request_id=" + std::to_string(request_id) +
                                  " source=" + (host_speech_confirmed ? "host_vad" : "asr_preview") +
                                  " accepted=" + (accepted ? "1" : "0"));
            };
            while (recognized && !stopping.load())
            {
                std::size_t frames = 0;
                bool allow_preview = true;
                bool board_signal = false;
                std::int64_t started_at_ms = 0;
                {
                    std::unique_lock lock(queue_mutex);
                    // Keep startup batches short until speech and the first draft can be shown.
                    const bool waiting_for_wave = recording.live_target.native_window &&
                                                  hud_vad_available() && !recording.hud_speech_confirmed && raw_frames < samples_per_second / 2;
                    const bool waiting_for_board_draft = board_capture_id && recording.live_target.native_window &&
                                                         !recording.assistant_session && raw_frames < 2 * samples_per_second &&
                                                         recording.dictation_preview.latest().empty();
                    const auto read_size = waiting_for_wave || waiting_for_board_draft
                                               ? std::min<std::size_t>(chunk.size(), kMinimumBoardVoicedFrames)
                                               : chunk.size();
                    queue_ready.wait(lock, [this, read_size]
                                     { return stopping.load() || recording.discard != Recording::Discard::None || recording.ended ||
                                              ring.next_chunk(read_size, false) != 0; });
                    if (stopping.load())
                        break;
                    if (recording.discard != Recording::Discard::None)
                    {
                        discarded = true;
                        break;
                    }
                    frames = ring.pop(chunk.data(), ring.next_chunk(read_size, recording.ended));
                    allow_preview = !recording.assistant_session && recording_allows_preview(recording, gate, accepting.load());
                    board_signal = recording_has_board_speech(recording);
                    started_at_ms = recording.started_at_ms;
                    if (frames == 0 && recording.ended)
                        break;
                }
                if (frames == 0)
                    continue;
                raw_frames += frames;
                raw.insert(raw.end(), chunk.data(), chunk.data() + frames);
                if (board_capture_id && board_signal && raw.size() >= samples_per_second && !stopping.load())
                {
                    const auto now = milliseconds();
                    if (now >= next_emotion_at)
                    {
                        next_emotion_at = now + 750;
                        // Update the face before synchronous inference. ASR previews
                        // contain the whole utterance and can have stale emotion cues.
                        const auto recent = std::span<const float>(raw).last(std::min(raw.size(), 2 * samples_per_second));
                        const auto emotion = estimate_voice_emotion({}, recent);
                        if (emotion != VoiceEmotion::Unknown)
                            send_emotion(emotion, false);
                    }
                }
                std::vector<engine::Transcript> events;
                preview_decode.reset();
                if (using_frontend)
                {
                    std::string detail;
                    const auto previous_voiced_chunks = frontend_statistics.voiced_chunks;
                    if (!frontend.push(chunk.data(), frames, processed, &detail))
                        recognized = fallback_to_raw(detail);
                    else
                    {
                        frontend_statistics = frontend.statistics();
                        confirm_hud_speech();
                        if (board_speech == AutomaticBoardSpeech::Confirmed)
                            prepare_readout({}, true);
                        // A board onset opens capture. Host VAD confirms speech before publishing a draft.
                        allow_preview = allow_preview && board_speech != AutomaticBoardSpeech::Unconfirmed &&
                                        (!frontend_statistics.vad_enabled ||
                                         frontend_statistics.speech_active || frontend_statistics.voiced_chunks > previous_voiced_chunks);
                        recognized = processed.empty() ||
                                     asr.push(processed.data(), processed.size(), events, &error, allow_preview, may_start_preview);
                    }
                }
                else
                    recognized = asr.push(chunk.data(), frames, events, &error,
                                          allow_preview && board_speech != AutomaticBoardSpeech::Unconfirmed, may_start_preview);
                if (preview_decode)
                    preview_decode->finished_ms = milliseconds();
                const auto statistics = recognition_statistics();
                update_statistics(statistics);
                auto hud_preview = recognized && !events.empty() ? std::optional(clean_dictation(events.back().text)) : std::nullopt;
                std::optional<DictationRevision> dictation_delta;
                bool publish = false;
                {
                    std::lock_guard lock(queue_mutex);
                    const bool same_recording = recording.request_id == request_id;
                    publish = same_recording && recording.discard == Recording::Discard::None &&
                              !stopping.load() && recording_allows_preview(recording, gate, accepting.load());
                    if (preview_decode && same_recording)
                        preview_decode->released_ms = recording.released_at;
                    if (publish && hud_preview)
                    {
                        dictation_delta = recording.dictation_preview.publish(std::move(*hud_preview));
                        if (!hud_vad_available() && !recording.dictation_preview.latest().empty())
                            recording.hud_speech_confirmed = true;
                    }
                }
                if (recognized && publish)
                {
                    // The final speech gate uses the latest result, even when the HUD retains older text.
                    std::lock_guard lock(state_mutex);
                    for (const auto &event : events)
                        apply_preview(view, event);
                }
                if (recognized && publish && !events.empty())
                    prepare_readout(events, false);
                PreviewPublication publication;
                if (!events.empty())
                    publication = publication_timing.observe(events.back(), recognized && dictation_delta.has_value(),
                                                             started_at_ms, milliseconds());
                publication.dictation_revision = dictation_delta;
                publication.decode = preview_decode;
                const bool preview_attempted = preview_decode.has_value() || !events.empty();
                const char *stage = !preview_attempted ? "chunk consumed;"
                                    : events.empty() ? "preview produced no result;"
                                    : publish && recognized && !dictation_delta ? "preview retained;"
                                    : publish && recognized ? "preview replaced;" : "preview discarded;";
                log_statistics(stage,
                               statistics,
                               preview_attempted ? base::LogLevel::Info : base::LogLevel::Debug,
                               preview_attempted ? &publication : nullptr);
            }
            if (stopping.load())
            {
                asr.reset();
                return;
            }
            if (recognized && !discarded && using_frontend)
            {
                std::string detail;
                if (!frontend.finish(processed, &detail))
                    recognized = fallback_to_raw(detail);
                else
                {
                    frontend_statistics = frontend.statistics();
                    confirm_hud_speech();
                    std::vector<engine::Transcript> ignored;
                    recognized = processed.empty() || asr.push(processed.data(), processed.size(), ignored, &error, false);
                }
                update_statistics(recognition_statistics());
            }
            if (!recognized || discarded)
            {
                accepting.store(false);
                {
                    std::lock_guard lock(queue_mutex);
                    if (!recognized && recording.discard == Recording::Discard::None)
                        recording.discard = Recording::Discard::Inference;
                    gate.stop_requested = true;
                }
                capture_ready.notify_one();
                asr.reset();
                std::unique_lock lock(queue_mutex);
                queue_ready.wait(lock, [this]
                                 { return stopping.load() || recording.ended; });
                if (stopping.load())
                    return;
                const Recording completed = recording;
                const auto sample = take_audio_sample_locked(completed);
                const auto reason = recording.discard;
                const auto cancelled = board_discard_detail(reason);
                speech_session.defer_idle_unload(0);
                recording = {};
                ring.clear(false);
                {
                    std::lock_guard state_lock(state_mutex);
                    view.last_transcript.clear();
                    view.transcript_final = true;
                    view.awaiting_release = false;
                }
                status(cancelled.empty() ? VoiceState::Error : VoiceState::Stopped,
                       !cancelled.empty() ? std::string(cancelled) : reason == Recording::Discard::Overrun ? "Microphone off. Audio ring overrun; utterance discarded. Restart recording."
                                                                                                           : "Microphone off. Transcription failed: " + error);
                gate.finish();
                lock.unlock();
                save_audio_sample(completed, sample, raw, recording_discard_reason(reason));
                if (completed.request_id != 0)
                    record(recording_terminal_event(completed, recording_discard_reason(reason),
                                                    !cancelled.empty() ? std::string(cancelled) : reason == Recording::Discard::Overrun ? "录音处理未能跟上，本次声音已丢弃，请重新录音。"
                                                                                                                                        : "本次语音未能完成转写，请重新录音。",
                                                    !cancelled.empty()));
                return;
            }
            Recording completed;
            std::optional<AudioSample> capture_sample;
            {
                std::lock_guard lock(queue_mutex);
                completed = recording;
                capture_sample = take_audio_sample_locked(completed);
            }
            using Archive = net::Esp32Audio::CaptureArchiveResult;
            auto archive = Archive::Unsupported;
            bool incomplete_archive = false;
            struct ArchiveWindow
            {
                std::span<const float> pcm;
                engine::AudioPreprocessorStatistics vad;
            };
            std::vector<ArchiveWindow> archive_windows;
            if (board_audio && board_capture_id && options.audio_source.use_quic &&
                !options.echo_cancel && completed.discard == Recording::Discard::None)
            {
                const auto link = board_audio->capture_statistics(board_capture_id);
                const auto limit = static_cast<std::size_t>(options.maximum_audio_seconds) * 16000;
                const auto policy = link ? quic_archive_policy(*link, limit) : QuicArchivePolicy{false, true};
                const auto archive_started = milliseconds();
                std::vector<float> recovered;
                const auto recovery = board_audio->recover_quic_capture(*board_capture_id, std::chrono::seconds(5),
                                                                        recovered, policy.recover_tail);
                archive = recovery.result;
                std::int64_t recovered_vad_ms = -1;
                incomplete_archive = archive != Archive::NotNeeded && archive != Archive::Unsupported &&
                    archive != Archive::Recovered && policy.incomplete_without_archive;
                if (archive == Archive::Recovered)
                {
                    raw = std::move(recovered);
                    for (std::span<const float> remaining(raw); !remaining.empty();)
                    {
                        const auto size = archive_window_boundary(remaining, limit);
                        archive_windows.push_back({remaining.first(size), {}});
                        remaining = remaining.subspan(size);
                    }
                    completed.frames = completed.total_samples = raw.size();
                    completed.peak = 0.0f;
                    completed.total_sum_squares = 0.0;
                    for (const auto sample : raw)
                    {
                        completed.peak = std::max(completed.peak, std::abs(sample));
                        completed.total_sum_squares += static_cast<double>(sample) * sample;
                    }
                    // A live VAD result based on concealed audio can't authorize an
                    // archived utterance. Classify the recovered source by model window.
                    if (using_frontend)
                    {
                        const auto vad_started = milliseconds();
                        engine::AudioPreprocessorStatistics recovered_vad;
                        recovered_vad.ready = recovered_vad.vad_enabled = recovered_vad.finished = true;
                        recovered_vad.request_id = request_id;
                        bool classified = true;
                        for (auto &window : archive_windows)
                        {
                            classified = !stopping.load() && frontend.begin(request_id, &error);
                            for (std::size_t offset = 0; classified && offset < window.pcm.size(); offset += chunk.size())
                                classified = frontend.push(window.pcm.data() + offset,
                                    std::min(chunk.size(), window.pcm.size() - offset), processed, &error);
                            if (!classified || !frontend.finish(processed, &error))
                            {
                                classified = false;
                                break;
                            }
                            window.vad = frontend.statistics();
                            const auto &part = window.vad;
                            recovered_vad.input_frames += part.input_frames;
                            recovered_vad.output_frames += part.output_frames;
                            recovered_vad.voiced_frames += part.voiced_frames;
                            recovered_vad.uncertain_chunks += part.uncertain_chunks;
                            recovered_vad.vad_chunks += part.vad_chunks;
                            recovered_vad.speech_seen |= part.speech_seen;
                            recovered_vad.max_vad_probability = std::max(recovered_vad.max_vad_probability,
                                                                         part.max_vad_probability);
                        }
                        board_speech = AutomaticBoardSpeech::Unconfirmed;
                        if (classified)
                        {
                            frontend_statistics = recovered_vad;
                            board_speech = has_confirmed_host_speech(recovered_vad)
                                ? AutomaticBoardSpeech::Confirmed : AutomaticBoardSpeech::Unconfirmed;
                        }
                        else
                        {
                            frontend_statistics = {};
                            fallback_reason = error;
                        }
                        recovered_vad_ms = milliseconds() - vad_started;
                    }
                }
                if (logger && archive != Archive::NotNeeded && archive != Archive::Unsupported)
                {
                    const char *outcome = archive == Archive::Recovered ? "recovered" :
                        archive == Archive::TimedOut ? "timed_out" : archive == Archive::Interrupted ? "interrupted" :
                        archive == Archive::SendFailed ? "send_failed" : "invalid";
                    const auto directional = options.audio_source.directional_mix
                        ? " archive_directional_mix_blocks=" + std::to_string(recovery.archive_directional_mix_blocks)
                        : std::string{};
                    logger->write(archive == Archive::Recovered ? base::LogLevel::Info : base::LogLevel::Warning, "asr",
                                  "event=quic_archive_final request_id=" + std::to_string(request_id) + " transport=wifi_quic" +
                                      " capture_id=" + std::to_string(*board_capture_id) + " outcome=" + outcome +
                                      " archive_reason=" + std::string(recovery.reason) +
                                      " archive_limit_frames=" + std::to_string(recovery.archive_limit_frames) +
                                      " wait_and_prepare_ms=" + std::to_string(milliseconds() - archive_started) +
                                      " source_frames=" + std::to_string(recovery.source_frames) +
                                      " live_missing=" + std::to_string(recovery.live_missing) +
                                      " live_unrecovered=" + std::to_string(recovery.live_unrecovered) +
                                      " archive_frames_requested=" + std::to_string(recovery.archive_frames_requested) +
                                      " archive_frames_restored=" + std::to_string(recovery.archive_frames_restored) +
                                      " archive_live_replay_frames_reused=" + std::to_string(recovery.archive_live_replay_frames_reused) +
                                      " archive_wait_us=" + std::to_string(recovery.archive_wait_us) +
                                      " archive_decode_us=" + std::to_string(recovery.archive_decode_us) +
                                      " recovered_vad_ms=" + std::to_string(recovered_vad_ms) +
                                      " windows=" + std::to_string(archive_windows.size()) + directional);
                }
            }
            if (echo_reference && !stopping.load())
                observe_playback_echo(*echo_reference, completed, raw);
            AudioGateDecision audio_decision;
            float minimum_asr_gain = 1.0f;
            float recheck_gain = 1.0f;
            if (board_speech == AutomaticBoardSpeech::Unconfirmed && raw.size() == completed.frames && archive_windows.size() <= 1)
                recheck_gain = quiet_board_speech_recheck_gain(completed, frontend_statistics);
            if (recheck_gain > 1.01f)
            {
                std::string recheck_error;
                bool rescored = frontend.begin(request_id, &recheck_error);
                for (std::size_t offset = 0; rescored && offset < raw.size() && !stopping.load(); offset += chunk.size())
                {
                    const auto frames = std::min(chunk.size(), raw.size() - offset);
                    const auto samples = std::span<const float>(raw).subspan(offset, frames);
                    std::transform(samples.begin(), samples.end(), chunk.begin(),
                                   [recheck_gain](float sample) { return sample * recheck_gain; });
                    rescored = frontend.push(chunk.data(), frames, processed, &recheck_error);
                }
                rescored = rescored && !stopping.load() && frontend.finish(processed, &recheck_error);
                if (stopping.load())
                {
                    asr.reset();
                    return;
                }
                const auto rechecked = frontend.statistics();
                const bool confirmed = rescored && has_confirmed_quiet_board_speech(rechecked);
                if (confirmed)
                {
                    board_speech = AutomaticBoardSpeech::Confirmed;
                    minimum_asr_gain = recheck_gain;
                }
                if (logger)
                    logger->write(rescored ? base::LogLevel::Info : base::LogLevel::Warning, "asr",
                                  "event=quiet_speech_recheck request_id=" + std::to_string(request_id) +
                                      " confirmed=" + (confirmed ? "1" : "0") +
                                      " gain=" + std::to_string(recheck_gain) +
                                      " voiced_frames=" + std::to_string(rechecked.voiced_frames) +
                                      " max_vad_probability=" + std::to_string(rechecked.max_vad_probability) +
                                      " raw_max_vad_probability=" + std::to_string(frontend_statistics.max_vad_probability) +
                                      (rescored ? std::string{} : " error=" + recheck_error));
            }
            const bool short_host_speech = board_speech == AutomaticBoardSpeech::Unconfirmed &&
                                           has_confirmed_short_board_speech(completed, frontend_statistics);
            if (short_host_speech)
                board_speech = AutomaticBoardSpeech::Confirmed;
            std::size_t draft_bytes = 0;
            {
                // The accepted draft must belong to this recording, not an earlier result.
                std::lock_guard lock(state_mutex);
                audio_decision = recording_audio_decision(completed, view, &draft_bytes, &frontend_statistics, board_speech);
            }
            const bool refine_audio = audio_requires_refinement(audio_decision);
            if (logger)
            {
                const char *reason = audio_gate_reason(audio_decision);
                if (refine_audio && short_host_speech)
                    reason = "short_host_speech";
                if (refine_audio && minimum_asr_gain > 1.01f)
                    reason = "quiet_speech_reconfirmed";
                const double rms = completed.total_samples != 0
                    ? std::sqrt(completed.total_sum_squares / completed.total_samples) : 0.0;
                logger->write(base::LogLevel::Info, "asr", "event=audio_gate request_id=" + std::to_string(completed.request_id) + " decision=" + (refine_audio ? "refine" : "skip") + " reason=" + reason + " frames=" + std::to_string(completed.frames) + " peak=" + std::to_string(completed.peak) + " threshold=" + std::to_string(kQuietPeakThreshold) +
                    " host_vad=" + (!options.vad_enabled ? "disabled" : host_vad_available(frontend_statistics) ? "ready" : "unavailable") +
                    " host_voiced_frames=" + std::to_string(frontend_statistics.voiced_frames) +
                    " host_vad_max=" + std::to_string(frontend_statistics.max_vad_probability) +
                    " host_vad_uncertain_chunks=" + std::to_string(frontend_statistics.uncertain_chunks) +
                    " input_rms=" + std::to_string(rms) + " recheck_gain=" + std::to_string(recheck_gain) +
                    " current_draft_bytes=" + std::to_string(draft_bytes));
            }
            if (!refine_audio)
            {
                asr.reset();
                {
                    std::lock_guard lock(queue_mutex);
                    speech_session.defer_idle_unload(0);
                    recording = {};
                    ring.clear(false);
                    {
                        std::lock_guard state_lock(state_mutex);
                        view.last_transcript.clear();
                        view.transcript_final = true;
                        view.awaiting_release = false;
                    }
                    if (gate.available)
                        status(VoiceState::Stopped, std::string(audio_gate_detail(audio_decision)) + " " + ready_status);
                    gate.finish();
                }
                save_audio_sample(completed, capture_sample, raw, audio_gate_reason(audio_decision));
                if (completed.request_id != 0)
                {
                    auto event = recording_terminal_event(completed, "no_audio", audio_gate_detail(audio_decision), false, true);
                    if (completed.assistant_session)
                        publish_assistant_result(event, *completed.assistant_session, {{}, "没有听清，请重试", {}});
                    record(std::move(event));
                }
                return;
            }
            if (stopping.load())
            {
                asr.reset();
                return;
            }
            auto *const board_processing = board_audio.get();
            if (board_processing)
                board_processing->set_asr_processing(true);
            if (archive_windows.empty() && !raw.empty() && raw.size() == completed.frames && !stopping.load())
            {
                const auto final_frames = board_capture_id && using_frontend && recheck_gain <= 1.01f
                    ? engine::retain_final_speech_frames(frontend_statistics, raw.size()) : raw.size();
                auto final_pcm = std::span<const float>(raw).first(final_frames);
                const auto trimmed_frames = raw.size() - final_frames;
                const float normalize_gain = asr_normalization_enabled() ? asr_normalization_gain(final_pcm, minimum_asr_gain) : 1.0f;
                if (trimmed_frames != 0 || normalize_gain > 1.01f)
                {
                    std::vector<float> normalized;
                    if (normalize_gain > 1.01f)
                    {
                        normalized.assign(final_pcm.begin(), final_pcm.end());
                        for (float &sample : normalized)
                            sample *= normalize_gain;
                        final_pcm = normalized;
                    }
                    save_statistics();
                    const bool replayed = replay_recording_audio(asr, final_pcm, chunk.size(), request_id,
                                                                 &error, [this]
                                                                 { return stopping.load(); });
                    if (replayed)
                    {
                        if (logger && trimmed_frames != 0)
                            logger->write(base::LogLevel::Info, "asr",
                                          "event=final_audio_tail_trim request_id=" + std::to_string(request_id) +
                                              " input_frames=" + std::to_string(raw.size()) +
                                              " retained_frames=" + std::to_string(final_frames) +
                                              " trimmed_frames=" + std::to_string(trimmed_frames));
                        if (logger && normalize_gain > 1.01f)
                            logger->write(base::LogLevel::Info, "asr",
                                          "event=level_normalized request_id=" + std::to_string(request_id) +
                                              " gain=" + std::to_string(normalize_gain) +
                                              " source=raw frames=" + std::to_string(final_frames));
                    }
                    else
                    {
                        const auto replay_error = error;
                        recognized = fallback_to_raw((trimmed_frames != 0 ? "final_audio_tail_trim_replay_failed: " :
                            "level_normalized_replay_failed: ") + replay_error, true);
                        if (logger && normalize_gain > 1.01f)
                            logger->write(base::LogLevel::Warning, "asr",
                                          "event=level_normalized_fallback request_id=" + std::to_string(request_id) +
                                              " error=" + replay_error);
                    }
                }
            }
            engine::Transcript final;
            std::size_t archive_asr_samples = 0;
            auto *const final_speaker = raw.size() <= engine::kTargetSpeakerMaximumFrames ? target_speaker : nullptr;
            if (target_speaker && !final_speaker && logger)
                logger->write(base::LogLevel::Info, "asr",
                              "event=target_speaker_final request_id=" + std::to_string(request_id) +
                                  " decision=original reason=clip_too_long audio_frames=" + std::to_string(raw.size()));
            if (archive_windows.empty())
            {
                if (recognized && !final_speaker)
                    snapshot_asr_sample(capture_sample, asr.pending_audio());
                recognized = recognized && (final_speaker
                    ? finish_with_target_speaker(*final_speaker, asr, completed, final, error, capture_sample)
                    : finish_recording(asr, completed, final, &error));
            }
            else
            {
                std::size_t skipped_windows = 0;
                std::size_t trimmed_samples = 0;
                std::vector<float> normalized;
                for (const auto &window : archive_windows)
                {
                    const auto retained = archive_window_final_frames(window.vad, window.pcm, recheck_gain > 1.01f);
                    trimmed_samples += window.pcm.size() - retained;
                    if (retained == 0)
                    {
                        ++skipped_windows;
                        continue;
                    }
                    const auto window_started = milliseconds();
                    auto input = window.pcm.first(retained);
                    const float gain = asr_normalization_enabled() ? asr_normalization_gain(input, minimum_asr_gain) : 1.0f;
                    if (gain > 1.01f)
                    {
                        normalized.assign(input.begin(), input.end());
                        for (float &sample : normalized) sample *= gain;
                        input = normalized;
                    }
                    save_statistics();
                    recognized = recognized && replay_recording_audio(asr, input, chunk.size(), request_id, &error,
                                                                       [this] { return stopping.load(); });
                    if (recognized && !final_speaker)
                        snapshot_asr_sample(capture_sample, asr.pending_audio(), true);
                    engine::Transcript part;
                    recognized = recognized && (final_speaker
                        ? finish_with_target_speaker(*final_speaker, asr, completed, part, error, capture_sample, true)
                        : finish_recording(asr, completed, part, &error));
                    if (logger)
                        logger->write(base::LogLevel::Info, "asr",
                                      "event=archive_asr_window request_id=" + std::to_string(request_id) +
                                          " input_samples=" + std::to_string(input.size()) +
                                          " elapsed_ms=" + std::to_string(milliseconds() - window_started) +
                                          " outcome=" + (recognized ? "ok" : "failed"));
                    if (!recognized) break;
                    archive_asr_samples += asr.statistics().audio_frames;
                    auto text = clean_dictation(part.text);
                    if (text.empty()) continue;
                    if (final.text.empty()) final.confidence = part.confidence;
                    else
                    {
                        if (static_cast<unsigned char>(final.text.back()) < 128 &&
                            static_cast<unsigned char>(text.front()) < 128) final.text += ' ';
                        final.confidence = -1.0f;
                    }
                    final.text += text;
                }
                if (logger && trimmed_samples != 0)
                    logger->write(base::LogLevel::Info, "asr", "event=archive_asr_input request_id=" + std::to_string(request_id) +
                                      " silent_windows=" + std::to_string(skipped_windows) +
                                      " trimmed_samples=" + std::to_string(trimmed_samples) +
                                      " asr_pcm_samples=" + std::to_string(archive_asr_samples));
            }
            const auto final_at = milliseconds();
            if (board_processing)
                board_processing->set_asr_processing(false);
            const auto sample_outcome = !recognized ? "recognition_failed" : final.text.empty() ? "no_text" : "recognized";
            const auto save_sample = [&] { save_audio_sample(completed, capture_sample, raw, sample_outcome, final_at); };
            const auto statistics = recognition_statistics();
            update_statistics(statistics);
            log_statistics("final refinement completed;", statistics);
            if (logger)
            {
                const auto since_start = [&completed](std::int64_t at)
                {
                    return at > 0 && completed.started_at_ms > 0 && at >= completed.started_at_ms
                               ? std::to_string(at - completed.started_at_ms) : std::string("N/A");
                };
                logger->write(base::LogLevel::Info, "asr",
                              "event=board_asr_timing request_id=" + std::to_string(request_id) +
                                  " transport=" + board_transport(options.audio_source) +
                                  " capture_id=" + (board_capture_id ? std::to_string(*board_capture_id) : "N/A") +
                                  " timing_origin=mic_started" +
                                  " host_speech_ms=" + since_start(host_speech_at_ms) +
                                  " release_ms=" + since_start(completed.released_at) +
                                  " final_ms=" + (recognized && final.final ? since_start(final_at) : "N/A") +
                                  " host_pcm_samples=" + std::to_string(completed.frames) +
                                  " asr_pcm_samples=" + std::to_string(archive_windows.empty() ? statistics.audio_frames : archive_asr_samples) +
                                  " preview_backlog_deferrals=" + std::to_string(preview_backlog_deferrals));
            }
            if (!recognized)
                asr.reset();
            if (stopping.load())
            {
                save_sample();
                return;
            }
            auto hud_final = recognized && final.final ? finish_dictation(final.text) : std::string{};
            const auto final_emotion = board_capture_id && recognized && final.final ? estimate_voice_emotion(final.text, raw) : VoiceEmotion::Unknown;
            std::unique_lock lock(queue_mutex);
            const auto board_cancelled = board_discard_detail(recording.discard);
            const bool finished = recognized && final.final && board_cancelled.empty();
            const bool valid = finished && recording.discard == Recording::Discard::None;
            bool final_queued = false;
            if (logger && valid && !recording.dictation_preview.latest().empty())
            {
                const auto revision = dictation_revision(recording.dictation_preview.latest(), hud_final);
                logger->write(base::LogLevel::Info, "asr",
                              "event=dictation_final_revision request_id=" + std::to_string(request_id) +
                                  " removed_codepoints=" + std::to_string(revision.removed_codepoints) +
                                  " added_codepoints=" + std::to_string(revision.added_codepoints));
            }
            {
                std::lock_guard state_lock(state_mutex);
                view.transcript_final = true;
                view.last_transcript = finished && !recording.assistant_session ? final.text : std::string{};
                view.last_confidence = finished ? final.confidence : -1.0f;
                view.awaiting_release = valid && !final.text.empty() && recording.awaiting_release();
            }
            if (valid && !final.text.empty() && !incomplete_archive)
            {
                if (logger)
                    logger->write(base::LogLevel::Info, "asr", "final accepted text_bytes=" + std::to_string(final.text.size()) + " first_codepoint=" + first_codepoint(final.text));
                if (recording.awaiting_release())
                {
                    status(VoiceState::Stopped, "终稿已保留，请松开手表录音键或结束录音。",
                           "Recording limit reached; final text retained; waiting for the board to end recording");
                    if (logger)
                        logger->write(base::LogLevel::Info, "asr", "final retained; awaiting_capture_release=1");
                    queue_ready.wait(lock, [this]
                                     { return !release_pending(recording, gate, stopping.load()); });
                    {
                        std::lock_guard state_lock(state_mutex);
                        view.awaiting_release = false;
                    }
                    if (stopping.load())
                    {
                        lock.unlock();
                        save_sample();
                        return;
                    }
                    if (!gate.available || recording.discard != Recording::Discard::None)
                    {
                        const Recording abandoned = recording;
                        const auto cancelled = board_discard_detail(abandoned.discard);
                        speech_session.defer_idle_unload(0);
                        if (!cancelled.empty())
                        {
                            std::lock_guard state_lock(state_mutex);
                            view.last_transcript.clear();
                            view.last_confidence = -1.0f;
                        }
                        if (!cancelled.empty())
                            status(VoiceState::Stopped, std::string(cancelled));
                        else
                            status(VoiceState::Error, "录音控制已中断，终稿已保留。",
                                   "Capture became unavailable; final text retained");
                        recording = {};
                        ring.clear(false);
                        gate.finish();
                        lock.unlock();
                        if (abandoned.request_id != 0)
                        {
                            auto event = recording_terminal_event(abandoned, cancelled.empty() ? "capture_unavailable" : recording_discard_reason(abandoned.discard), cancelled.empty() ? "录音控制已中断，终稿已保留。" : std::string(cancelled), !cancelled.empty());
                            if (cancelled.empty() && !abandoned.assistant_session)
                            {
                                event.transcript = final.text;
                                event.confidence = final.confidence;
                            }
                            event.asr_ms = statistics.preview_ms + statistics.refine_ms;
                            record(std::move(event));
                        }
                        save_sample();
                        return;
                    }
                }
                // Read release metadata after finalization: an automatic limit
                // can close the microphone before the board signals release.
                transcripts.push_back({std::move(final), recording.released_at, recording.target, recording.window,
                                       speech_generation.load(), statistics.preview_ms + statistics.refine_ms, completed.request_id,
                                       recording.assistant_session});
                final_queued = true;
                if (!hud_final.empty() && recording.live_target.native_window &&
                    (recording.hud_speech_confirmed || !hud_vad_available() || frontend_statistics.speech_seen))
                {
                    finished_hud = recording.hud_state(CaptureHudPhase::Final);
                    finished_hud.transcript = std::move(hud_final);
                    finished_hud_until = milliseconds() + 1500;
                }
                if (tts_enabled.load())
                    speech_session.defer_idle_unload(2);
                if (gate.available)
                    status(VoiceState::Stopped, ready_status);
            }
            else if (valid && incomplete_archive)
                status(VoiceState::Stopped, "录音缺帧，已在历史中保留可识别内容。", "Incomplete board audio; partial transcript retained");
            else if (!board_cancelled.empty())
                status(VoiceState::Stopped, std::string(board_cancelled));
            else if (!recognized)
                status(VoiceState::Error, "Microphone off. Final transcription failed: " + error);
            else if (gate.available && recording.discard == Recording::Discard::None)
                status(VoiceState::Stopped, "No text recognized. Microphone off; try speaking a longer phrase. " + ready_status);
            const Recording finalized = recording;
            recording = {};
            ring.clear(false);
            if (!final_queued)
                speech_session.defer_idle_unload(0);
            gate.finish();
            lock.unlock();
            if (board_capture_id && final_queued && !stopping.load())
                send_emotion(final_emotion, true);
            if (!final_queued && finalized.request_id != 0)
            {
                const bool no_text = recognized && final.final && finalized.discard == Recording::Discard::None;
                auto event = recording_terminal_event(finalized,
                                                      incomplete_archive ? "audio_incomplete" : no_text ? "no_text" : recording_discard_reason(finalized.discard),
                                                      !board_cancelled.empty() ? std::string(board_cancelled) : incomplete_archive ? "录音缺帧，已保留可识别内容。" : no_text ? "本次没有识别到文字，已跳过。"
                                                                                                                        : "本次语音未能完成转写，请重新录音。",
                                                      !board_cancelled.empty(), no_text);
                event.asr_ms = statistics.preview_ms + statistics.refine_ms;
                if (finished && !finalized.assistant_session)
                {
                    event.transcript = final.text;
                    event.confidence = final.confidence;
                }
                if (finalized.assistant_session && !event.cancelled)
                    publish_assistant_result(event, *finalized.assistant_session, {{}, "没有听清，请重试", {}});
                record(std::move(event));
            }
            // The editor and capture state can advance while the optional WAV files are written.
            save_sample();
        }

        void finish_speaker_session(bool succeeded, std::string message)
        {
            {
                std::lock_guard lock(queue_mutex);
                gate.available = false;
                if (recording.ended)
                {
                    recording = {};
                    gate.finish();
                }
            }
            status(succeeded ? VoiceState::Stopped : VoiceState::Error, std::move(message));
            std::lock_guard lock(state_mutex);
            view.speaker_finished = true;
            view.speaker_succeeded = succeeded;
        }

        std::string compare_speaker(engine::SpeakerEmbedding &extractor, const engine::SpeakerProfile &profile,
                                    std::span<const float> pcm, std::uint64_t request_id)
        {
            constexpr std::array windows_ms{800u, 1500u, 2500u};
            std::string scores;
            for (const auto duration : windows_ms)
            {
                const auto frames = duration * engine::kSpeakerSampleRate / 1000;
                if (pcm.size() < frames || stopping.load())
                    break;
                std::vector<float> embedding;
                std::string error;
                const auto started = milliseconds();
                if (!extractor.run(pcm.first(frames), embedding, &error))
                    return "声纹对照失败。" + error;
                const auto score = std::to_string(speaker_similarity(profile.embedding, embedding));
                if (logger)
                    logger->write(base::LogLevel::Info, "speaker", "event=speaker_shadow request_id=" + std::to_string(request_id) + " window_ms=" + std::to_string(duration) + " score=" + score + " inference_ms=" + std::to_string(milliseconds() - started));
                scores += " " + std::to_string(duration) + "ms=" + score;
            }
            return scores.empty() ? "有效声音不足 0.8 秒，本次未比对。" : "声纹对照" + scores;
        }

        void run_speaker_capture()
        {
            const bool enrolling = options.speaker_mode == SpeakerMode::Enroll;
            engine::SpeakerEmbedding extractor;
            std::string error;
            if (!open_speaker_extractor(extractor, error))
            {
                finish_speaker_session(false, std::move(error));
                return;
            }
            const auto profile_path = options.enroll_whisper_speaker
                ? engine::default_whisper_speaker_profile_path(&error) : engine::default_speaker_profile_path(&error);
            if (profile_path.empty())
            {
                finish_speaker_session(false, "无法定位当前用户的声纹档案。" + error);
                return;
            }
            engine::SpeakerProfile profile;
            if (enrolling)
                profile.model_id = extractor.model_id();
            else if (!load_matching_speaker_profile(profile_path, extractor, profile, error))
            {
                finish_speaker_session(false, std::move(error));
                return;
            }
            {
                std::scoped_lock lock(queue_mutex, state_mutex);
                if (stopping.load())
                    return;
                ready_status = options.enroll_whisper_speaker
                    ? "请在手表打开「语音转写」，在安静环境耳语 3 到 6 秒后停顿。"
                    : "请在手表打开「语音转写」，说完一段后停顿。";
                gate.available = true;
                view.engine_ready = view.model_ready = true;
                view.backend = "CAM++ CPU";
                view.inference_threads = 1;
            }
            status(VoiceState::Stopped, (options.enroll_whisper_speaker ? "耳语声纹登记 0/3。" :
                enrolling ? "声纹登记 0/3。" : "声纹对照已就绪。") + ready_status);
            capture_controller = std::thread([this]
                                             { control_capture(); });
            std::vector<std::vector<float>> enrollment;
            while (!stopping.load())
            {
                struct PrivatePcm
                {
                    std::vector<float> samples;
                    ~PrivatePcm()
                    {
                        if (!samples.empty())
                            SecureZeroMemory(samples.data(), samples.size() * sizeof(float));
                    }
                } raw;
                Recording completed;
                {
                    std::unique_lock lock(queue_mutex);
                    queue_ready.wait(lock, [this]
                                     { return stopping.load() || !gate.available || (recording.started && recording.ended); });
                    if (stopping.load())
                        return;
                    if (!gate.available)
                    {
                        lock.unlock();
                        finish_speaker_session(false, "手表录音控制已停止。");
                        return;
                    }
                    completed = recording;
                    raw.samples.resize(ring.queued);
                    ring.pop(raw.samples.data(), raw.samples.size());
                    ring.wipe();
                }

                std::string message;
                if (!verified_speaker_clip(completed, board_audio->capture_statistics()))
                    message = "本段录音未完整收到，请重录。";
                else
                {
                    const auto pcm = speaker_trimmed_pcm(raw.samples);
                    if (!enrolling)
                        message = compare_speaker(extractor, profile, pcm, completed.request_id);
                    else if (pcm.size() < kEnrollmentMinimum)
                        message = "有效讲话不足 2.5 秒，请完整说一段 3 到 6 秒的话。";
                    else
                    {
                        std::vector<float> embedding;
                        if (!extractor.run(pcm.first(std::min(pcm.size(), kEnrollmentMaximum)), embedding, &error))
                            message = "本段声纹提取失败，请重录。" + error;
                        else if (std::any_of(enrollment.begin(), enrollment.end(), [&embedding](const auto &prior)
                                             { return speaker_similarity(prior, embedding) < kEnrollmentConsistency; }))
                            message = "本段与先前的声音差异较大，请在安静处用一致音量重录。";
                        else
                        {
                            enrollment.push_back(std::move(embedding));
                            message = "已接受本段录音。";
                        }
                    }
                }

                if (stopping.load())
                    return;
                if (enrollment.size() == kEnrollmentClips)
                {
                    profile.embedding.assign(engine::kSpeakerEmbeddingDimensions, 0.0f);
                    for (const auto &sample : enrollment)
                        for (std::size_t index = 0; index < sample.size(); ++index)
                            profile.embedding[index] += sample[index];
                    double squared_norm = 0.0;
                    for (const float value : profile.embedding)
                        squared_norm += static_cast<double>(value) * value;
                    for (float &value : profile.embedding)
                        value = static_cast<float>(value / std::sqrt(squared_norm));
                    const bool saved = engine::save_speaker_profile(profile_path, profile, &error, options.replace_speaker_profile);
                    finish_speaker_session(saved, saved ? (options.enroll_whisper_speaker
                        ? "耳语声纹登记完成，档案已加密保存在当前 Windows 用户下。"
                        : "声纹登记完成，档案已加密保存在当前 Windows 用户下。") : "声纹档案保存失败。" + error);
                    return;
                }
                if (enrolling)
                    message += " 登记进度 " + std::to_string(enrollment.size()) + "/" + std::to_string(kEnrollmentClips) + "。";
                {
                    std::lock_guard lock(queue_mutex);
                    recording = {};
                    gate.finish();
                    status(VoiceState::Stopped, std::move(message));
                }
            }
        }

        static constexpr std::int64_t echo_sample_ticks = 625;

        struct EchoWindow
        {
            Recording::Discard discard;
            bool filtered;
            std::array<std::span<const float>, 2> verified;
        };

        void observe_playback_echo(const capture::PlaybackReference &reference, const Recording &completed,
                                   std::span<const float> pcm)
        {
            if (!logger || !board_audio || pcm.empty() || completed.first_audio_qpc == 0)
                return;
            constexpr std::size_t lookback = 28800;
            constexpr std::size_t maximum_window = 4 * 16000;
            const auto link = board_audio->capture_statistics();
            const std::string prefix = "event=playback_echo_shadow request_id=" + std::to_string(completed.request_id);
            if (!echo_capture_timing_intact(link))
            {
                logger->write(base::LogLevel::Info, "audio", prefix + " result=timing_unavailable");
                return;
            }
            const auto window = pcm.first(std::min(maximum_window, pcm.size()));
            std::vector<float> playback(lookback + window.size()), playback_side(playback.size());
            const auto begin = completed.first_audio_qpc - static_cast<std::int64_t>(lookback) * echo_sample_ticks;
            if (!reference.read(begin, playback, playback_side))
            {
                logger->write(base::LogLevel::Info, "audio", prefix + " result=reference_unavailable");
                return;
            }
            const auto activity = echo_activity_lookback(completed.first_audio_qpc, completed.board_grant_qpc,
                                                         link.first_frame_age_ms);
            std::vector<float> comparison(window.begin(), window.end());
            audio::PlaybackEchoStatistics echo;
            const auto started = milliseconds();
            const auto result = audio::cancel_playback_echo(comparison, playback, lookback, &echo, activity, playback_side);
            const auto rms_dbfs = [](std::span<const float> samples)
            {
                double energy = 0;
                for (float sample : samples) energy += static_cast<double>(sample) * sample;
                return 10.0 * std::log10(energy / static_cast<double>(samples.size()) + 1e-12);
            };
            logger->write(base::LogLevel::Info, "audio", prefix + " result=" +
                (result == audio::PlaybackEchoResult::Cancelled ? "cancelled" :
                 result == audio::PlaybackEchoResult::QuietReference ? "quiet_reference" : "uncertain") +
                " audio_ms=" + std::to_string(window.size() / 16) +
                " filter_ms=" + std::to_string(milliseconds() - started) +
                " delay_samples=" + std::to_string(echo.delay_samples) +
                " correlation=" + std::to_string(echo.correlation) +
                " validation_reduction=" + std::to_string(echo.validation_reduction) +
                " input_rms_dbfs=" + std::to_string(rms_dbfs(window)) +
                " candidate_rms_dbfs=" + std::to_string(rms_dbfs(comparison)));
        }

        bool verify_echo_speaker(engine::SpeakerEmbedding &extractor, const engine::SpeakerProfile &profile,
                                 const audio::PlaybackEchoStatistics &echo, std::span<const float> speech,
                                 std::span<const float> playback, std::ptrdiff_t aligned,
                                 std::uint64_t request_id, std::size_t offset)
        {
            const float threshold = echo_speaker_threshold(echo);
            std::vector<float> embedding;
            std::optional<float> score;
            std::optional<float> playback_score;
            if (extractor.run(speech, embedding, nullptr))
            {
                score = speaker_similarity(profile.embedding, embedding);
                if (*score >= threshold && aligned >= 0 && static_cast<std::size_t>(aligned) <= playback.size() - speech.size())
                {
                    const auto source = playback.subspan(static_cast<std::size_t>(aligned), speech.size());
                    std::vector<float> played_embedding;
                    if (speaker_trimmed_pcm(source).size() >= engine::kSpeakerSampleRate &&
                        extractor.run(source, played_embedding, nullptr))
                        playback_score = speaker_similarity(embedding, played_embedding);
                }
            }
            const bool verified = score && echo_speaker_matches(echo, *score, playback_score);
            if (logger)
                logger->write(base::LogLevel::Info, "audio", "event=playback_echo_speaker request_id=" + std::to_string(request_id) + " offset_ms=" + std::to_string(offset / 16) + " audio_ms=" + std::to_string(speech.size() / 16) + " threshold=" + std::to_string(threshold) + " speaker_score=" + (score ? std::to_string(*score) : "unavailable") + " playback_speaker_score=" + (playback_score ? std::to_string(*playback_score) : "unavailable") + " verified=" + (verified ? "1" : "0"));
            return verified;
        }

        EchoWindow filter_echo_window(capture::PlaybackReference &reference, engine::SpeakerEmbedding &extractor,
                                      const engine::SpeakerProfile &profile, std::span<float> microphone,
                                      std::int64_t first_audio, std::uint64_t request_id, std::size_t offset,
                                      bool timing_intact, std::optional<std::size_t> activity_lookback)
        {
            using Result = audio::PlaybackEchoResult;
            constexpr std::size_t lookback = 28800; // 1.8 seconds at 16 kHz.
            const auto started = milliseconds();
            std::vector<float> playback(lookback + microphone.size());
            std::vector<float> stereo_side(playback.size());
            const auto begin = first_audio + static_cast<std::int64_t>(offset) * echo_sample_ticks -
                               static_cast<std::int64_t>(lookback) * echo_sample_ticks;
            const bool reference_ready = first_audio != 0 && reference.read(begin, playback, stereo_side);
            audio::PlaybackEchoStatistics echo;
            const auto result = reference_ready ? audio::cancel_playback_echo(microphone, playback, lookback, &echo,
                                                                              activity_lookback, stereo_side)
                                                : Result::Uncertain;
            auto discard = echo_reference_discard(result, timing_intact, echo);
            std::array<std::span<const float>, 2> verified{};
            if (result == Result::QuietReference)
                verified.front() = microphone;
            else if (result == Result::Cancelled && discard == Recording::Discard::None)
            {
                verified = echo_speaker_windows(speaker_trimmed_pcm(microphone));
                for (auto &speech : verified)
                {
                    if (speech.empty())
                        continue;
                    const auto local_offset = speech.data() - microphone.data();
                    const auto aligned = static_cast<std::ptrdiff_t>(lookback) - echo.delay_samples + local_offset;
                    if (!verify_echo_speaker(extractor, profile, echo, speech, playback, aligned, request_id,
                                             offset + static_cast<std::size_t>(local_offset)))
                        speech = {};
                }
                if (verified[0].empty() && verified[1].empty())
                    discard = Recording::Discard::EchoSpeaker;
            }
            if (logger)
            {
                float reference_peak = 0.0f;
                for (float sample : playback)
                    reference_peak = std::max(reference_peak, std::abs(sample));
                logger->write(base::LogLevel::Info, "audio", "event=playback_echo request_id=" + std::to_string(request_id) + " offset_ms=" + std::to_string(offset / 16) + " result=" + (result == Result::Cancelled ? "cancelled" : result == Result::QuietReference ? "quiet_reference"
                                                                                                                                                                                                                                                                       : "uncertain") +
                                                                 " reference_ready=" + (reference_ready ? "1" : "0") + " reference_peak=" + std::to_string(reference_peak) + " capture_timing_intact=" + (timing_intact ? "1" : "0") + " activity_lookback_ms=" + (activity_lookback ? std::to_string(std::min(*activity_lookback, lookback) / 16) : "unbounded") + " audio_ms=" + std::to_string(microphone.size() / 16) + " filter_ms=" + std::to_string(milliseconds() - started) + " delay_samples=" + std::to_string(echo.delay_samples) + " correlation=" + std::to_string(echo.correlation) + " clock_skew_ppm=" + std::to_string(echo.clock_skew_ppm) + " validation_reduction=" + std::to_string(echo.validation_reduction) + " accepted_ms=" + std::to_string((verified[0].size() + verified[1].size()) / 16) + " decision=" + (discard == Recording::Discard::None ? "transcribe" : recording_discard_reason(discard)));
            }
            return {discard, result == Result::Cancelled, verified};
        }

        bool prepare_echo_cancelled_recording(capture::PlaybackReference &reference, engine::SpeakerEmbedding &extractor,
                                              const engine::SpeakerProfile &profile)
        {
            constexpr std::size_t window_samples = 4 * 16000;
            constexpr std::size_t window_step = 40000;
            std::int64_t first_audio = 0;
            std::uint64_t request_id = 0;
            bool timing_intact = false;
            std::optional<std::size_t> activity_lookback;
            std::vector<float> microphone;
            {
                std::unique_lock lock(queue_mutex);
                queue_ready.wait(lock, [this]
                                 { return stopping.load() || recording.ended; });
                if (stopping.load())
                    return false;
                if (recording.discard != Recording::Discard::None || ring.queued == 0)
                    return true;
                first_audio = recording.first_audio_qpc;
                request_id = recording.request_id;
                const auto statistics = board_audio->capture_statistics();
                timing_intact = echo_capture_timing_intact(statistics);
                if (timing_intact)
                    activity_lookback = echo_activity_lookback(first_audio, recording.board_grant_qpc, statistics.first_frame_age_ms);
                microphone.resize(ring.queued);
                ring.pop(microphone.data(), microphone.size());
                ring.wipe();
            }

            const auto end = first_audio + static_cast<std::int64_t>(microphone.size()) * echo_sample_ticks;
            const auto wait_ticks = std::clamp<std::int64_t>(end + 650000 - capture::PlaybackReference::now_100ns(),
                                                             0, 1000000);
            if (first_audio != 0 && wait_ticks > 0)
                std::this_thread::sleep_for(std::chrono::microseconds(wait_ticks / 10));

            std::vector<float> verified_pcm(microphone.size());
            std::vector<std::uint8_t> verified_samples(microphone.size());
            bool echo_filtered = false;
            auto discard = Recording::Discard::EchoReference;
            const auto count = std::min(window_samples, microphone.size());
            const auto last = microphone.size() - count;
            for (std::size_t offset = 0;; offset = std::min(offset + window_step, last))
            {
                if (stopping.load())
                    return false;
                const auto input = std::span(microphone).subspan(offset, count);
                std::vector<float> window(input.begin(), input.end());
                const auto result = filter_echo_window(reference, extractor, profile, window, first_audio, request_id, offset,
                                                       timing_intact, activity_lookback);
                if (result.discard == Recording::Discard::None)
                {
                    for (const auto speech : result.verified)
                    {
                        if (speech.empty())
                            continue;
                        const auto start = offset + static_cast<std::size_t>(speech.data() - window.data());
                        auto output = std::span(verified_pcm).subspan(start, speech.size());
                        auto accepted = std::span(verified_samples).subspan(start, speech.size());
                        for (std::size_t i = 0; i < speech.size(); ++i)
                            if (!accepted[i])
                            {
                                output[i] = speech[i];
                                accepted[i] = 1;
                            }
                    }
                    echo_filtered |= result.filtered;
                }
                else if (result.discard != Recording::Discard::EchoReference)
                    discard = result.discard;
                if (offset == last)
                    break;
            }

            const auto cleaned = pack_verified_echo_audio(verified_pcm, verified_samples);
            std::lock_guard lock(queue_mutex);
            if (stopping.load())
                return false;
            if (recording.discard != Recording::Discard::None)
                return true;
            if (cleaned.empty())
            {
                recording.discard = discard;
                return true;
            }
            recording.echo_cancelled = echo_filtered;
            recording.frames = recording.total_samples = 0;
            recording.peak = 0.0f;
            recording.total_sum_squares = 0.0;
            append_recording_audio(recording, ring, cleaned.data(), cleaned.size(), ring.storage.size());
            return true;
        }

        void run()
        {
            if (options.speaker_mode != SpeakerMode::Disabled)
            {
                try
                {
                    run_speaker_capture();
                }
                catch (...)
                {
                    finish_speaker_session(false, "声纹采集服务异常退出。");
                }
                stopping.store(true);
                accepting.store(false);
                capture_ready.notify_all();
                if (capture_controller.joinable())
                    capture_controller.join();
                {
                    std::lock_guard lock(queue_mutex);
                    if (recording.ended)
                        recording = {};
                    ring.wipe();
                }
                return;
            }
            const auto worker_started = milliseconds();
            if (logger)
                logger->write(base::LogLevel::Info, "engine", "voice worker entered; microphone=off");
            engine::Client client;
            std::optional<TargetSpeakerState> target_speaker;
            engine::AsrSession asr;
            engine::AudioPreprocessor frontend;
            capture::PlaybackReference playback_reference;
            engine::SpeakerEmbedding echo_speaker;
            engine::SpeakerProfile echo_profile;
            bool echo_shadow_ready = false;
            auto &tts = speech_session;
            std::thread warmup_worker;
            std::string error;
            const auto com_started = milliseconds();
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (logger)
                logger->write(base::LogLevel::Info, "engine", "COM initialization completed; com_init_ms=" + std::to_string(milliseconds() - com_started) + " result=" + std::to_string(static_cast<long>(com)));
            const auto work = [&]
            {
                if (options.echo_cancel)
                {
                    const auto profile_path = engine::default_speaker_profile_path(&error);
                    if (profile_path.empty() || !open_speaker_extractor(echo_speaker, error) ||
                        !load_matching_speaker_profile(profile_path, echo_speaker, echo_profile, error))
                    {
                        status(VoiceState::Unavailable, "无法初始化回声消除的本人复核。" + error);
                        return;
                    }
                    if (!playback_reference.start(&error))
                    {
                        status(VoiceState::Unavailable, "无法获取本机播放参考。" + error);
                        return;
                    }
                    if (logger)
                        logger->write(base::LogLevel::Info, "audio", "本机播放回声消除已启用。");
                }
                else if (options.echo_shadow)
                {
                    std::string detail;
                    echo_shadow_ready = playback_reference.start(&detail);
                    if (logger)
                        logger->write(echo_shadow_ready ? base::LogLevel::Info : base::LogLevel::Warning, "audio",
                            std::string("event=playback_echo_shadow_setup ready=") + (echo_shadow_ready ? "1" : "0") +
                            (detail.empty() ? "" : " error=" + detail));
                }
                const auto native_started = milliseconds();
                if (logger)
                    logger->write(base::LogLevel::Info, "engine", "native initialization started; worker_elapsed_ms=" + std::to_string(native_started - worker_started));
                const bool native_opened = client.open(&error, [this](const engine::SdkInitializationStage &stage)
                                                       {
                if (!logger) return;
                logger->write(stage.completed && !stage.success ? base::LogLevel::Error : base::LogLevel::Info,
                    "engine", "SDK initialization stage=" + stage.name +
                    " phase=" + (stage.completed ? "completed" : "started") +
                    " stage_ms=" + std::to_string(stage.elapsed_ms) +
                    (stage.completed ? std::string(" success=") + (stage.success ? "1" : "0") : std::string{}) +
                    (stage.detail.empty() ? std::string{} : " detail=" + stage.detail));
                // Persist the entry before a driver call can block this worker.
                logger->flush(); }, logger);
                if (logger)
                    logger->write(native_opened ? base::LogLevel::Info : base::LogLevel::Error, "engine",
                                  "native initialization completed; initialization_ms=" + std::to_string(milliseconds() - worker_started) +
                                      " client_open_ms=" + std::to_string(milliseconds() - native_started) +
                                      " success=" + (native_opened ? "1" : "0"));
                if (!native_opened)
                {
                    status(VoiceState::Unavailable, error);
                    return;
                }
                {
                    std::lock_guard lock(state_mutex);
                    view.engine_ready = true;
                }
                engine::AsrConfig config;
                config.model_path = environment("HMI_ASR_MODEL", options.asr_model.empty() ? config.model_path : path_utf8(options.asr_model));
                config.lora_path = options.asr_lora;
                config.backend = environment("HMI_VOICE_BACKEND", options.backend);
                config.threads = options.threads;
                config.preview_interval_seconds = options.preview_interval_seconds;
                config.first_preview_seconds = 0.5;
                config.preview_compute_budget = 0.25;
                config.refine = options.refine;
                config.maximum_audio_seconds = options.maximum_audio_seconds;
                const engine::detail::ScopedSdkThreads sdk_threads(config.threads);
                if (logger)
                    logger->write(base::LogLevel::Info, "engine", "requested_backend=" + config.backend + " threads=" + std::to_string(config.threads) + " sdk=" + client.version().build + " sdk_openmp_max_threads=" + std::to_string(sdk_threads.maximum_threads()) + " openmp_scope=calling_worker_limit");
                if (stopping.load())
                    return;
                status(VoiceState::Starting, "Loading Qwen3-ASR model...");
                const auto model_started = milliseconds();
                const bool model_opened = asr.open(client, config, &error);
                const bool lora_requested = !config.lora_path.empty();
                if (logger)
                    logger->write(model_opened ? base::LogLevel::Info : base::LogLevel::Error, "asr",
                                  "model load completed; model_load_ms=" + std::to_string(milliseconds() - model_started) +
                                      " success=" + (model_opened ? "1" : "0") +
                                      " lora_requested=" + (lora_requested ? "1" : "0") +
                                      " lora_applied=" + (model_opened && lora_requested ? "1" : "0"));
                if (!model_opened)
                {
                    status(VoiceState::Unavailable, error);
                    return;
                }
                if (stopping.load())
                    return;
                status(VoiceState::Starting, "Preparing speech recognition; microphone off...");
                const auto preparation_at = milliseconds();
                if (!prepare_recognition(asr, &error))
                {
                    if (logger)
                        logger->write(base::LogLevel::Error, "asr", "warmup failed; warmup_ms=" + std::to_string(milliseconds() - preparation_at) + " detail=" + error);
                    status(VoiceState::Error, "Speech recognition preparation failed: " + error);
                    return;
                }
                if (logger)
                    logger->write(base::LogLevel::Info, "asr", "warmup completed; microphone=off warmup_ms=" + std::to_string(milliseconds() - preparation_at));
                update_statistics(asr.statistics());
                engine::AudioPreprocessorConfig frontend_config;
                frontend_config.vad_enabled = options.vad_enabled;
                frontend_config.vad_threshold = options.vad_threshold;
                frontend_config.maximum_audio_seconds = options.maximum_audio_seconds;
                frontend_config.vad_model = options.vad_model.empty() ? base::project_root(executable_directory()) / L"models/frontend/silero_vad_16k.safetensors" : options.vad_model;
                const auto frontend_started = milliseconds();
                std::string frontend_error;
                const bool frontend_opened = frontend.open(client, frontend_config, &frontend_error);
                if (logger)
                    logger->write(frontend_opened ? base::LogLevel::Info : base::LogLevel::Warning, "audio",
                                  "event=audio_frontend_initialized ready=" + std::string(frontend_opened ? "1" : "0") +
                                      " vad_enabled=" + (frontend_opened && frontend.statistics().vad_enabled ? "1" : "0") +
                                      " cpu_threads=1 initialization_ms=" + std::to_string(milliseconds() - frontend_started) +
                                      " fallback=" + (frontend_opened ? "none" : "raw_asr") +
                                      (frontend_error.empty() ? "" : " detail=" + frontend_error));
                const auto chunk_samples = std::clamp<std::size_t>(asr.preferred_chunk_samples(), 1, 16000);
                std::vector<float> chunk(chunk_samples);
                {
                    std::lock_guard lock(state_mutex);
                    view.model_ready = true;
                    view.chunk_samples = chunk_samples;
                }
                log_statistics("session ready;", asr.statistics());
                if (stopping.load())
                    return;
                if (options.target_speaker.enabled)
                {
                    const auto &target = options.target_speaker;
                    if (!target.separator_model.empty() && target.min_score && target.min_margin)
                        target_speaker.emplace(client, config.backend, config.threads);
                    if (logger)
                        logger->write(target_speaker ? base::LogLevel::Info : base::LogLevel::Warning, "asr",
                                      target_speaker ? "event=target_speaker_config mode=manual" :
                                          "event=target_speaker_config mode=off reason=missing_model_or_calibration");
                }
                engine::TtsConfig tts_config;
                tts_config.model_family = options.tts_model_family;
                tts_config.model_path = environment("HMI_TTS_MODEL", path_utf8(options.tts_model));
                tts_config.backend = config.backend;
                tts_config.threads = options.threads;
                tts_config.reference_wav = environment("HMI_TTS_REFERENCE_WAV", tts_config.model_family == "voxcpm2" ?
                    path_utf8(options.tts_voxcpm2_reference_wav) : std::string{});
                if (tts_config.model_family == "voxcpm2") tts_config.instruction = options.tts_voxcpm2_style;
                tts_config.logger = logger;
                tts_config.run_id = run_id;
                auto stream_gain_db = options.tts_gain_db;
                if (!stream_gain_db && tts_config.model_family == "voxcpm2") stream_gain_db = 0.0;
                tts_config.playback = [this, previous_request = std::uint64_t{0}, stream_gain_db](
                                          const audio::detail::ReadAudio &read, std::string *out_error,
                                          const std::function<bool()> &cancelled) mutable
                {
                    if (!board_audio && !ensure_board(out_error))
                    {
                        return false;
                    }
                    const auto request = board_speech_request.load();
                    if (!cancelled || !cancelled())
                    {
                        // A second sentence in the same assistant reply follows the queued PCM.
                        if (request == 0 || request != previous_request)
                        {
                            board_audio->cancel_playback();
                            refresh_board_readback(milliseconds(), true);
                        }
                        previous_request = request;
                    }
                    audio::AudioBuffer buffer;
                    for (;;)
                    {
                        if (cancelled && cancelled())
                        {
                            // Queued audio must not outlive a cancelled reply.
                            board_audio->cancel_playback(speech_cancel_reason.load() != barge_cancel_reason);
                            return true;
                        }
                        const auto state = read(buffer, out_error);
                        if (state == audio::detail::StreamRead::Pending)
                        {
                            std::this_thread::sleep_for(std::chrono::milliseconds(2));
                            continue;
                        }
                        if (state == audio::detail::StreamRead::Finished)
                            return true;
                        if (state == audio::detail::StreamRead::Failed)
                        {
                            board_audio->cancel_playback();
                            return false;
                        }
                        // play() only enqueues; the player thread paces the frames,
                        // so the result is not delayed by the playback duration.
                        net::Esp32Audio::PlaybackLevelStatistics levels;
                        if (!board_audio->play(buffer.samples.data(), buffer.samples.size(),
                                               buffer.sample_rate, &levels, stream_gain_db, cancelled))
                        {
                            if (cancelled && cancelled())
                            {
                                board_audio->cancel_playback(speech_cancel_reason.load() != barge_cancel_reason);
                                return true;
                            }
                            board_audio->cancel_playback();
                            if (out_error)
                                *out_error = "board playback failed";
                            return false;
                        }
                        if (logger)
                        {
                            const auto telemetry_request = request != 0 ? request : active_request_id.load();
                            const auto link = board_audio->statistics();
                            logger->write(base::LogLevel::Info, "tts",
                                "event=board_playback_pcm request_id=" + std::to_string(telemetry_request) +
                                " transport=" + board_transport(options.audio_source) +
                                " source_rate_hz=" + std::to_string(levels.source_sample_rate) +
                                " source_frames=" + std::to_string(levels.source_frames) +
                                " transport_rate_hz=" + std::to_string(levels.transport_sample_rate) +
                                " transport_frames=" + std::to_string(levels.transport_frames) +
                                " pre_gain_peak_dbfs=" + std::to_string(levels.pre_gain_peak_dbfs) +
                                " pre_gain_rms_dbfs=" + std::to_string(levels.pre_gain_rms_dbfs) +
                                " active_pre_gain_rms_dbfs=" + std::to_string(levels.active_pre_gain_rms_dbfs) +
                                " gain_db=" + std::to_string(levels.gain_db) +
                                " post_gain_peak_dbfs=" + std::to_string(levels.post_gain_peak_dbfs) +
                                " post_gain_rms_dbfs=" + std::to_string(levels.post_gain_rms_dbfs) +
                                " limited_samples=" + std::to_string(levels.limited_samples) +
                                " clipped_samples=" + std::to_string(levels.clipped_samples) +
                                " invalid_samples=" + std::to_string(levels.invalid_samples) +
                                " sent_frames_total=" + std::to_string(link.frames_sent) +
                                " send_errors_total=" + std::to_string(link.send_errors) +
                                " pacing_resets_total=" + std::to_string(link.playback_pacing_resets));
                        }
                    }
                };
                const bool tts_opened = tts.open(client, tts_config, &error);
                if (tts_opened && tts_enabled.load())
                    tts.prepare();
                const bool tts_prewarm = tts_enabled.load() &&
                                         environment("HMI_TTS_PREWARM", options.tts_prewarm ? "1" : "0") != "0";
                {
                    std::lock_guard lock(state_mutex);
                    view.tts_available = tts_opened;
                    view.tts_error = tts_opened ? std::string{} : error;
                    tts_warming_up = tts_opened && tts_prewarm && tts_enabled.load();
                    view.tts_busy = tts_warming_up;
                }
                if (logger)
                    logger->write(tts_opened ? base::LogLevel::Info : base::LogLevel::Error, "tts",
                                  "service initialized; available=" + std::string(tts_opened ? "1" : "0") +
                                      " enabled=" + (tts_enabled.load() ? "1" : "0") +
                                      " mode=" + (tts_prewarm ? "prewarm" : "on_demand") +
                                      " model_family=" + tts_config.model_family + " model_ready=0 requested_backend=" +
                                      tts_config.backend + " threads=" + std::to_string(tts_config.threads) +
                                      (tts_opened ? "" : " detail=" + error));
                if (tts_opened && tts_prewarm)
                {
                    warmup_worker = std::thread([this, &tts]
                                                {
                    if (!tts_enabled.load() || stopping.load()) return;
                    audio::AudioBuffer warmup;
                    std::string detail;
                    const auto started = milliseconds();
                    bool warmed = false;
                    if (logger) logger->write(base::LogLevel::Info, "tts", "warmup started; playback=off");
                    try
                    {
                        warmed = tts.synthesize("你好", warmup, &detail);
                    }
                    catch (const std::exception &exception) { detail = exception.what(); }
                    catch (...) { detail = "unexpected speech warmup failure"; }
                    if (!stopping.load())
                    {
                        const auto statistics = tts.statistics();
                        if (logger) logger->write(warmed ? base::LogLevel::Info : base::LogLevel::Error, "tts",
                            std::string(warmed ? "warmup completed;" : "warmup failed;") +
                            " warmup_ms=" + std::to_string(milliseconds() - started) +
                            " model_ready=" + (statistics.model_ready ? "1" : "0") +
                            " backend=" + statistics.backend + (warmed ? "" : " detail=" + detail));
                        std::lock_guard lock(state_mutex);
                        if (tts_warming_up)
                        {
                            tts_warming_up = false;
                            view.tts_busy = false;
                            view.tts_error = warmed ? std::string{} : detail;
                        }
                    } });
                }
                if (stopping.load())
                    return;
                {
                    std::lock_guard lock(queue_mutex);
                    gate.available = true;
                }
                ready_status = "Inference service is ready. Please open 「Voice Transcription」 on the board.";
                executor = std::thread([this, &tts]
                                       { execute_jobs(tts); });
                if (options.speaker_mode == SpeakerMode::Disabled)
                    assistant_worker = std::thread([this, &client]
                                                   { execute_assistant_jobs(client); });
                status(VoiceState::Stopped, ready_status);
                capture_controller = std::thread([this]
                                                 { control_capture(); });
                while (!stopping.load())
                {
                    {
                        std::unique_lock lock(queue_mutex);
                        queue_ready.wait(lock, [this]
                                         { return stopping.load() || recording.started; });
                        if (stopping.load())
                            break;
                    }
                    if (options.echo_cancel && !prepare_echo_cancelled_recording(playback_reference, echo_speaker, echo_profile))
                        break;
                    consume_recording(asr, frontend, chunk, echo_shadow_ready ? &playback_reference : nullptr,
                                      target_speaker ? &*target_speaker : nullptr);
                }
            };
            try
            {
                work();
            }
            catch (const std::exception &exception)
            {
                status(VoiceState::Error, exception.what());
            }
            catch (...)
            {
                status(VoiceState::Error, "voice worker failed");
            }
            {
                std::lock_guard lock(action_mutex);
                stopping.store(true);
                assistant.cancel();
                tts.cancel("runtime_stopped");
            }
            capture_ready.notify_all();
            queue_ready.notify_all();
            action_ready.notify_all();
            assistant_ready.notify_all();
            if (capture_controller.joinable())
                capture_controller.join();
            playback_reference.stop();
            {
                std::lock_guard lock(queue_mutex);
                gate.available = false;
            }
            if (assistant_worker.joinable())
                assistant_worker.join();
            assistant.shutdown();
            if (executor.joinable())
                executor.join();
            if (warmup_worker.joinable())
                warmup_worker.join();
            tts.stop();
            frontend.close();
            asr.close();
            target_speaker.reset();
            client.close();
            {
                std::lock_guard lock(state_mutex);
                view.engine_ready = false;
                view.model_ready = false;
                view.awaiting_release = false;
                view.tts_available = false;
                view.tts_busy = false;
                tts_warming_up = false;
                if (!view.transcript_final)
                {
                    view.last_transcript.clear();
                    view.transcript_final = true;
                }
            }
            if (SUCCEEDED(com))
                CoUninitialize();
        }
    };

    VoiceRuntime::VoiceRuntime(base::Logger *logger) : impl_(std::make_unique<Impl>()) { impl_->logger = logger; }
    VoiceRuntime::~VoiceRuntime() { stop(); }

    bool VoiceRuntime::start(const VoiceOptions &options, std::string *error)
    {
        stop();
        Impl &impl = *impl_;
        const bool speaker_capture = options.speaker_mode != SpeakerMode::Disabled;
        impl.options = options;
        impl.board_last_seen.store(0);
        impl.board_relay_last_seen.store(0);
        impl.board_wifi_diagnostics_requested.store(false);
        impl.next_board_link_telemetry_ms = 0;
        impl.last_readback_hint.store(0);
        impl.last_assistant_announcement = 0;
        impl.last_vad_block = {};
        impl.assistant_backend_ready.store(false);
        impl.live = {};
        impl.tts_enabled.store(options.tts_enabled && !speaker_capture);
        impl.speech_generation.store(0);
        impl.assistant_session.fetch_add(1);
        impl.speech_cancel_reason.store(0);
        if (impl.logger && impl.logger->ready())
        {
            if (!speaker_capture && !impl.history_restored)
            {
                impl.logger->flush();
                std::deque<VoiceEvent> restored;
                const auto logging = impl.logger->options();
                const auto count = detail::restore_voice_history(logging.file, restored, logging.max_files);
                {
                    std::lock_guard lock(impl.state_mutex);
                    impl.view.recent = std::move(restored);
                    for (auto &event : impl.view.recent)
                        event.sequence = ++impl.event_sequence;
                }
                impl.history_restored = true;
                impl.logger->write(base::LogLevel::Info, "history", "event=history_restored retained=" + std::to_string(std::min<std::size_t>(count, 20)));
            }
            impl.logger->write(base::LogLevel::Info, "voice", "event=runtime_started run_id=" + impl.run_id + " request_ids=per_runtime source_timing=steady_clock history_timing=unix_ms");
        }
        if (options.threads < 1 || options.threads > 256)
        {
            if (error)
                *error = "voice threads must be 1..256";
            impl.status(VoiceState::Error, error ? *error : "Invalid voice thread count");
            return false;
        }
        if (!valid_assistant_options(options.assistant))
        {
            if (error)
                *error = "Invalid local assistant configuration";
            impl.status(VoiceState::Error, "Invalid local assistant configuration");
            return false;
        }
        if (!std::isfinite(options.preview_interval_seconds) || options.preview_interval_seconds < 0.5 ||
            options.preview_interval_seconds > 30.0 || options.maximum_audio_seconds < 1 ||
            options.maximum_audio_seconds > engine::kMaximumAudioSeconds)
        {
            if (error)
                *error = "voice preview interval must be 0.5..30 seconds and maximum audio must be 1.." +
                    std::to_string(engine::kMaximumAudioSeconds) + " seconds";
            impl.status(VoiceState::Error, error ? *error : "Invalid voice streaming options");
            return false;
        }
        if (!std::isfinite(options.vad_threshold) || options.vad_threshold <= 0.0f || options.vad_threshold >= 1.0f)
        {
            if (error)
                *error = "voice VAD threshold must be greater than zero and less than one";
            impl.status(VoiceState::Error, error ? *error : "Invalid voice detection threshold");
            return false;
        }
        if (options.speaker_mode == SpeakerMode::Enroll && options.maximum_audio_seconds < 3)
        {
            if (error)
                *error = "声纹模式需要手表录音，登记时录音上限至少为 3 秒。";
            impl.status(VoiceState::Error, error ? *error : "Invalid speaker capture options");
            return false;
        }
        if (options.echo_cancel && speaker_capture)
        {
            if (error)
                *error = "本机播放回声消除需要手表转写模式。";
            impl.status(VoiceState::Error, error ? *error : "Invalid playback echo cancellation options");
            return false;
        }
        if (options.speaker_mode == SpeakerMode::Enroll && !options.replace_speaker_profile)
        {
            const auto path = options.enroll_whisper_speaker
                ? engine::default_whisper_speaker_profile_path(error) : engine::default_speaker_profile_path(error);
            std::error_code file_error;
            const bool exists = !path.empty() && std::filesystem::exists(path, file_error);
            if (path.empty() || file_error || exists)
            {
                const std::string message = !exists ? "无法检查当前用户的声纹档案。" : options.enroll_whisper_speaker
                    ? "已存在耳语声纹档案。确需重新登记请加 --replace-speaker-profile。"
                    : "已存在声纹档案。比对请运行 --speaker-shadow，确需重新登记请加 --replace-speaker-profile。";
                if (error)
                    *error = message;
                impl.status(VoiceState::Error, message);
                return false;
            }
        }
        {
            std::lock_guard lock(impl.state_mutex);
            impl.view.awaiting_release = false;
            impl.view.tts_available = impl.view.tts_busy = false;
            impl.view.tts_enabled = impl.tts_enabled.load();
            impl.view.speaker_finished = impl.view.speaker_succeeded = false;
            impl.view.transcription_request_id = 0;
            impl.view.last_transcript.clear();
            impl.view.tts_error.clear();
            impl.tts_warming_up = false;
        }
        {
            std::lock_guard lock(impl.queue_mutex);
            impl.ring.configure(static_cast<std::size_t>(options.maximum_audio_seconds) * 16000);
            impl.audio_sample_attempts = 0;
            impl.audio_sample_uplink.clear();
        }
        impl.stopping.store(false);
        std::string link_error;
        if (!impl.ensure_board(&link_error))
        {
            if (error)
                *error = "Board audio unavailable: " + link_error;
            impl.status(VoiceState::Error, "Board audio unavailable: " + link_error);
            return false;
        }
        if (impl.logger)
            impl.logger->write(base::LogLevel::Info, "net",
                               options.audio_source.use_quic ? "board QUIC listener opened at " + options.audio_source.quic_bind +
                                                                   ":" + std::to_string(options.audio_source.quic_port) +
                                                                   ", discovery name " + options.audio_source.quic_mdns_host + ".local"
                                                             : "board BLE relay link opened on " + std::string(net::kBleRelayHost) +
                                                                   ":" + std::to_string(options.audio_source.ble_relay_port));
        impl.performance_sampler.start(impl.logger);
        impl.status(VoiceState::Starting, speaker_capture ? "正在加载声纹模型。" : "Starting voice engine...");
        impl.pipeline = std::thread([&impl]
                                    { impl.run(); });
        return true;
    }

    void VoiceRuntime::stop()
    {
        Impl &impl = *impl_;
        {
            std::lock_guard lock(impl.action_mutex);
            impl.speech_cancel_reason.store(3);
            impl.stopping.store(true);
            impl.assistant.cancel();
            impl.speech_session.cancel("runtime_stopped");
        }
        impl.accepting.store(false);
        impl.queue_ready.notify_all();
        impl.capture_ready.notify_all();
        impl.action_ready.notify_all();
        impl.assistant_ready.notify_all();
        if (impl.pipeline.joinable())
            impl.pipeline.join();
        if (impl.board_audio)
            impl.board_audio->stop();
        impl.board_audio.reset();
        impl.board_last_seen.store(0);
        impl.board_relay_last_seen.store(0);
        impl.board_wifi_diagnostics_requested.store(false);
        impl.performance_sampler.stop();
        Recording interrupted;
        std::deque<Pending> interrupted_transcripts;
        {
            std::lock_guard lock(impl.queue_mutex);
            interrupted_transcripts.swap(impl.transcripts);
            interrupted = impl.recording;
            impl.recording = {};
            impl.ring.clear(false);
            impl.last_board_vad_id.reset();
            impl.assistant_choices.reset();
            impl.finished_hud = {};
            impl.finished_hud_until = 0;
            impl.gate = {};
        }
        std::deque<ActionJob> abandoned;
        {
            std::lock_guard lock(impl.action_mutex);
            abandoned.swap(impl.jobs);
            std::erase_if(abandoned, [](const ActionJob &job)
                          { return job.assistant_speech_draft; });
            abandoned.insert(abandoned.end(), std::make_move_iterator(impl.assistant_jobs.begin()),
                             std::make_move_iterator(impl.assistant_jobs.end()));
            impl.assistant_jobs.clear();
            impl.assistant_output = false;
        }
        const auto has_queued_action = [&abandoned](std::uint64_t request_id)
        {
            return std::any_of(abandoned.begin(), abandoned.end(), [request_id](const ActionJob &job)
                               { return job.event.request_id == request_id; });
        };
        if (interrupted.request_id != 0 && !has_queued_action(interrupted.request_id) &&
            std::none_of(interrupted_transcripts.begin(), interrupted_transcripts.end(), [&interrupted](const Pending &item)
                         { return item.request_id == interrupted.request_id; }))
            impl.record(recording_terminal_event(interrupted, "runtime_stopped", "语音服务已停止，本次录音已取消。", true));
        std::vector<std::uint64_t> recorded_transcripts;
        for (auto &item : interrupted_transcripts)
        {
            if (item.request_id == 0 || has_queued_action(item.request_id) ||
                std::find(recorded_transcripts.begin(), recorded_transcripts.end(), item.request_id) != recorded_transcripts.end())
                continue;
            recorded_transcripts.push_back(item.request_id);
            Recording completed;
            completed.request_id = item.request_id;
            completed.released_at = item.released_at;
            auto event = recording_terminal_event(completed, "runtime_stopped", "语音服务已停止，本次文字未输入。", true);
            if (!item.assistant_session)
                event.transcript = std::move(item.transcript.text);
            event.confidence = item.transcript.confidence;
            event.asr_ms = item.asr_ms;
            impl.record(std::move(event));
        }
        for (auto &job : abandoned)
        {
            job.event.ok = job.event.cancelled = true;
            job.event.stop_reason = "runtime_stopped";
            job.event.detail = "Queued action cancelled during shutdown";
            job.event.latency_ms = static_cast<double>(milliseconds() - job.event.at_ms);
            impl.record(std::move(job.event));
        }
        {
            std::lock_guard lock(impl.state_mutex);
            impl.view.state = VoiceState::Stopped;
            impl.view.engine_ready = impl.view.model_ready = false;
            impl.view.status = "Voice stopped";
            impl.view.awaiting_release = false;
            impl.view.tts_available = impl.view.tts_busy = false;
            impl.tts_warming_up = false;
        }
    }

    void VoiceRuntime::Impl::update_tts_enabled(bool enabled)
    {
        Impl &impl = *this;
        std::vector<VoiceEvent> removed;
        {
            std::scoped_lock lock(impl.action_mutex, impl.queue_mutex);
            const bool previous = impl.tts_enabled.exchange(enabled);
            if (previous == enabled)
                return;
            if (!enabled)
            {
                impl.speech_cancel_reason.store(2);
                if (previous)
                    impl.speech_generation.fetch_add(1);
                impl.speech_session.cancel("tts_disabled");
                impl.assistant_output = false;
                remove_pending_speech(impl.jobs, &removed);
                impl.speech_session.defer_idle_unload(0);
            }
            else
            {
                impl.speech_session.prepare();
                if (impl.gate.phase == CaptureGate::Phase::Opening || impl.gate.phase == CaptureGate::Phase::Recording)
                    impl.speech_session.defer_idle_unload(45);
            }
            std::lock_guard state_lock(impl.state_mutex);
            impl.view.tts_enabled = enabled;
            impl.view.tts_busy = false;
            impl.view.tts_error.clear();
            impl.tts_warming_up = false;
        }
        if (!enabled && impl.board_audio)
            impl.board_audio->cancel_playback();
        impl.action_ready.notify_one();
        if (impl.logger)
            impl.logger->write(base::LogLevel::Info, "tts",
                               std::string("switch changed; enabled=") + (enabled ? "1" : "0"));
        for (auto &cancelled : removed)
        {
            cancelled.ok = cancelled.cancelled = true;
            cancelled.action = "speak";
            cancelled.detail = "Queued speech cancelled before playback";
            cancelled.stop_reason = "tts_disabled";
            cancelled.latency_ms = static_cast<double>(milliseconds() - cancelled.at_ms);
            impl.record(std::move(cancelled));
        }
    }

    void VoiceRuntime::tick()
    {
        Impl &impl = *impl_;
        const auto now = milliseconds();
        impl.check_board(now);
        if (impl.board_audio && impl.board_audio->playback_active())
            impl.refresh_board_readback(now);
        impl.update_link_capture();
        if (impl.options.speaker_mode != SpeakerMode::Disabled)
            return;
        if (!impl.stopping.load())
            impl.update_live_preview();
        std::deque<Pending> pending;
        {
            std::lock_guard lock(impl.queue_mutex);
            pending.swap(impl.transcripts);
            impl.dispatching_transcripts = !pending.empty();
            if (impl.finished_hud_until != 0 && now >= impl.finished_hud_until)
            {
                impl.finished_hud = {};
                impl.finished_hud_until = 0;
            }
        }
        for (auto &item : pending)
        {
            if (item.assistant_session)
            {
                impl.queue_assistant(item);
                continue;
            }
            const auto rule_started = std::chrono::steady_clock::now();
            ActionJob job = transcript_job(item, now);
            job.event.rule_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rule_started).count();
            const bool text_processed = impl.finish_live_draft(job);
            if (text_processed)
                impl.record(job.event);
            if (job.actions.empty())
            {
                if (text_processed)
                    continue;
                if (job.event.detail.empty())
                    job.event.detail = "Empty transcription ignored";
                job.event.ok = true;
                job.event.skipped = true;
                job.event.stop_reason = "no_executable_action";
                if (item.transcript.final)
                    impl.publish_board_result(job.event, action::InputDelivery::NotSent);
                impl.record(std::move(job.event));
                continue;
            }
            std::scoped_lock lock(impl.action_mutex, impl.queue_mutex);
            if (text_processed && !impl.tts_enabled.load())
                continue;
            job.speech_generation = item.speech_generation;
            if (!impl.tts_enabled.load())
                std::erase_if(job.actions, [](const action::Action &item)
                              { return item.kind == "speak"; });
            if (job.actions.empty())
            {
                job.event.ok = true;
                job.event.skipped = true;
                job.event.action = "speak";
                job.event.detail = "Speech skipped: TTS switch disabled";
                job.event.stop_reason = "tts_disabled";
                impl.record(std::move(job.event));
                continue;
            }
            if (impl.jobs.size() >= 16)
            {
                if (!text_processed)
                {
                    job.event.detail = "Action queue full";
                    job.event.stop_reason = "action_queue_full";
                    if (item.transcript.final)
                        impl.publish_board_result(job.event, action::InputDelivery::NotSent, job.target.process);
                    impl.record(std::move(job.event));
                }
            }
            else
            {
                if (impl.logger)
                    impl.logger->write(base::LogLevel::Debug, "voice", "request_id=" + std::to_string(job.event.request_id) + " dispatch rule=" + job.event.rule + " text_bytes=" + std::to_string(job.event.transcript.size()) + " first_codepoint=" + first_codepoint(job.event.transcript) + " target_pid=" + std::to_string(job.target.pid));
                const auto request_id = job.event.request_id;
                const bool readback = enqueue_transcript_actions(impl.jobs, std::move(job),
                                                                 transcript_readback_allowed(item, impl.gate, impl.tts_enabled.load(), impl.speech_generation.load()),
                                                                 item.speech_generation, text_processed);
                if (readback)
                {
                    std::lock_guard state_lock(impl.state_mutex);
                    impl.view.tts_busy = true;
                    impl.view.tts_error.clear();
                    impl.tts_warming_up = false;
                }
                if (impl.logger)
                    impl.logger->write(base::LogLevel::Info, "voice",
                                       "event=action_queued request_id=" + std::to_string(request_id) +
                                           " readback=" + (readback ? "1" : "0"));
                impl.action_ready.notify_one();
            }
        }
        if (!pending.empty())
        {
            std::lock_guard lock(impl.queue_mutex);
            impl.dispatching_transcripts = false;
        }
    }

    VoiceSnapshot VoiceRuntime::snapshot() const
    {
        Impl &impl = *impl_;
        std::lock_guard lock(impl.state_mutex);
        VoiceSnapshot result = impl.view;
        result.board_connected = impl.board_last_seen.load() != 0;
        const auto relay_seen = impl.board_relay_last_seen.load();
        result.board_relay_connected = relay_seen != 0 && milliseconds() - relay_seen <= kBoardLinkTimeoutMs;
        return result;
    }

    CaptureHudState VoiceRuntime::capture_hud_state() const
    {
        Impl &impl = *impl_;
        std::lock_guard lock(impl.queue_mutex);
        if (impl.stopping.load())
            return {};
        const auto now = milliseconds();
        if (impl.gate.phase == CaptureGate::Phase::Idle && now < impl.finished_hud_until)
            return impl.finished_hud;
        const auto &recording = impl.recording;
        const auto phase = capture_hud_phase(recording, impl.gate, impl.accepting.load(), impl.options.echo_cancel, now);
        if (phase == CaptureHudPhase::Hidden)
            return {};

        auto state = recording.hud_state(phase);
        state.transcript = recording.dictation_preview.latest();
        if (phase != CaptureHudPhase::Finalizing)
            recording.waveform.snapshot(state);
        return state;
    }
}
