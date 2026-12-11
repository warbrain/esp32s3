#include "check.hpp"
#include "app/capture_hud_layout.hpp"

#include <array>
#include <limits>

// Exercise the production routing decision without starting a worker or sending input.
#define VoiceRuntime DictationDecisionRuntime
#include "../src/app/voice_runtime.cpp"

HMI_TEST(speaker_pcm_omits_idle_time_and_keeps_a_short_onset_margin)
{
    std::vector<float> audio(320 * 10, 0.0f);
    std::fill(audio.begin() + 320 * 3, audio.begin() + 320 * 7, 0.025f);
    const auto trimmed = hmi::app::speaker_trimmed_pcm(audio);
    CHECK(trimmed.data() == audio.data() + 320 * 2);
    CHECK(trimmed.size() == 320 * 5);
    std::fill(audio.begin(), audio.end(), 0.00001f);
    CHECK(hmi::app::speaker_trimmed_pcm(audio).empty());
}

HMI_TEST(target_speaker_requires_both_confidence_and_a_clear_lead)
{
    using hmi::app::select_target_track;
    CHECK(select_target_track({0.44f, 0.83f}, 0.75f, 0.10f) == 1);
    CHECK(select_target_track({0.90f, 0.70f}, 0.75f, 0.10f) == 0);
    CHECK(!select_target_track({0.74f, 0.30f}, 0.75f, 0.10f));
    CHECK(!select_target_track({0.83f, 0.82f}, 0.75f, 0.10f));
    CHECK(!select_target_track({0.90f, std::numeric_limits<float>::quiet_NaN()}, 0.75f, 0.10f));
}

HMI_TEST(speaker_sample_requires_an_intact_automatic_board_recording)
{
    hmi::app::Recording recording;
    hmi::net::Esp32Audio::CaptureStatistics link;
    recording.board_vad_id = 5;
    link.indexed = true;
    link.have_final_status = true;
    link.frames_received = 120;
    CHECK(hmi::app::verified_speaker_clip(recording, link));
    link.frames_missing = 1;
    CHECK(!hmi::app::verified_speaker_clip(recording, link));
    link.frames_missing = 0;
    link.have_final_status = false;
    CHECK(!hmi::app::verified_speaker_clip(recording, link));
    link.have_final_status = true;
    recording.board_vad_id.reset();
    CHECK(!hmi::app::verified_speaker_clip(recording, link));
}

HMI_TEST(quiet_playback_reference_uses_ordinary_dictation_despite_a_board_gap)
{
    using hmi::app::Recording;
    using hmi::audio::PlaybackEchoResult;
    const hmi::audio::PlaybackEchoStatistics echo;
    CHECK(hmi::app::echo_reference_discard(PlaybackEchoResult::QuietReference, false, echo) == Recording::Discard::None);
    CHECK(hmi::app::echo_reference_discard(PlaybackEchoResult::Uncertain, true, echo) == Recording::Discard::EchoReference);
    CHECK(hmi::app::echo_reference_discard(PlaybackEchoResult::Cancelled, false, echo) == Recording::Discard::EchoReference);
}

HMI_TEST(echo_alignment_accepts_a_fully_concealed_short_gap)
{
    hmi::net::Esp32Audio::CaptureStatistics link;
    link.indexed = true;
    link.have_final_status = true;
    link.frames_received = 348;
    link.frames_missing = link.frames_concealed = 6;
    CHECK(hmi::app::echo_capture_timing_intact(link));
    link.frames_missing = 7;
    CHECK(!hmi::app::echo_capture_timing_intact(link));
    link.frames_concealed = 7;
    CHECK(!hmi::app::echo_capture_timing_intact(link));
}

HMI_TEST(confirmed_echo_uses_a_lower_speaker_threshold_only_with_little_playback_energy)
{
    using hmi::app::Recording;
    using hmi::audio::PlaybackEchoResult;
    hmi::audio::PlaybackEchoStatistics echo;
    echo.validation_reduction = 0.077f;
    CHECK(hmi::app::echo_speaker_matches(echo, 0.437f, 0.56f));
    CHECK(!hmi::app::echo_speaker_matches(echo, 0.437f, std::nullopt));
    CHECK(!hmi::app::echo_speaker_matches(echo, 0.68f, 0.91f));
    echo.validation_reduction = 0.85f;
    CHECK(!hmi::app::echo_speaker_matches(echo, 0.437f, 0.56f));
    CHECK(hmi::app::echo_speaker_matches(echo, 0.68f, 0.56f));
    echo.validation_reduction = 0.93f;
    CHECK(hmi::app::echo_reference_discard(PlaybackEchoResult::Cancelled, true, echo) == Recording::Discard::EchoPlayback);
}

HMI_TEST(echo_activity_bound_uses_the_host_grant_and_reported_microphone_age)
{
    // First packet arrived 120 ms after granting 300 ms of retained microphone history.
    CHECK(hmi::app::echo_activity_lookback(11200000, 10000000, 300) == 9600);
    CHECK(hmi::app::echo_activity_lookback(11200000, 10000000, std::nullopt) == 24000);
    CHECK(!hmi::app::echo_activity_lookback(10000000, 11200000, 300));
    CHECK(!hmi::app::echo_activity_lookback(11200000, 0, 300));
}

HMI_TEST(echo_speaker_sections_do_not_release_an_unverified_tail)
{
    std::vector<float> sample(64000, 0.25f);
    std::fill(sample.begin() + 32000, sample.end(), -0.6f);
    const auto windows = hmi::app::echo_speaker_windows(sample);
    CHECK(windows[0].size() == 32000 && windows[1].size() == 32000);
    CHECK(windows[1].data() == sample.data() + windows[0].size());
    std::vector<std::uint8_t> verified(sample.size());
    std::fill_n(verified.begin(), windows[0].size(), std::uint8_t{1});
    const auto packed = hmi::app::pack_verified_echo_audio(sample, verified);
    CHECK(packed.size() == 32000 && packed.back() == 0.25f);
    const auto short_clip = hmi::app::echo_speaker_windows(std::span(sample).first(40000));
    CHECK(short_clip[0].size() == 40000 && short_clip[1].empty());
}

HMI_TEST(speaker_profile_round_trips_in_a_test_file_and_retains_the_previous_profile_on_failure)
{
    const auto path = std::filesystem::temp_directory_path() /
        (L"voice-speaker-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()) + L".bin");
    struct Cleanup
    {
        const std::filesystem::path &path;
        ~Cleanup() { std::error_code error; std::filesystem::remove(path, error); }
    } cleanup{path};
    hmi::engine::SpeakerProfile profile{"test-speaker-model", std::vector<float>(192, 0.0f)};
    profile.embedding[3] = 1.0f;
    hmi::engine::SpeakerProfile loaded;
    std::string error;
    CHECK(hmi::engine::load_speaker_profile(path, loaded, &error) == hmi::engine::SpeakerProfileStatus::Missing);
    CHECK(hmi::engine::save_speaker_profile(path, profile, &error));
    auto replacement = profile;
    replacement.embedding[3] = 0.0f;
    replacement.embedding[4] = 1.0f;
    CHECK(!hmi::engine::save_speaker_profile(path, replacement, &error));
    CHECK(hmi::engine::load_speaker_profile(path, loaded, &error) == hmi::engine::SpeakerProfileStatus::Loaded);
    CHECK(loaded.model_id == profile.model_id);
    CHECK(loaded.embedding == profile.embedding);
    CHECK(hmi::engine::save_speaker_profile(path, replacement, &error, true));
    CHECK(hmi::engine::load_speaker_profile(path, loaded, &error) == hmi::engine::SpeakerProfileStatus::Loaded);
    CHECK(loaded.embedding == replacement.embedding);
    CHECK(hmi::engine::remove_speaker_profile(path, &error));
    CHECK(hmi::engine::load_speaker_profile(path, loaded, &error) == hmi::engine::SpeakerProfileStatus::Missing);
}
#undef VoiceRuntime

HMI_TEST(speech_wait_observes_fast_cancellation_that_already_finished_the_engine)
{
    for (const unsigned reason : {1U, 2U, 3U})
    {
        bool enabled = true;
        bool stopping = false;
        bool busy = true;
        std::uint64_t generation = 7;
        unsigned progress_calls = 0;
        unsigned wait_calls = 0;
        const bool interrupted = hmi::app::wait_for_speech([&] { return busy; }, [&] {
            return stopping || !enabled || generation != 7;
        }, [&] { ++progress_calls; }, [&] {
            ++wait_calls;
            if (reason == 1) ++generation;
            else if (reason == 2) { enabled = false; ++generation; }
            else stopping = true;
            // The engine acknowledges cancellation before the next observer poll.
            busy = false;
        });
        CHECK(interrupted && !busy && progress_calls == 1 && wait_calls == 1);
    }
}

HMI_TEST(speech_wait_rechecks_cancellation_when_busy_returns_false)
{
    bool enabled = true;
    std::uint64_t generation = 7;
    unsigned busy_calls = 0;
    unsigned progress_calls = 0;
    unsigned wait_calls = 0;
    const bool interrupted = hmi::app::wait_for_speech([&] {
        if (++busy_calls == 1) return true;
        // An off/on cycle and completed engine cancellation race the busy check.
        enabled = false;
        ++generation;
        enabled = true;
        return false;
    }, [&] { return !enabled || generation != 7; }, [&] { ++progress_calls; }, [&] { ++wait_calls; });
    CHECK(interrupted && enabled && generation == 8);
    CHECK(busy_calls == 2 && progress_calls == 1 && wait_calls == 1);
}

HMI_TEST(speech_wait_distinguishes_completion_and_cancellation_before_the_first_poll)
{
    bool busy = true;
    bool cancelled = false;
    unsigned progress_calls = 0;
    unsigned wait_calls = 0;
    const auto observe = [&] {
        return hmi::app::wait_for_speech([&] { return busy; }, [&] { return cancelled; },
            [&] { ++progress_calls; }, [&] { ++wait_calls; busy = false; });
    };
    CHECK(!observe() && !busy && progress_calls == 1 && wait_calls == 1);
    CHECK(!observe() && progress_calls == 1 && wait_calls == 1);
    busy = true;
    cancelled = true;
    CHECK(observe() && busy && progress_calls == 1 && wait_calls == 1);
}

HMI_TEST(tts_preparation_can_use_a_current_draft_and_is_requested_once_per_recording)
{
    hmi::app::Recording recording;
    recording.started = true;
    hmi::app::CaptureGate gate;
    gate.phase = hmi::app::CaptureGate::Phase::Recording;
    const std::vector<hmi::engine::Transcript> events{{"已经识别出的文字", false, -1.0f}};
    CHECK(hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, true, events));
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, false, false, events));
    CHECK(hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
}

HMI_TEST(tts_preparation_accepts_confirmed_host_speech_before_the_first_draft)
{
    hmi::app::Recording recording;
    recording.started = true;
    hmi::app::CaptureGate gate;
    gate.phase = hmi::app::CaptureGate::Phase::Recording;

    CHECK(hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, {}, true));
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, false, false, {}, true));
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, true, {}, true));
    gate.stop_requested = true;
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, {}, true));
}

HMI_TEST(tts_preparation_ignores_empty_invalid_and_final_recognition_events)
{
    hmi::app::Recording recording;
    recording.started = true;
    hmi::app::CaptureGate gate;
    gate.phase = hmi::app::CaptureGate::Phase::Recording;
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, {}));
    for (const auto *text : {"", " \t\r\n", "　", "\xFF"})
    {
        const std::vector<hmi::engine::Transcript> events{{text, false, -1.0f}};
        CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    }
    const std::vector<hmi::engine::Transcript> final{{"结束后的文字不能再触发提前加载", true, -1.0f}};
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, final));
}

HMI_TEST(tts_preparation_stops_with_capture_release_limit_or_discard)
{
    hmi::app::Recording recording;
    recording.started = true;
    hmi::app::CaptureGate gate;
    gate.phase = hmi::app::CaptureGate::Phase::Recording;
    const std::vector<hmi::engine::Transcript> events{{"有效预览", false, -1.0f}};
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, false, true, false, events));
    gate.stop_requested = true;
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    gate.stop_requested = false;
    gate.phase = hmi::app::CaptureGate::Phase::Opening;
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    gate.phase = hmi::app::CaptureGate::Phase::Recording;
    recording.started = false;
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    recording.started = true;
    recording.ended = true;
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    recording.ended = false;
    recording.limit_reached = true;
    CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    recording.limit_reached = false;
    for (const auto discard : {hmi::app::Recording::Discard::Overrun,
                              hmi::app::Recording::Discard::Inference, hmi::app::Recording::Discard::BoardLink})
    {
        recording.discard = discard;
        CHECK(!hmi::app::recording_allows_tts_preparation(recording, gate, true, true, false, events));
    }
}

HMI_TEST(recording_audio_gate_refines_quiet_recordings_with_a_current_published_draft)
{
    using Decision = hmi::app::AudioGateDecision;
    hmi::app::VoiceSnapshot view;
    view.transcript_final = false;
    view.partial_revision = 3;
    view.last_transcript = "本次录音已经识别出的内容";
    hmi::app::Recording recording;
    recording.frames = 63840;
    recording.peak = 0.002254f;
    CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::RefineQuiet);
    CHECK(hmi::app::current_draft_bytes(view) == view.last_transcript.size());
    recording.frames = 35040;
    recording.peak = 0.002942f;
    view.partial_revision = 2;
    CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::RefineQuiet);
}

HMI_TEST(asr_final_normalization_keeps_peak_headroom_with_a_quiet_speech_gain_floor)
{
    std::vector<float> pcm(16000, 0.002f);
    CHECK(hmi::app::asr_normalization_gain(pcm) == 4.0f);
    CHECK(hmi::app::asr_normalization_gain(pcm, 8.0f) == 4.0f);
    pcm.front() = -0.32f;
    const float gain = hmi::app::asr_normalization_gain(pcm, 4.0f);
    CHECK(gain > 3.0f && gain < 4.0f);
    CHECK(std::abs(pcm.front() * gain) <= 1.0f);
    pcm.front() = 1.0f;
    CHECK(hmi::app::asr_normalization_gain(pcm, 4.0f) == 1.0f);

    std::fill(pcm.begin(), pcm.end(), 0.0008f);
    CHECK(hmi::app::asr_normalization_gain(pcm, 2.12f) == 2.12f);
}

HMI_TEST(recording_audio_gate_does_not_treat_prior_or_empty_text_as_a_current_draft)
{
    using Decision = hmi::app::AudioGateDecision;
    hmi::app::Recording recording;
    recording.frames = 35040;
    recording.peak = 0.002942f;
    hmi::app::VoiceSnapshot view;
    view.partial_revision = 2;
    view.last_transcript = "上一条已经完成的文字";
    CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::Quiet);
    CHECK(hmi::app::current_draft_bytes(view) == 0);
    view.transcript_final = false;
    view.partial_revision = 0;
    CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::Quiet);
    view.partial_revision = 2;
    for (const auto *text : {"", " \t\r\n", "　\t", "\xFF"})
    {
        view.last_transcript = text;
        CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::Quiet);
        CHECK(hmi::app::current_draft_bytes(view) == 0);
    }
}

HMI_TEST(recording_audio_gate_keeps_short_and_zero_audio_rejected_despite_a_draft)
{
    using Decision = hmi::app::AudioGateDecision;
    hmi::app::VoiceSnapshot view;
    view.transcript_final = false;
    view.partial_revision = 1;
    view.last_transcript = "不能让静音幻觉直接进入动作";
    hmi::app::Recording recording;
    recording.frames = 1599;
    recording.peak = 0.1f;
    CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::TooShort);
    recording.frames = 16000;
    for (const float peak : {0.0f, -0.1f, std::numeric_limits<float>::quiet_NaN(),
                             std::numeric_limits<float>::infinity()})
    {
        recording.peak = peak;
        CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::Silent);
    }
}

HMI_TEST(recording_audio_gate_keeps_the_original_normal_peak_boundary)
{
    using Decision = hmi::app::AudioGateDecision;
    hmi::app::Recording recording;
    recording.frames = 1600;
    hmi::app::VoiceSnapshot view;
    for (const float peak : {hmi::app::kQuietPeakThreshold, 0.003521f, 0.1f})
    {
        recording.peak = peak;
        CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::Refine);
    }
    recording.peak = 0.002999f;
    CHECK(hmi::app::recording_audio_decision(recording, view) == Decision::Quiet);
    CHECK(std::string_view(hmi::app::audio_gate_reason(Decision::TooShort)) == "too_short");
    CHECK(std::string_view(hmi::app::audio_gate_reason(Decision::Silent)) == "zero_or_invalid_peak");
    CHECK(std::string_view(hmi::app::audio_gate_reason(Decision::Quiet)) == "quiet_without_current_draft");
}

HMI_TEST(recording_audio_gate_vad_speech_rescues_quiet_input_without_bypassing_basic_validity)
{
    using Decision = hmi::app::AudioGateDecision;
    hmi::app::Recording recording;
    recording.frames = 16000;
    recording.peak = 0.0001f;
    hmi::app::VoiceSnapshot view;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = true;
    frontend.vad_enabled = true;
    frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.vad_chunks = 32;
    frontend.voiced_chunks = 1;
    frontend.voiced_frames = 512;
    frontend.speech_seen = true;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::RefineVad);
    recording.frames = 1599;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::TooShort);
    recording.frames = 16000;
    for (const float peak : {0.0f, -0.1f, std::numeric_limits<float>::quiet_NaN(),
                             std::numeric_limits<float>::infinity()})
    {
        recording.peak = peak;
        CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::Silent);
    }
}

HMI_TEST(recording_audio_gate_confident_vad_silence_requires_complete_evidence_and_no_current_text)
{
    using Decision = hmi::app::AudioGateDecision;
    hmi::app::Recording recording;
    recording.frames = 16000;
    recording.peak = 0.1f;
    hmi::app::VoiceSnapshot view;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = true;
    frontend.vad_enabled = true;
    frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.vad_chunks = 32;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::NoSpeech);
    view.transcript_final = false;
    view.partial_revision = 1;
    view.last_transcript = "低音量但本次已识别出的完整内容";
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::Refine);
    recording.peak = 0.0001f;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::RefineQuiet);
    view.transcript_final = true;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::NoSpeech);
    view.transcript_final = false;
    view.last_transcript = " \t　";
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::NoSpeech);
    view.last_transcript = "\xFF";
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::NoSpeech);
}

HMI_TEST(recording_audio_gate_requires_host_confirmation_for_automatic_board_input)
{
    using Decision = hmi::app::AudioGateDecision;
    using BoardSpeech = hmi::app::AutomaticBoardSpeech;
    hmi::app::Recording recording;
    recording.board_vad_id = 1;
    recording.frames = 32640;
    recording.peak = 0.020172f;
    recording.total_samples = recording.frames;
    recording.total_sum_squares = 0.0015 * 0.0015 * recording.total_samples;
    hmi::app::VoiceSnapshot view;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = true;
    frontend.vad_enabled = true;
    frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.vad_chunks = 63;
    CHECK(hmi::app::recording_has_board_speech(recording));
    CHECK(!hmi::app::has_confirmed_host_speech(frontend));
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend, BoardSpeech::Unconfirmed) ==
        Decision::UnconfirmedBoardSpeech);
    CHECK(!hmi::app::audio_requires_refinement(Decision::UnconfirmedBoardSpeech));

    // A brief detector hit and a plausible draft can both occur without reliable speech.
    frontend.speech_seen = true;
    frontend.voiced_chunks = 1;
    frontend.voiced_frames = 512;
    view.transcript_final = false;
    view.partial_revision = 1;
    view.last_transcript = "自动转写草稿";
    std::size_t draft_bytes = 0;
    CHECK(!hmi::app::has_confirmed_host_speech(frontend));
    CHECK(hmi::app::recording_audio_decision(recording, view, &draft_bytes, &frontend, BoardSpeech::Unconfirmed) ==
        Decision::UnconfirmedBoardSpeech);
    CHECK(draft_bytes == view.last_transcript.size());

    frontend.voiced_chunks = 3;
    frontend.voiced_frames = 1536;
    frontend.max_vad_probability = 0.8f;
    CHECK(hmi::app::has_confirmed_host_speech(frontend));
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend, BoardSpeech::Confirmed) ==
        Decision::Refine);
    recording.peak = 0.0001f;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend, BoardSpeech::Confirmed) ==
        Decision::RefineVad);
    recording.peak = 0.0f;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend, BoardSpeech::Confirmed) ==
        Decision::Silent);
    recording.frames = 320;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend, BoardSpeech::Unconfirmed) ==
        Decision::TooShort);
}

HMI_TEST(board_speech_confirmation_uses_enough_voiced_audio_from_a_working_host_detector)
{
    using Statistics = hmi::engine::AudioPreprocessorStatistics;
    Statistics frontend;
    frontend.ready = true;
    frontend.vad_enabled = true;
    frontend.speech_seen = true;
    frontend.max_vad_probability = 0.55f;
    frontend.voiced_frames = 1535;
    CHECK(!hmi::app::has_confirmed_host_speech(frontend));
    frontend.voiced_frames = 1536;
    CHECK(hmi::app::has_confirmed_host_speech(frontend));

    for (const auto flag : {&Statistics::ready, &Statistics::vad_enabled, &Statistics::speech_seen,
                            &Statistics::failed, &Statistics::raw_fallback})
    {
        auto invalid = frontend;
        invalid.*flag = !(invalid.*flag);
        CHECK(!hmi::app::has_confirmed_host_speech(invalid));
    }
}

HMI_TEST(short_board_speech_requires_a_finished_capture_with_sustained_host_evidence)
{
    hmi::app::Recording recording;
    recording.board_vad_id = 10;
    recording.frames = recording.total_samples = 19200;
    recording.peak = 0.087296f;
    recording.total_sum_squares = 0.004 * 0.004 * recording.total_samples;

    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = frontend.vad_enabled = frontend.speech_seen = frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.voiced_frames = 1024;
    frontend.voiced_chunks = 2;
    frontend.uncertain_chunks = 3;
    frontend.max_vad_probability = 0.521424f;
    using hmi::app::has_confirmed_short_board_speech;
    CHECK(!hmi::app::has_confirmed_host_speech(frontend));
    CHECK(has_confirmed_short_board_speech(recording, frontend));

    auto incomplete = frontend;
    incomplete.finished = false;
    CHECK(!has_confirmed_short_board_speech(recording, incomplete));
    incomplete.finished = true;
    --incomplete.input_frames;
    CHECK(!has_confirmed_short_board_speech(recording, incomplete));

    auto impulse = frontend;
    impulse.voiced_frames = 512;
    impulse.voiced_chunks = 1;
    impulse.max_vad_probability = 0.85f;
    CHECK(!has_confirmed_short_board_speech(recording, impulse));
    auto noise = frontend;
    noise.uncertain_chunks = 2;
    CHECK(!has_confirmed_short_board_speech(recording, noise));
    noise = frontend;
    noise.speech_seen = false;
    noise.voiced_frames = noise.voiced_chunks = 0;
    CHECK(!has_confirmed_short_board_speech(recording, noise));

    auto quiet = recording;
    quiet.total_sum_squares = 0;
    CHECK(!has_confirmed_short_board_speech(quiet, frontend));
    quiet = recording;
    quiet.echo_cancelled = true;
    CHECK(!has_confirmed_short_board_speech(quiet, frontend));

    auto longer = frontend;
    longer.input_frames = recording.frames = recording.total_samples = 32001;
    CHECK(!has_confirmed_short_board_speech(recording, longer));
}

HMI_TEST(board_speech_rechecks_only_quiet_uncertain_audio_and_needs_strong_confirmation)
{
    hmi::app::Recording recording;
    recording.frames = 25280;
    recording.peak = 0.02f;
    recording.total_samples = recording.frames;
    recording.total_sum_squares = 0.0024 * 0.0024 * recording.total_samples;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = frontend.vad_enabled = frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.speech_seen = true;
    frontend.voiced_frames = 1536;
    frontend.max_vad_probability = 0.429f;
    CHECK(!hmi::app::has_confirmed_host_speech(frontend));
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);
    frontend.uncertain_chunks = 12;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 4.0f);
    frontend.voiced_frames = 4096;
    CHECK(hmi::app::has_confirmed_host_speech(frontend));
    CHECK(!hmi::app::has_confirmed_quiet_board_speech(frontend));
    frontend.max_vad_probability = 0.7f;
    CHECK(hmi::app::has_confirmed_quiet_board_speech(frontend));
    frontend.input_frames = 50000;
    CHECK(!hmi::app::has_confirmed_quiet_board_speech(frontend));

    // An 860 ms field capture generated unrelated text after this short VAD spike.
    recording.frames = 13760;
    recording.total_samples = recording.frames;
    recording.total_sum_squares = 0.001357 * 0.001357 * recording.total_samples;
    frontend.input_frames = 13760;
    frontend.max_vad_probability = 0.363f;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);
    frontend.voiced_frames = 3584;
    frontend.max_vad_probability = 0.891f;
    CHECK(!hmi::app::has_confirmed_quiet_board_speech(frontend));
}

HMI_TEST(board_speech_rechecks_higher_levels_only_with_raw_evidence_and_peak_headroom)
{
    hmi::app::Recording recording;
    recording.frames = recording.total_samples = 67520;
    recording.peak = 0.4f;
    recording.total_sum_squares = 0.00472 * 0.00472 * recording.total_samples;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = frontend.vad_enabled = frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.max_vad_probability = 0.259f;
    frontend.uncertain_chunks = 4;
    const float gain = hmi::app::quiet_board_speech_recheck_gain(recording, frontend);
    CHECK(gain > 2.47f && gain < 2.48f);
    CHECK(recording.peak * gain <= 1.0f);
    CHECK(!hmi::app::has_confirmed_quiet_board_speech(frontend));

    frontend.max_vad_probability = 0.199f;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);
    frontend.max_vad_probability = 0.259f;
    frontend.uncertain_chunks = 3;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);
    frontend.uncertain_chunks = 4;
    recording.total_sum_squares = 0.0066 * 0.0066 * recording.total_samples;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);

    recording.peak = 0.072225f;
    frontend.uncertain_chunks = 13;
    const float repeated_evidence_gain = hmi::app::quiet_board_speech_recheck_gain(recording, frontend);
    CHECK(repeated_evidence_gain > 2.11f && repeated_evidence_gain < 2.13f);
    CHECK(recording.peak * repeated_evidence_gain <= 1.0f);
    CHECK(!hmi::app::has_confirmed_quiet_board_speech(frontend));

    recording.echo_cancelled = true;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);
    recording.echo_cancelled = false;
    frontend.max_vad_probability = 0.249f;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);
    frontend.max_vad_probability = 0.259f;
    recording.total_sum_squares = 0.0071 * 0.0071 * recording.total_samples;
    CHECK(hmi::app::quiet_board_speech_recheck_gain(recording, frontend) == 1.0f);
}

HMI_TEST(echo_cancelled_audio_uses_host_speech_evidence_even_if_the_watch_triggered)
{
    hmi::app::Recording recording;
    recording.board_vad_id = 1;
    recording.frames = 24000;
    recording.peak = 0.05f;
    recording.total_samples = recording.frames;
    recording.total_sum_squares = 0.0001 * recording.total_samples;
    CHECK(hmi::app::recording_has_board_speech(recording));
    recording.echo_cancelled = true;
    CHECK(!hmi::app::recording_has_board_speech(recording));
}

HMI_TEST(recording_audio_gate_uncertain_or_short_vad_preserves_quiet_speech_for_final_recognition)
{
    using Decision = hmi::app::AudioGateDecision;
    hmi::app::Recording recording;
    recording.frames = 16000;
    recording.peak = 0.0001f;
    hmi::app::VoiceSnapshot view;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = true;
    frontend.vad_enabled = true;
    frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.vad_chunks = 32;
    frontend.uncertain_chunks = 1;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::RefineUncertain);
    frontend.uncertain_chunks = 0;
    frontend.input_frames = 7999;
    frontend.vad_chunks = 15;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::RefineUncertain);
    frontend.input_frames = 8000;
    frontend.vad_chunks = 16;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) == Decision::NoSpeech);
    frontend.finished = false;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) != Decision::NoSpeech);
}

HMI_TEST(recording_audio_gate_failed_or_bypassed_vad_keeps_the_raw_audio_policy)
{
    hmi::app::Recording recording;
    recording.frames = 16000;
    hmi::app::VoiceSnapshot view;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = true;
    frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.vad_chunks = 32;
    for (const unsigned reason : {1u, 2u, 3u})
    {
        frontend.vad_enabled = reason != 1;
        frontend.failed = reason == 2;
        frontend.raw_fallback = reason == 3;
        for (const float peak : {0.0001f, 0.1f})
        {
            recording.peak = peak;
            CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) ==
                hmi::app::recording_audio_decision(recording, view));
        }
    }
}

HMI_TEST(recording_vad_silence_does_not_release_the_capture_gate)
{
    hmi::app::Recording recording;
    recording.started = true;
    recording.frames = 16000;
    recording.peak = 0.0001f;
    hmi::app::CaptureGate gate;
    gate.phase = hmi::app::CaptureGate::Phase::Recording;
    gate.available = true;
    gate.held = true;
    gate.requested = true;
    hmi::app::VoiceSnapshot view;
    hmi::engine::AudioPreprocessorStatistics frontend;
    frontend.ready = true;
    frontend.vad_enabled = true;
    frontend.finished = true;
    frontend.input_frames = recording.frames;
    frontend.vad_chunks = 32;
    CHECK(hmi::app::recording_audio_decision(recording, view, nullptr, &frontend) ==
        hmi::app::AudioGateDecision::NoSpeech);
    CHECK(gate.update(hmi::app::CaptureEvent::HoldBegin) == hmi::app::CaptureGate::Request::None);
    CHECK(recording.started && !recording.ended && !gate.stop_requested);
    CHECK(gate.phase == hmi::app::CaptureGate::Phase::Recording);
    CHECK(gate.update(hmi::app::CaptureEvent::HoldEnd) == hmi::app::CaptureGate::Request::Stop);
}

namespace
{
struct RecordingReplayFixture
{
    unsigned resets = 0;
    unsigned begins = 0;
    unsigned pushes = 0;
    unsigned fail_push = 0;
    bool begin_ok = true;
    bool preview_requested = false;
    std::uint64_t request_id = 0;
    std::vector<float> audio;
    std::vector<std::size_t> chunks;

    void reset() { ++resets; audio.clear(); chunks.clear(); }
    bool begin(std::string *, std::uint64_t id) { ++begins; request_id = id; return begin_ok; }
    bool push(const float *samples, std::size_t count, std::vector<hmi::engine::Transcript> &,
              std::string *error, bool allow_preview)
    {
        preview_requested = preview_requested || allow_preview;
        if (++pushes == fail_push)
        {
            if (error) *error = "fixture replay push failed";
            return false;
        }
        audio.insert(audio.end(), samples, samples + count);
        chunks.push_back(count);
        return true;
    }
};
}

HMI_TEST(quic_archive_policy_keeps_a_complete_sixty_second_prefix)
{
    using hmi::app::quic_archive_policy;
    hmi::net::Esp32Audio::CaptureStatistics link;
    link.have_final_status = true;
    link.frames_offered = 3004;
    link.frames_received = 3004;

    auto policy = quic_archive_policy(link, 960000);
    CHECK(!policy.recover_tail && !policy.incomplete_without_archive);

    link.frames_received -= 1;
    link.frames_plc_concealed = 1;
    policy = quic_archive_policy(link, 960000);
    CHECK(!policy.recover_tail && policy.incomplete_without_archive);

    link.frames_plc_concealed = 0;
    link.have_final_status = false;
    policy = quic_archive_policy(link, 960000);
    CHECK(!policy.recover_tail && policy.incomplete_without_archive);

    link.have_final_status = true;
    link.frames_offered = 1504;
    link.frames_received = 1504;
    policy = quic_archive_policy(link, 480000);
    CHECK(policy.recover_tail && policy.incomplete_without_archive);
}

HMI_TEST(recording_replay_refeeds_the_complete_current_buffer_without_previews)
{
    RecordingReplayFixture session;
    session.audio = {99.0f};
    const std::vector<float> recording{0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f};
    std::string error;
    CHECK(hmi::app::replay_recording_audio(session, recording, 3, 71, &error, [] { return false; }));
    CHECK(session.resets == 1 && session.begins == 1 && session.request_id == 71);
    CHECK(session.audio == recording && !session.preview_requested);
    CHECK(session.chunks == std::vector<std::size_t>({3, 3, 1}));
    CHECK(hmi::app::replay_recording_audio(session, recording, 100, 72, &error, [] { return false; }));
    CHECK(session.audio == recording && session.request_id == 72);
    CHECK(session.chunks == std::vector<std::size_t>{recording.size()});

    std::vector<float> long_recording(960000, 0.125f);
    long_recording.back() = -0.5f;
    CHECK(hmi::app::replay_recording_audio(session, long_recording, 16000, 73, &error, [] { return false; }));
    CHECK(session.audio == long_recording && session.request_id == 73 && !session.preview_requested);
}

HMI_TEST(recording_replay_validates_bounds_and_stops_on_cancellation_or_session_failure)
{
    const std::vector<float> recording(7, 0.125f);
    std::string error;
    RecordingReplayFixture invalid;
    CHECK(!hmi::app::replay_recording_audio(invalid, {}, 3, 1, &error, [] { return false; }));
    CHECK(!hmi::app::replay_recording_audio(invalid, recording, 0, 1, &error, [] { return false; }));
    CHECK(!hmi::app::replay_recording_audio(invalid, std::vector<float>(960001), 3, 1,
        &error, [] { return false; }));
    CHECK(invalid.resets == 0 && invalid.begins == 0 && invalid.pushes == 0);
    RecordingReplayFixture cancelled;
    CHECK(!hmi::app::replay_recording_audio(cancelled, recording, 3, 1, &error, [] { return true; }));
    CHECK(cancelled.resets == 1 && cancelled.begins == 0 && cancelled.pushes == 0);
    unsigned polls = 0;
    CHECK(!hmi::app::replay_recording_audio(cancelled, recording, 3, 2, &error, [&] { return ++polls == 3; }));
    CHECK(cancelled.audio == std::vector<float>(3, 0.125f) && cancelled.pushes == 1);
    RecordingReplayFixture failed;
    failed.fail_push = 2;
    CHECK(!hmi::app::replay_recording_audio(failed, recording, 3, 3, &error, [] { return false; }));
    CHECK(failed.pushes == 2 && failed.audio.size() == 3 && !error.empty());
    failed.begin_ok = false;
    CHECK(!hmi::app::replay_recording_audio(failed, recording, 3, 4, &error, [] { return false; }));
    CHECK(failed.audio.empty() && failed.pushes == 2);
}

HMI_TEST(recovered_capture_partitions_the_complete_timeline_at_a_quiet_boundary)
{
    constexpr std::size_t limit = 30 * 16000;
    constexpr std::size_t quiet_end = limit - 3200;
    std::vector<float> audio(1751 * 320, 0.25f);
    std::fill_n(audio.begin() + quiet_end - 320, 320, 0.001f);
    const std::span<const float> pcm(audio);
    const auto cut = hmi::app::archive_window_boundary(pcm, limit);
    CHECK(cut == quiet_end);
    CHECK(cut + hmi::app::archive_window_boundary(pcm.subspan(cut), limit) == pcm.size());
    CHECK(hmi::app::archive_window_boundary(pcm, 30) == 30);
    CHECK(hmi::app::archive_window_boundary({}, limit) == 0);
}

HMI_TEST(recovered_windows_trim_confirmed_silence_without_removing_uncertain_quiet_speech)
{
    const std::vector<float> pcm(16000, 0.0005f);
    hmi::engine::AudioPreprocessorStatistics vad;
    vad.ready = vad.finished = vad.vad_enabled = true;
    vad.input_frames = vad.output_frames = pcm.size();
    vad.vad_chunks = 20;
    CHECK(hmi::app::archive_window_final_frames(vad, pcm, false) == 0);
    vad.uncertain_chunks = 1;
    CHECK(hmi::app::archive_window_final_frames(vad, pcm, false) == pcm.size());
    vad.speech_seen = true;
    vad.last_possible_speech_end = 6400;
    CHECK(hmi::app::archive_window_final_frames(vad, pcm, false) == 9600);
    CHECK(hmi::app::archive_window_final_frames(vad, pcm, true) == pcm.size());
    vad.failed = true;
    CHECK(hmi::app::archive_window_final_frames(vad, pcm, false) == pcm.size());
    const std::array<float, 320> silent{};
    CHECK(hmi::app::archive_window_final_frames({}, silent, false) == 0);
}

HMI_TEST(archived_asr_sample_keeps_the_recognized_window_order_and_capture_bound)
{
    const std::array normalized{0.25f, 0.5f};
    const std::array selected{0.75f, 1.0f};
    constexpr std::size_t limit = 3;
    std::vector<float> sample;
    hmi::app::store_asr_sample_frames(sample, normalized, limit, true);
    hmi::app::store_asr_sample_frames(sample, selected, limit, true);
    CHECK((sample == std::vector<float>{0.25f, 0.5f, 0.75f}));
    hmi::app::store_asr_sample_frames(sample, selected, limit, true);
    CHECK((sample == std::vector<float>{0.25f, 0.5f, 0.75f}));
    hmi::app::store_asr_sample_frames(sample, selected, limit, false);
    CHECK((sample == std::vector<float>{0.75f, 1.0f}));
}

HMI_TEST(preview_publication_timing_ignores_empty_and_unpublished_candidates)
{
    hmi::app::PreviewPublicationTiming timing;
    const auto empty = timing.observe({"", false, -1.0f}, true, 1000, 1100);
    CHECK(empty.published && !empty.nonempty && empty.text_bytes == 0);
    CHECK(empty.first_nonempty_ms < 0 && empty.nonempty_gap_ms < 0);
    const auto discarded = timing.observe({"文字", false, -1.0f}, false, 1000, 1200);
    CHECK(!discarded.published && discarded.nonempty && discarded.text_bytes == 6);
    CHECK(discarded.first_nonempty_ms < 0 && discarded.nonempty_gap_ms < 0);
    const auto first = timing.observe({"本次预览", false, -1.0f}, true, 1000, 1400);
    CHECK(first.published && first.nonempty && first.text_bytes == 12);
    CHECK(first.first_nonempty_ms == 400 && first.nonempty_gap_ms < 0);
}

HMI_TEST(preview_publication_timing_measures_only_nonempty_published_gaps)
{
    hmi::app::PreviewPublicationTiming timing;
    CHECK(timing.observe({"首段", false, -1.0f}, true, 1000, 1400).first_nonempty_ms == 400);
    const auto empty = timing.observe({"", false, -1.0f}, true, 1000, 1600);
    CHECK(empty.published && !empty.nonempty && empty.first_nonempty_ms == 400 && empty.nonempty_gap_ms < 0);
    const auto discarded = timing.observe({"未发布候选", false, -1.0f}, false, 1000, 1800);
    CHECK(!discarded.published && discarded.first_nonempty_ms == 400 && discarded.nonempty_gap_ms < 0);
    const auto next = timing.observe({"更正后的完整预览", false, -1.0f}, true, 1000, 2200);
    CHECK(next.first_nonempty_ms == 400 && next.nonempty_gap_ms == 800);
    const auto later = timing.observe({"继续说话", false, -1.0f}, true, 1000, 2500);
    CHECK(later.first_nonempty_ms == 400 && later.nonempty_gap_ms == 300);
}

HMI_TEST(preview_publication_timing_reset_and_missing_clock_do_not_invent_a_first_text_delay)
{
    hmi::app::PreviewPublicationTiming timing;
    CHECK(timing.observe({"未开始", false, -1.0f}, true, 0, 1000).first_nonempty_ms < 0);
    CHECK(timing.observe({"错误时刻", false, -1.0f}, true, 1000, 999).first_nonempty_ms < 0);
    const auto final = timing.observe({"终稿", true, -1.0f}, true, 1000, 1200);
    CHECK(!final.published && final.first_nonempty_ms < 0);
    CHECK(timing.observe({"首段", false, -1.0f}, true, 1000, 1400).first_nonempty_ms == 400);
    timing.reset();
    const auto restarted = timing.observe({"新一次录音", false, -1.0f}, true, 5000, 5500);
    CHECK(restarted.first_nonempty_ms == 500 && restarted.nonempty_gap_ms < 0);
    hmi::app::Recording recording;
    recording.started_at_ms = 5000;
    recording = {};
    CHECK(recording.started_at_ms == 0);
}

HMI_TEST(recording_release_stops_new_previews_before_the_device_finishes_closing)
{
    hmi::app::Recording recording;
    recording.started = true;
    hmi::app::CaptureGate gate;
    gate.phase = hmi::app::CaptureGate::Phase::Recording;
    CHECK(hmi::app::recording_allows_preview(recording, gate, true));
    // The microphone may still be closing; neither condition needs ended=true.
    CHECK(!hmi::app::recording_allows_preview(recording, gate, false));
    gate.stop_requested = true;
    CHECK(!hmi::app::recording_allows_preview(recording, gate, true));
    gate.stop_requested = false;
    recording.ended = true;
    CHECK(!hmi::app::recording_allows_preview(recording, gate, true));
}

HMI_TEST(board_preview_backlog_allows_only_the_first_attempt_under_pressure)
{
    using namespace hmi::app;
    Recording recording;
    CHECK(!defer_board_preview(recording, 6400));
    recording.preview_started = true;
    recording.dictation_preview.publish(clean_dictation("嗯。"));
    CHECK(recording.dictation_preview.latest().empty());
    CHECK(defer_board_preview(recording, 3200));
    CHECK(!defer_board_preview(recording, 3199));
    recording.dictation_preview.publish("首段");
    CHECK(defer_board_preview(recording, 3200));
}

HMI_TEST(capture_hud_reports_the_current_recording_and_recognition_phase)
{
    using namespace hmi::app;
    Recording recording;
    recording.started = true;
    recording.last_audio_at_ms = 1000;
    recording.live_target.native_window = 1;
    CaptureGate gate;
    gate.phase = CaptureGate::Phase::Recording;
    CHECK(capture_hud_phase(recording, gate, true, false, 1100) == CaptureHudPhase::Hidden);
    recording.frames = 320;
    CHECK(capture_hud_phase(recording, gate, true, false, 1100) == CaptureHudPhase::Hidden);
    recording.dictation_preview.publish("误触发的草稿");
    CHECK(capture_hud_phase(recording, gate, true, false, 1100) == CaptureHudPhase::Hidden);
    CHECK(capture_hud_phase(recording, gate, false, false, 1100) == CaptureHudPhase::Hidden);
    recording.dictation_preview = {};
    recording.hud_speech_confirmed = true;
    CHECK(capture_hud_phase(recording, gate, true, false, 1100) == CaptureHudPhase::Listening);
    recording.preview_started = true;
    CHECK(capture_hud_phase(recording, gate, true, false, 1100) == CaptureHudPhase::Recognizing);
    recording.dictation_preview.publish("本次草稿");
    CHECK(capture_hud_phase(recording, gate, true, false, 1100) == CaptureHudPhase::Streaming);
    CHECK(capture_hud_phase(recording, gate, true, true, 1100) == CaptureHudPhase::CapturingForFinal);
    CHECK(capture_hud_phase(recording, gate, true, false, 1400) == CaptureHudPhase::Hidden);

    gate.stop_requested = true;
    CHECK(capture_hud_phase(recording, gate, false, false, 1400) == CaptureHudPhase::Finalizing);
    gate.finish(true);
    CHECK(capture_hud_phase(recording, gate, false, true, 1500) == CaptureHudPhase::Finalizing);
    recording.discard = Recording::Discard::BoardLink;
    CHECK(capture_hud_phase(recording, gate, false, false, 1500) == CaptureHudPhase::Hidden);
}

HMI_TEST(capture_hud_prefers_the_caret_and_uses_a_waveform_for_unanchored_editors)
{
    using hmi::app::detail::capture_hud_placement;
    const RECT work{0, 0, 1920, 1040};
    const RECT app{200, 140, 1200, 880};
    const RECT caret{300, 530, 301, 550};
    const auto under_input = capture_hud_placement(caret, app, work, 96, true, true);
    CHECK(under_input && under_input->show_text && under_input->position.x == caret.left &&
        under_input->position.y == caret.bottom + 8);

    const auto custom_editor = capture_hud_placement(std::nullopt, app, work, 96, true, true);
    CHECK(custom_editor && !custom_editor->show_text &&
        custom_editor->position.x == (app.left + app.right - custom_editor->size.cx) / 2 &&
        custom_editor->position.y + custom_editor->size.cy == app.bottom - 8);

    const auto maximized_editor = capture_hud_placement(work, work, work, 96, true, true);
    CHECK(maximized_editor && !maximized_editor->show_text &&
        maximized_editor->position.y + maximized_editor->size.cy == work.bottom - 8);
    CHECK(!capture_hud_placement(std::nullopt, app, work, 96, false, true));
    CHECK(!capture_hud_placement(work, work, work, 96, false, true));
}

HMI_TEST(capture_hud_docked_meter_fits_a_small_window_on_a_scaled_secondary_display)
{
    using hmi::app::detail::capture_hud_placement;
    const RECT work{-1920, -80, 0, 1000};
    const RECT app{-1200, 930, -920, 1010};
    const auto meter = capture_hud_placement(std::nullopt, app, work, 144, true, false);
    CHECK(meter && meter->slim && !meter->show_text && meter->size.cx == 256 && meter->size.cy == 42);
    if (meter)
    {
        CHECK(meter->position.x == app.left + 12);
        CHECK(meter->position.y + meter->size.cy == work.bottom - 12);
    }
    const RECT invisible{-300, 1010, -100, 1100};
    CHECK(!capture_hud_placement(std::nullopt, invisible, work, 144, true, false));
}

HMI_TEST(capture_hud_shows_docked_preview_for_a_verified_window_without_editor_bounds)
{
    using hmi::app::detail::capture_hud_placement;
    const RECT work{0, 0, 1920, 1040};
    const RECT app{200, 140, 1200, 880};
    const auto preview = capture_hud_placement(std::nullopt, app, work, 96, true, true, true);
    CHECK(preview && preview->show_text && !preview->slim && preview->size.cy == 116);
    if (preview)
    {
        CHECK(preview->position.x == (app.left + app.right - preview->size.cx) / 2);
        CHECK(preview->position.y + preview->size.cy == app.bottom - 8);
    }

    const auto final = capture_hud_placement(std::nullopt, app, work, 96, false, true, true);
    CHECK(final && final->show_text && final->size.cy == 84);
    CHECK(!capture_hud_placement(std::nullopt, app, work, 96, false, false, true));

    const RECT short_app{200, 140, 560, 220};
    const auto compact = capture_hud_placement(std::nullopt, short_app, work, 96, true, true, true);
    CHECK(compact && compact->slim && compact->show_text && compact->size.cy == 48);
    const RECT narrow_app{200, 140, 460, 880};
    const auto meter = capture_hud_placement(std::nullopt, narrow_app, work, 96, true, true, true);
    CHECK(meter && !meter->show_text && meter->size.cy == 46);
}

HMI_TEST(capture_waveform_preserves_extrema_across_audio_callbacks)
{
    hmi::app::CaptureWaveform waveform;
    hmi::app::CaptureHudState state;
    std::array<float, 79> first;
    first.fill(0.25f);
    waveform.push(first);
    waveform.snapshot(state);
    CHECK(state.waveform_count == 0);

    waveform.push(std::array{-0.75f, -0.25f});
    waveform.snapshot(state);
    CHECK(state.waveform_count == 1);
    CHECK(state.waveform[0].minimum == -0.75f && state.waveform[0].maximum == 0.25f);

    first.fill(-0.5f);
    waveform.push(first);
    waveform.snapshot(state);
    CHECK(state.waveform_count == 2);
    CHECK(state.waveform[1].minimum == -0.5f && state.waveform[1].maximum == -0.25f);
}

HMI_TEST(capture_waveform_keeps_only_the_latest_normalized_audio_buckets)
{
    hmi::app::CaptureWaveform waveform;
    std::array<float, 80> samples;
    for (std::size_t i = 0; i < hmi::app::capture_waveform_bins + 3; ++i)
    {
        samples.fill(static_cast<float>(i) / 100.0f);
        waveform.push(samples);
    }
    hmi::app::CaptureHudState state;
    waveform.snapshot(state);
    CHECK(state.waveform_count == state.waveform.size());
    for (std::size_t i = 0; i < state.waveform_count; ++i)
    {
        const auto expected = static_cast<float>(i + 3) / 100.0f;
        CHECK(state.waveform[i].minimum == expected && state.waveform[i].maximum == expected);
    }

    samples.fill(std::numeric_limits<float>::quiet_NaN());
    waveform.push(samples);
    waveform.snapshot(state);
    CHECK(state.waveform.back().minimum == 0.0f && state.waveform.back().maximum == 0.0f);
    samples.front() = -2.0f;
    samples.back() = 2.0f;
    waveform.push(samples);
    waveform.snapshot(state);
    CHECK(state.waveform.back().minimum == -1.0f && state.waveform.back().maximum == 1.0f);
}

HMI_TEST(input_delivery_aggregation_preserves_uncertainty_and_transport_semantics)
{
    using Delivery = hmi::action::InputDelivery;
    const auto merge = [](Delivery first, Delivery second) {
        hmi::action::InsertResult total;
        hmi::action::InsertResult item;
        item.ok = first != Delivery::NotSent;
        item.delivery = first;
        hmi::app::accumulate_input_result(total, item, 0);
        item.ok = second != Delivery::NotSent;
        item.delivery = second;
        hmi::app::accumulate_input_result(total, item, 1);
        return total;
    };
    for (const auto delivery : {Delivery::Verified, Delivery::DeliveredUnverified})
    {
        const auto mismatch_first = merge(Delivery::Mismatch, delivery);
        const auto mismatch_last = merge(delivery, Delivery::Mismatch);
        CHECK(mismatch_first.delivery == Delivery::Mismatch && mismatch_last.delivery == Delivery::Mismatch);
        CHECK(!mismatch_first.ok && !mismatch_last.ok);
        CHECK(merge(Delivery::Unknown, delivery).delivery == Delivery::Unknown);
        CHECK(merge(delivery, Delivery::Unknown).delivery == Delivery::Unknown);
    }
    CHECK(merge(Delivery::Verified, Delivery::Verified).delivery == Delivery::Verified);
    const auto unverified = merge(Delivery::Verified, Delivery::DeliveredUnverified);
    CHECK(unverified.delivery == Delivery::DeliveredUnverified && unverified.ok);
    CHECK(merge(Delivery::NotSent, Delivery::Verified).delivery == Delivery::Unknown);
    CHECK(merge(Delivery::Verified, Delivery::NotSent).delivery == Delivery::Unknown);
    CHECK(merge(Delivery::NotSent, Delivery::NotSent).delivery == Delivery::NotSent);
}

HMI_TEST(input_diagnostics_keep_unknown_values_null_and_report_font_without_a_cause_claim)
{
    hmi::action::InsertResult input;
    input.ok = true;
    input.delivery = hmi::action::InputDelivery::DeliveredUnverified;
    input.send_input_attempted = true;
    input.send_input_calls = 1;
    const auto unknown = hmi::app::input_result_fields(input, 1);
    CHECK(std::get<std::string>(unknown.find("delivery")->data) == "delivered_unverified");
    CHECK(!std::get<bool>(unknown.find("verification_attempted")->data));
    for (const auto *key : {"delivery_ms", "verification_before_ms", "verification_after_ms", "verification_reason",
                            "focus_reason", "automation_control_type", "control_class", "control_unicode",
                            "font_name", "font_evidence", "modifiers"})
        CHECK(std::holds_alternative<std::nullptr_t>(unknown.find(key)->data));
    input.delivery = hmi::action::InputDelivery::Verified;
    input.verification_attempted = true;
    input.verification_before_ms = 2.5;
    input.verification_after_ms = 3.5;
    input.verification_reason = "selection_edit_matched";
    input.delivery_ms = 7.5;
    input.focus_reason = "writable_native_edit";
    input.automation_control_type = 50004;
    input.control_class = "RichEditD2DPT";
    input.control_unicode = 1;
    input.modifiers = 2;
    input.modifiers_observed = true;
    input.font_name = "Microsoft YaHei";
    const auto known = hmi::app::input_result_fields(input, 1);
    CHECK(std::get<bool>(known.find("control_unicode")->data));
    CHECK(std::get<double>(known.find("modifiers")->data) == 2.0);
    CHECK(std::get<double>(known.find("verification_before_ms")->data) == 2.5);
    CHECK(std::get<double>(known.find("verification_after_ms")->data) == 3.5);
    CHECK(std::get<double>(known.find("delivery_ms")->data) == 7.5);
    CHECK(std::get<std::string>(known.find("focus_reason")->data) == input.focus_reason);
    CHECK(std::get<double>(known.find("automation_control_type")->data) == 50004.0);
    CHECK(std::get<std::string>(known.find("font_name")->data) == input.font_name);
    CHECK(std::get<std::string>(known.find("font_evidence")->data) == "provider_report_only");
    CHECK(!known.find("font_problem") && !known.find("font_verified"));
}

HMI_TEST(input_aggregation_keeps_mismatch_evidence_and_does_not_invent_complete_verification_timing)
{
    hmi::action::InsertResult first;
    first.ok = true; // Defensive host normalization must still reject an explicit mismatch.
    first.delivery = hmi::action::InputDelivery::Mismatch;
    first.verification_attempted = true;
    first.verification_before_ms = 2.0;
    first.verification_after_ms = -1.0;
    first.verification_reason = "observed_text_differs";
    first.delivery_ms = 6.0;
    first.control_class = "Edit";
    first.control_unicode = 1;
    first.font_name = "First font";
    first.modifiers = 1;
    first.modifiers_observed = true;
    first.send_input_calls = 1;
    hmi::action::InsertResult total;
    hmi::app::accumulate_input_result(total, first, 0);
    auto later = first;
    later.delivery = hmi::action::InputDelivery::Verified;
    later.verification_before_ms = 3.0;
    later.verification_after_ms = 4.0;
    later.verification_reason = "selection_edit_matched";
    later.control_class = "Other editor";
    later.control_unicode = 0;
    later.font_name = "Other font";
    later.modifiers = 2;
    hmi::app::accumulate_input_result(total, later, 1);
    CHECK(!total.ok && total.delivery == hmi::action::InputDelivery::Mismatch);
    CHECK(total.verification_reason == "observed_text_differs");
    CHECK(total.verification_before_ms == 5.0 && total.verification_after_ms < 0.0);
    CHECK(total.control_class.empty() && total.font_name.empty() && total.control_unicode < 0);
    CHECK(total.modifiers == 3 && total.modifiers_observed && total.send_input_calls == 2);
    const auto fields = hmi::app::input_result_fields(total, 2);
    CHECK(std::holds_alternative<std::nullptr_t>(fields.find("delivery_ms")->data));
    CHECK(std::holds_alternative<std::nullptr_t>(fields.find("verification_after_ms")->data));
    CHECK(std::holds_alternative<std::nullptr_t>(fields.find("font_name")->data));
}

HMI_TEST(normalize_fullwidth_and_ascii_without_corrupting_chinese)
{
    CHECK(hmi::action::normalize("　ＡＢＣ１２３！　") == "abc123!");
    CHECK(hmi::action::normalize(" \tOpen 计算器\r\n") == "open 计算器");
    CHECK(hmi::action::normalize("　 \n").empty());
}

HMI_TEST(board_dictation_uses_one_caret_text_action)
{
    hmi::app::Pending pending;
    pending.transcript.text = "  请帮我检查 Codex 的输入框 ＡＢＣ。  ";
    pending.transcript.confidence = -1.0f;
    pending.released_at = 1000;
    pending.target.pid = 42;
    pending.target.native_window = 100;
    pending.target.process = "Codex.exe";
    pending.window = reinterpret_cast<HWND>(pending.target.native_window);
    const auto job = hmi::app::transcript_job(pending, 2000);
    CHECK(job.event.rule == "Dictation");
    CHECK(job.event.transcript == pending.transcript.text);
    CHECK(job.event.confidence == -1.0f);
    CHECK(job.event.at_ms == pending.released_at);
    CHECK(job.target.pid == pending.target.pid);
    CHECK(job.target.native_window == pending.target.native_window);
    CHECK(job.window == pending.window);
    CHECK(job.actions.size() == 1);
    if (job.actions.size() != 1) return;
    CHECK(job.actions[0].kind == "text");
    CHECK(job.actions[0].params.at("target") == "sendinput");
    CHECK(job.actions[0].params.at("text") == pending.transcript.text);

    unsigned insertions = 0;
    std::string inserted;
    hmi::action::Context context;
    context.insert_text = [&](std::string_view text) {
        ++insertions;
        inserted = text;
        return true;
    };
    const auto result = hmi::action::execute(job.actions[0], context);
    CHECK(result.ok);
    CHECK(insertions == 1);
    CHECK(inserted == pending.transcript.text);
}

HMI_TEST(board_dictation_types_phrases_that_sound_like_commands)
{
    hmi::app::Pending pending;
    pending.transcript = {"打开计算器。", true, -1.0f};
    pending.target.pid = 42;
    pending.target.native_focus = 101;
    const auto job = hmi::app::transcript_job(pending, 2000);
    CHECK(job.target.native_focus == 101 && job.fallback_dictation);
    CHECK(job.actions.size() == 1);
    if (job.actions.size() != 1) return;
    CHECK(job.actions.front().kind == "text");
    CHECK(job.actions.front().params.at("text") == pending.transcript.text);
}

HMI_TEST(board_dictation_dispatches_cleaned_text_and_keeps_empty_final_eligible_to_clear_a_draft)
{
    hmi::app::Pending pending;
    pending.transcript = {"嗯，周五上午九点。", true, -1.0f};
    const auto job = hmi::app::transcript_job(pending, 2000);
    CHECK(job.event.transcript == "周五上午九点。");
    CHECK(job.actions.size() == 1);
    if (job.actions.size() == 1) CHECK(job.actions.front().params.at("text") == job.event.transcript);

    pending.transcript.text = "嗯，呃。";
    const auto empty = hmi::app::transcript_job(pending, 2000);
    CHECK(empty.event.transcript.empty());
    CHECK(empty.fallback_dictation);
    CHECK(empty.actions.empty());
}

HMI_TEST(board_dictation_ignores_blank_results)
{
    hmi::app::Pending pending;
    for (const std::string &text : {std::string{}, std::string(" \t\r\n　")})
    {
        pending.transcript = {text, true, -1.0f};
        const auto job = hmi::app::transcript_job(pending, 2000);
        CHECK(job.actions.empty());
        CHECK(job.event.rule.empty());
    }
}

HMI_TEST(board_vad_status_waits_for_capture_and_output_to_finish)
{
    using Gate = hmi::app::CaptureGate;
    Gate gate;
    CHECK(!hmi::app::board_capture_ready(gate, false));
    gate.available = true;
    CHECK(hmi::app::board_capture_ready(gate, false));
    CHECK(!hmi::app::board_capture_ready(gate, true));
    gate.requested = true;
    CHECK(!hmi::app::board_capture_ready(gate, false));
    gate.requested = false;
    for (const auto phase : {Gate::Phase::Opening, Gate::Phase::Recording, Gate::Phase::Processing})
    {
        gate.phase = phase;
        CHECK(!hmi::app::board_capture_ready(gate, false));
    }
    gate.finish();
    CHECK(hmi::app::board_capture_ready(gate, false));
}

HMI_TEST(board_vad_protocol_accepts_unsigned_ids_and_scopes_start_and_end)
{
    using hmi::app::parse_board_vad_id;
    CHECK(parse_board_vad_id("vad_start:0", "vad_start:") == std::uint32_t{0});
    CHECK(parse_board_vad_id("vad_end:4294967295", "vad_end:") == std::uint32_t{4294967295});
    CHECK(!parse_board_vad_id("vad_start:1", "vad_end:"));
    CHECK(!parse_board_vad_id("vad_start:", "vad_start:"));
    CHECK(!parse_board_vad_id("vad_start:-1", "vad_start:"));
    CHECK(!parse_board_vad_id("vad_start:4294967296", "vad_start:"));
    CHECK(!parse_board_vad_id("vad_start:1x", "vad_start:"));
}

HMI_TEST(board_barge_requires_playback_and_does_not_replace_pending_input)
{
    using hmi::app::board_barge_ready;
    using Gate = hmi::app::CaptureGate;
    Gate gate;
    gate.available = true;
    CHECK(board_barge_ready(gate, true, false, false, false));
    CHECK(board_barge_ready(gate, true, false, true, true));
    CHECK(!board_barge_ready(gate, false, false, true, true));
    CHECK(!board_barge_ready(gate, true, true, false, false));
    CHECK(!board_barge_ready(gate, true, true, true, true));
    CHECK(!board_barge_ready(gate, true, false, true, false));
    gate.requested = true;
    CHECK(!board_barge_ready(gate, true, false, false, false));
    gate.requested = false;
    for (const auto phase : {Gate::Phase::Opening, Gate::Phase::Recording, Gate::Phase::Processing})
    {
        gate.phase = phase;
        CHECK(!board_barge_ready(gate, true, false, true, true));
    }
    gate.phase = Gate::Phase::Idle;
    gate.available = false;
    CHECK(!board_barge_ready(gate, true, false, false, false));
}

HMI_TEST(board_barge_start_keeps_capture_id_and_assistant_mode)
{
    using hmi::app::CaptureIntent;
    using hmi::app::interrupts_playback;
    using hmi::app::parse_board_capture_start;
    const auto barge = parse_board_capture_start("barge_start:12");
    CHECK(barge && barge->id == 12 && barge->intent == CaptureIntent::BargeIn && interrupts_playback(barge->intent));
    const auto assistant_barge = parse_board_capture_start("assistant_barge_start:4294967295");
    CHECK(assistant_barge && assistant_barge->id == std::uint32_t{4294967295} &&
        assistant_barge->intent == CaptureIntent::AssistantBargeIn && interrupts_playback(assistant_barge->intent));
    const auto dictation = parse_board_capture_start("vad_start:2");
    CHECK(dictation && dictation->id == 2 && dictation->intent == CaptureIntent::Dictation &&
        !interrupts_playback(dictation->intent));
    CHECK(!parse_board_capture_start("assistant_barge_start:-1"));
    CHECK(!parse_board_capture_start("barge_start:3:x"));
    CHECK(!parse_board_capture_start("vad_end:12"));
}

HMI_TEST(board_online_assistant_intent_is_distinct_from_local_and_dictation)
{
    using namespace hmi::app;
    const auto online = parse_board_capture_start("online_assistant_start:42");
    CHECK(online && online->id == 42 && uses_assistant(online->intent) && uses_online_assistant(online->intent));
    const auto barge = parse_board_capture_start("online_assistant_barge_start:43");
    CHECK(barge && barge->id == 43 && interrupts_playback(barge->intent) && uses_online_assistant(barge->intent));
    const auto local = parse_board_capture_start("assistant_start:42");
    CHECK(local && uses_assistant(local->intent) && !uses_online_assistant(local->intent));
    CHECK(!uses_assistant(CaptureIntent::Dictation));
}

HMI_TEST(board_assistant_selection_uses_a_nonzero_id_and_bounded_index)
{
    using hmi::app::parse_assistant_selection;
    const auto first = parse_assistant_selection("assistant_choice:4294967295:0");
    CHECK(first && first->id == std::uint32_t{4294967295} && first->index == 0);
    CHECK(!parse_assistant_selection("assistant_choice:0:1"));
    CHECK(!parse_assistant_selection("assistant_choice:1:4"));
    CHECK(!parse_assistant_selection("assistant_choice:1:0:1"));
    CHECK(!parse_assistant_selection("assistant_choice:1:"));
    CHECK(!parse_assistant_selection("assistant_start:1:0"));
    using hmi::app::parse_assistant_control;
    const auto reset = parse_assistant_control("assistant_reset2:1073741823");
    CHECK(reset && reset->ticket == 1073741823 && !reset->choice);
    const auto choice = parse_assistant_control("assistant_choice2:17:4294967295:3");
    CHECK(choice && choice->ticket == 17 && choice->choice && choice->choice->id == UINT32_MAX &&
        choice->choice->index == 3);
    CHECK(!parse_assistant_control("assistant_reset2:0"));
    CHECK(!parse_assistant_control("assistant_reset2:1073741824"));
    CHECK(!parse_assistant_control("assistant_choice2:17:2:4"));
    CHECK(!parse_assistant_control("assistant_choice2:17:2:0:1"));
}

HMI_TEST(board_vad_retry_replays_only_the_active_capture_grant)
{
    using hmi::app::BoardVadStart;
    using hmi::app::board_vad_start;
    using Gate = hmi::app::CaptureGate;
    using Recording = hmi::app::Recording;
    constexpr std::uint32_t current = 27;
    Gate gate;
    gate.available = true;
    Recording recording;

    CHECK(board_vad_start(current, std::nullopt, gate, recording) == BoardVadStart::New);
    CHECK(board_vad_start(current, current, gate, recording) == BoardVadStart::ReplayRejection);
    CHECK(board_vad_start(current + 1, current, gate, recording) == BoardVadStart::New);

    recording.board_vad_id = current;
    gate.phase = Gate::Phase::Opening;
    CHECK(board_vad_start(current, current, gate, recording) == BoardVadStart::Pending);
    gate.phase = Gate::Phase::Recording;
    CHECK(board_vad_start(current, current, gate, recording) == BoardVadStart::ReplayGrant);

    gate.stop_requested = true;
    CHECK(board_vad_start(current, current, gate, recording) == BoardVadStart::ReplayRejection);
    gate.stop_requested = false;
    recording.discard = Recording::Discard::BoardTimeout;
    CHECK(board_vad_start(current, current, gate, recording) == BoardVadStart::ReplayRejection);
    recording.discard = Recording::Discard::None;
    gate.phase = Gate::Phase::Processing;
    CHECK(board_vad_start(current, current, gate, recording) == BoardVadStart::ReplayRejection);
}

HMI_TEST(board_wifi_grant_retry_is_bounded_and_stops_at_first_pcm)
{
    using namespace hmi::app;
    CaptureGate gate;
    gate.available = true;
    gate.phase = CaptureGate::Phase::Recording;
    Recording recording;
    recording.started = true;
    recording.board_vad_id = 27;
    recording.started_at_ms = 1000;
    recording.last_board_grant_ms = 1000;
    CHECK(!wifi_grant_retry_due(gate, recording, 1100));

    recording.board_grant_attempts = 1;
    CHECK(!wifi_grant_retry_due(gate, recording, 1099));
    CHECK(wifi_grant_retry_due(gate, recording, 1100));
    CHECK(!wifi_grant_retry_due(gate, recording, 1600));
    recording.board_grant_attempts = 4;
    CHECK(!wifi_grant_retry_due(gate, recording, 1100));
    recording.board_grant_attempts = 2;

    recording.frames = 320;
    CHECK(!wifi_grant_retry_due(gate, recording, 1100));
    recording.frames = 0;
    gate.stop_requested = true;
    CHECK(!wifi_grant_retry_due(gate, recording, 1100));
    gate.stop_requested = false;
    gate.phase = CaptureGate::Phase::Processing;
    CHECK(!wifi_grant_retry_due(gate, recording, 1100));
}

HMI_TEST(capture_gate_only_opens_when_available_and_closes_on_release)
{
    using Gate = hmi::app::CaptureGate;
    using Event = hmi::app::CaptureEvent;
    Gate gate;
    CHECK(gate.phase == Gate::Phase::Idle);
    CHECK(gate.update(Event::HoldBegin) == Gate::Request::Rejected);
    CHECK(gate.phase == Gate::Phase::Idle);
    CHECK(gate.update(Event::HoldEnd) == Gate::Request::None);
    gate.available = true;
    CHECK(gate.update(Event::HoldBegin) == Gate::Request::Start);
    CHECK(gate.phase == Gate::Phase::Opening);
    CHECK(gate.update(Event::HoldBegin) == Gate::Request::None);
    gate.phase = Gate::Phase::Recording;
    CHECK(gate.update(Event::HoldEnd) == Gate::Request::Stop);
    CHECK(gate.stop_requested);
    gate.finish(true);
    CHECK(gate.phase == Gate::Phase::Processing);
    CHECK(!gate.stop_requested);
}

HMI_TEST(capture_gate_rejects_new_audio_during_inference_and_does_not_replay_a_held_key)
{
    using Gate = hmi::app::CaptureGate;
    using Event = hmi::app::CaptureEvent;
    Gate gate;
    gate.available = true;
    gate.finish(true);
    CHECK(gate.update(Event::Toggle) == Gate::Request::Rejected);
    CHECK(!gate.toggled && !gate.requested);
    CHECK(gate.update(Event::HoldBegin) == Gate::Request::Rejected);
    CHECK(gate.phase == Gate::Phase::Processing);
    gate.finish();
    CHECK(gate.phase == Gate::Phase::Idle);
    CHECK(gate.update(Event::HoldBegin) == Gate::Request::None);
    CHECK(gate.phase == Gate::Phase::Idle);
    CHECK(gate.update(Event::HoldEnd) == Gate::Request::None);
    CHECK(gate.update(Event::HoldBegin) == Gate::Request::Start);
    CHECK(gate.update(Event::HoldEnd) == Gate::Request::Stop);
    CHECK(gate.phase == Gate::Phase::Opening && gate.stop_requested);
    // The controller can discard a press released before the device opened.
    gate.finish();
    CHECK(gate.phase == Gate::Phase::Idle && !gate.stop_requested);
    gate.available = false;
    CHECK(gate.update(Event::Toggle) == Gate::Request::Rejected);
    CHECK(gate.phase == Gate::Phase::Idle && !gate.toggled);
}

HMI_TEST(capture_ring_wraps_without_reallocation_or_overwriting_unread_audio)
{
    hmi::app::AudioRing ring;
    ring.configure(8);
    const auto *allocation = ring.storage.data();
    const float first[]{0, 1, 2, 3, 4, 5};
    const float second[]{6, 7, 8, 9, 10, 11};
    float output[8]{};
    CHECK(ring.push(first, 6));
    CHECK(ring.pop(output, 4) == 4);
    for (std::size_t index = 0; index < 4; ++index) CHECK(output[index] == static_cast<float>(index));
    CHECK(ring.push(second, 6));
    CHECK(ring.queued == 8 && ring.high_water == 8);
    const float extra = 12;
    CHECK(!ring.push(&extra, 1));
    CHECK(ring.queued == 8 && ring.storage.data() == allocation);
    CHECK(ring.pop(output, 8) == 8);
    for (std::size_t index = 0; index < 8; ++index) CHECK(output[index] == static_cast<float>(index + 4));
    CHECK(ring.queued == 0 && ring.high_water == 8);
    ring.clear();
    CHECK(ring.high_water == 0 && ring.storage.data() == allocation);
}

HMI_TEST(capture_ring_only_releases_a_short_tail_after_microphone_closes)
{
    hmi::app::AudioRing ring;
    ring.configure(10);
    const float samples[]{10, 11, 12, 13, 14, 15, 16};
    float chunk[4]{};
    CHECK(ring.push(samples, 7));
    CHECK(ring.next_chunk(4, false) == 4);
    CHECK(ring.pop(chunk, ring.next_chunk(4, false)) == 4);
    CHECK(chunk[0] == 10 && chunk[3] == 13);
    CHECK(ring.next_chunk(4, false) == 0);
    CHECK(ring.next_chunk(4, true) == 3);
    CHECK(ring.pop(chunk, ring.next_chunk(4, true)) == 3);
    CHECK(chunk[0] == 14 && chunk[2] == 16 && ring.queued == 0);
    CHECK(ring.next_chunk(4, true) == 0);
}

HMI_TEST(capture_statistics_use_real_rms_and_count_silent_samples)
{
    hmi::app::Recording recording;
    hmi::app::AudioRing ring;
    ring.configure(2880);
    std::array<float, 1440> samples{};
    for (std::size_t index = 0; index < samples.size(); index += 2) samples[index] = 0.5f;
    CHECK(hmi::app::append_recording_audio(recording, ring, samples.data(), samples.size(), 16000) ==
        hmi::app::AudioFeed::Accepted);
    CHECK(recording.total_samples == 1440 && recording.total_sum_squares == 180.0 && recording.peak == 0.5f);
    samples.fill(0.0f);
    CHECK(hmi::app::append_recording_audio(recording, ring, samples.data(), samples.size(), 16000) ==
        hmi::app::AudioFeed::Accepted);
    CHECK(recording.frames == 2880 && recording.total_samples == 2880 && recording.total_sum_squares == 180.0);
}

HMI_TEST(capture_statistics_ignore_rejected_limit_tail_without_changing_asr_pcm_or_peak)
{
    hmi::app::Recording recording;
    hmi::app::AudioRing ring;
    ring.configure(1444);
    std::array<float, 1440> first{};
    first.fill(0.25f);
    const std::array<float, 6> tail{0.5f, -0.5f, 0.75f, -0.75f, 12.0f, 14.0f};
    CHECK(hmi::app::append_recording_audio(recording, ring, first.data(), first.size(), 1444) == hmi::app::AudioFeed::Accepted);
    CHECK(hmi::app::append_recording_audio(recording, ring, tail.data(), tail.size(), 1444) == hmi::app::AudioFeed::LimitReached);
    CHECK(hmi::app::append_recording_audio(recording, ring, tail.data(), tail.size(), 1444) == hmi::app::AudioFeed::LimitReached);
    CHECK(recording.frames == 1444 && recording.limit_reached && recording.peak == 0.75f);
    CHECK(recording.total_samples == 1444 && recording.total_sum_squares == 91.625);
    std::array<float, 1444> captured{};
    CHECK(ring.pop(captured.data(), captured.size()) == captured.size());
    CHECK(std::equal(first.begin(), first.end(), captured.begin()));
    CHECK(std::equal(tail.begin(), tail.begin() + 4, captured.begin() + 1440));
}

namespace
{
struct WarmupSession
{
    bool begin_ok = true;
    bool push_ok = true;
    bool finish_ok = true;
    bool silence_only = false;
    bool preview_allowed = true;
    unsigned begins = 0;
    unsigned pushes = 0;
    unsigned finishes = 0;
    unsigned resets = 0;
    bool begin(std::string *) { ++begins; return begin_ok; }
    bool push(const float *samples, std::size_t frames, std::vector<hmi::engine::Transcript> &events, std::string *, bool allow_preview)
    {
        ++pushes;
        preview_allowed = allow_preview;
        silence_only = frames == 16000 && std::all_of(samples, samples + frames, [](float value) { return value == 0.0f; });
        events.push_back({"warmup output must stay private", true, -1.0f});
        return push_ok;
    }
    bool finish(hmi::engine::Transcript &out, std::string *)
    {
        ++finishes;
        out.text = "warmup output must not enter the action queue";
        return finish_ok;
    }
    void reset() { ++resets; }
};
}

HMI_TEST(asr_preparation_uses_sdk_silence_without_capture_and_resets_before_ready)
{
    WarmupSession session;
    CHECK(hmi::app::prepare_recognition(session, nullptr));
    CHECK(session.begins == 1 && session.pushes == 1 && session.finishes == 1);
    CHECK(session.silence_only && !session.preview_allowed && session.resets == 1);
    WarmupSession failed_push;
    failed_push.push_ok = false;
    CHECK(!hmi::app::prepare_recognition(failed_push, nullptr));
    CHECK(failed_push.pushes == 1 && failed_push.finishes == 0 && failed_push.resets == 1);
    WarmupSession failed_finish;
    failed_finish.finish_ok = false;
    CHECK(!hmi::app::prepare_recognition(failed_finish, nullptr));
    CHECK(failed_finish.finishes == 1 && failed_finish.resets == 1);
}

HMI_TEST(asr_drafts_replace_the_whole_preview_and_never_dispatch_external_actions)
{
    hmi::app::VoiceSnapshot view;
    hmi::app::apply_preview(view, {"打开计算", false, -1.0f});
    hmi::app::apply_preview(view, {"打开计算器。", false, -1.0f});
    CHECK(view.last_transcript == "打开计算器。" && view.partial_revision == 2 && !view.transcript_final);
    hmi::app::Pending pending;
    pending.transcript = {view.last_transcript, false, -1.0f};
    const auto draft = hmi::app::transcript_job(pending, 2000);
    CHECK(draft.actions.empty());
    CHECK(draft.event.detail == "Draft transcription is display-only");
    hmi::app::apply_preview(view, {"", false, -1.0f});
    CHECK(view.last_transcript.empty() && view.partial_revision == 3);
    hmi::app::apply_preview(view, {"ignored final event", true, -1.0f});
    CHECK(view.last_transcript.empty() && view.partial_revision == 3);
    pending.transcript.final = true;
    const auto final = hmi::app::transcript_job(pending, 2000);
    CHECK(final.actions.size() == 1 && final.actions.front().kind == "text");
}

HMI_TEST(asr_blank_preview_keeps_captions_without_confirming_quiet_audio)
{
    using namespace hmi::app;
    Recording recording;
    recording.frames = 16000;
    recording.peak = kQuietPeakThreshold / 2.0f;
    VoiceSnapshot view;
    const hmi::engine::Transcript partial{"会议时间", false, -1.0f};
    apply_preview(view, partial);
    recording.dictation_preview.publish(partial.text);
    CHECK(recording_audio_decision(recording, view) == AudioGateDecision::RefineQuiet);

    const hmi::engine::Transcript blank{"", false, -1.0f};
    apply_preview(view, blank);
    CHECK(!recording.dictation_preview.publish(blank.text).has_value());
    CHECK(recording.dictation_preview.latest() == partial.text);
    CHECK(recording_audio_decision(recording, view) == AudioGateDecision::Quiet);
}

HMI_TEST(capture_limit_clips_only_the_excess_audio_and_keeps_the_full_segment)
{
    hmi::app::Recording recording;
    hmi::app::AudioRing ring;
    ring.configure(8);
    const auto *allocation = ring.storage.data();
    const float first[]{0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f};
    const float tail[]{0.7f, 0.8f, 12.0f, 14.0f};
    CHECK(hmi::app::append_recording_audio(recording, ring, first, 6, 8) == hmi::app::AudioFeed::Accepted);
    CHECK(hmi::app::append_recording_audio(recording, ring, tail, 4, 8) == hmi::app::AudioFeed::LimitReached);
    CHECK(recording.limit_reached && recording.frames == 8 && recording.peak == 0.8f);
    CHECK(recording.discard == hmi::app::Recording::Discard::None);
    CHECK(ring.queued == 8 && ring.storage.data() == allocation);
    CHECK(hmi::app::append_recording_audio(recording, ring, tail, 4, 8) == hmi::app::AudioFeed::LimitReached);
    CHECK(recording.frames == 8 && ring.queued == 8);
    float captured[8]{};
    CHECK(ring.pop(captured, 8) == 8);
    for (int index = 0; index < 6; ++index) CHECK(captured[index] == first[index]);
    CHECK(captured[6] == tail[0] && captured[7] == tail[1]);
}

HMI_TEST(capture_limit_stops_at_the_exact_boundary_but_overrun_remains_an_error)
{
    hmi::app::Recording recording;
    hmi::app::AudioRing ring;
    ring.configure(4);
    const float samples[]{1, 2, 3, 4};
    CHECK(hmi::app::append_recording_audio(recording, ring, samples, 4, 4) == hmi::app::AudioFeed::LimitReached);
    CHECK(recording.frames == 4 && recording.discard == hmi::app::Recording::Discard::None);
    recording = {};
    ring.configure(3);
    CHECK(hmi::app::append_recording_audio(recording, ring, samples, 4, 8) == hmi::app::AudioFeed::Failed);
    CHECK(recording.discard == hmi::app::Recording::Discard::Overrun && recording.frames == 0 && ring.queued == 0);
}

HMI_TEST(capture_limit_finalizes_retained_audio_without_dispatching_before_release)
{
    struct Session
    {
        unsigned finishes = 0;
        bool finish(hmi::engine::Transcript &out, std::string *)
        {
            ++finishes;
            out = {"完整的三十秒终稿", true, -1.0f};
            return true;
        }
    } session;
    hmi::app::Recording recording;
    recording.started = recording.ended = recording.limit_reached = true;
    recording.frames = 30 * 16000;
    hmi::engine::Transcript final;
    CHECK(hmi::app::finish_recording(session, recording, final, nullptr));
    CHECK(session.finishes == 1 && final.final && final.text == "完整的三十秒终稿");
    hmi::app::CaptureGate gate;
    gate.available = gate.held = gate.requested = true;
    gate.finish(true);
    CHECK(hmi::app::release_pending(recording, gate, false));
    int resolutions = 0;
    const auto resolve = [&] {
        ++resolutions;
        hmi::action::Target target;
        target.pid = 42;
        target.native_window = 100;
        return target;
    };
    CHECK(!hmi::app::bind_recording_release(recording, gate, hmi::app::CaptureGate::Request::None, 31000, resolve));
    CHECK(resolutions == 0 && recording.target.pid == 0);
    const auto release = gate.update(hmi::app::CaptureEvent::HoldEnd);
    CHECK(release == hmi::app::CaptureGate::Request::None);
    CHECK(hmi::app::bind_recording_release(recording, gate, release, 36000, resolve));
    CHECK(!hmi::app::release_pending(recording, gate, false));
    CHECK(recording.released_at == 36000 && recording.target.pid == 42);
    CHECK(recording.target.native_window == 100);
    CHECK(recording.window == reinterpret_cast<HWND>(recording.target.native_window));
    CHECK(!hmi::app::bind_recording_release(recording, gate, release, 37000, resolve));
    CHECK(resolutions == 1 && recording.released_at == 36000 && session.finishes == 1);
    recording.discard = hmi::app::Recording::Discard::Overrun;
    CHECK(!hmi::app::finish_recording(session, recording, final, nullptr));
    CHECK(session.finishes == 1);
}

HMI_TEST(board_capture_limit_binds_focus_and_allows_next_recording_without_ptt_up)
{
    hmi::app::Recording recording;
    recording.started = recording.limit_reached = true;
    hmi::app::CaptureGate gate;
    gate.available = true;
    CHECK(gate.update(hmi::app::CaptureEvent::HoldBegin) == hmi::app::CaptureGate::Request::Start);
    gate.phase = hmi::app::CaptureGate::Phase::Recording;
    CHECK(gate.update(hmi::app::CaptureEvent::Toggle) == hmi::app::CaptureGate::Request::None);
    gate.stop_requested = true;
    int resolutions = 0;
    const auto resolve = [&] {
        ++resolutions;
        hmi::action::Target target;
        target.pid = 42;
        target.native_window = 100;
        return target;
    };
    hmi::app::release_board_capture_at_limit(recording, gate, 31000, resolve);
    CHECK(gate.stop_requested && !gate.held && !gate.toggled && !gate.requested);
    CHECK(recording.released_at == 31000 && recording.target.pid == 42);
    CHECK(recording.window == reinterpret_cast<HWND>(recording.target.native_window));
    gate.finish(true);
    CHECK(!hmi::app::release_pending(recording, gate, false));
    const auto late_release = gate.update(hmi::app::CaptureEvent::HoldEnd);
    CHECK(!hmi::app::bind_recording_release(recording, gate, late_release, 32000, resolve));
    CHECK(resolutions == 1 && recording.released_at == 31000);
    gate.finish();
    CHECK(gate.update(hmi::app::CaptureEvent::HoldBegin) == hmi::app::CaptureGate::Request::Start);
}

HMI_TEST(capture_limit_toggle_release_and_shutdown_or_discard_end_the_wait)
{
    hmi::app::Recording recording;
    recording.started = recording.limit_reached = true;
    hmi::app::CaptureGate gate;
    gate.available = gate.toggled = gate.requested = true;
    gate.finish(true);
    CHECK(hmi::app::release_pending(recording, gate, false));
    CHECK(!hmi::app::release_pending(recording, gate, true));
    gate.available = false;
    CHECK(!hmi::app::release_pending(recording, gate, false));
    gate.available = true;
    recording.discard = hmi::app::Recording::Discard::BoardLink;
    CHECK(!hmi::app::release_pending(recording, gate, false));
    recording.discard = hmi::app::Recording::Discard::None;
    const auto release = gate.update(hmi::app::CaptureEvent::Toggle);
    CHECK(hmi::app::bind_recording_release(recording, gate, release, 35000, [] { return hmi::action::Target{}; }));
    CHECK(!hmi::app::release_pending(recording, gate, false));
}

HMI_TEST(tts_switch_removes_only_pending_speech_and_is_closed_by_default)
{
    std::deque<hmi::app::ActionJob> jobs;
    jobs.emplace_back().actions.push_back({"speak", {{"text", "待播放内容"}}});
    hmi::app::ActionJob mixed;
    mixed.actions.push_back({"speak", {{"text", "这一项应取消"}}});
    mixed.actions.push_back({"key", {{"chord", "Return"}}});
    jobs.push_back(std::move(mixed));
    hmi::app::remove_pending_speech(jobs);
    CHECK(jobs.size() == 1 && jobs.front().actions.size() == 1);
    CHECK(jobs.front().actions.front().kind == "key");
    hmi::app::DictationDecisionRuntime runtime;
    CHECK(!runtime.snapshot().tts_enabled && !runtime.snapshot().tts_busy);
}

HMI_TEST(removing_pending_speech_collects_only_removed_jobs_with_request_identity)
{
    std::deque<hmi::app::ActionJob> jobs;
    auto &first = jobs.emplace_back();
    first.event.request_id = 701;
    first.event.transcript = "第一条待播放";
    first.actions.push_back({"speak", {{"text", first.event.transcript}}});
    hmi::app::ActionJob mixed;
    mixed.event.request_id = 702;
    mixed.event.transcript = "保留混合任务的文字";
    mixed.actions.push_back({"speak", {{"text", "取消混合任务的朗读"}}});
    mixed.actions.push_back({"text", {{"text", "保留混合任务的文字"}}});
    jobs.push_back(std::move(mixed));
    auto &second = jobs.emplace_back();
    second.event.request_id = 703;
    second.event.transcript = "第二条待播放";
    second.actions.push_back({"speak", {{"text", second.event.transcript}}});
    std::vector<hmi::app::VoiceEvent> removed;
    hmi::app::remove_pending_speech(jobs, &removed);
    CHECK(removed.size() == 2 && jobs.size() == 1);
    if (removed.size() != 2 || jobs.size() != 1) return;
    CHECK(removed[0].request_id == 701 && removed[0].transcript == "第一条待播放");
    CHECK(removed[1].request_id == 703 && removed[1].transcript == "第二条待播放");
    CHECK(jobs.front().event.request_id == 702);
    CHECK(jobs.front().event.transcript == "保留混合任务的文字");
    CHECK(jobs.front().actions.size() == 1 && jobs.front().actions.front().kind == "text");
    CHECK(jobs.front().actions.front().params.at("text") == "保留混合任务的文字");
    hmi::app::remove_pending_speech(jobs, &removed);
    CHECK(removed.size() == 2 && jobs.size() == 1);
}

HMI_TEST(final_dictation_queues_exact_text_input_then_independent_tts)
{
    hmi::app::Pending pending;
    pending.transcript = {"你好，当前转写需要接入语音合成。", true, -1.0f};
    pending.released_at = 1000;
    pending.target.pid = 42;
    pending.asr_ms = 347.25;
    pending.request_id = 701;
    const auto job = hmi::app::transcript_job(pending, 2000);
    CHECK(job.fallback_dictation);
    std::deque<hmi::app::ActionJob> jobs;
    CHECK(hmi::app::enqueue_transcript_actions(jobs, job, true, 7));
    CHECK(jobs.size() == 2);
    if (jobs.size() != 2) return;
    CHECK(jobs.front().actions.size() == 1 && jobs.front().actions.front().kind == "text");
    CHECK(!jobs.front().automatic_readback && jobs.front().speech_generation == 7);
    CHECK(jobs.back().automatic_readback && jobs.back().speech_generation == 7);
    CHECK(jobs.back().event.rule == "转写朗读");
    CHECK(jobs.back().event.at_ms == 1000);
    CHECK(jobs.front().event.request_id == 701 && jobs.back().event.request_id == 701);
    CHECK(jobs.front().queued_at_ms == 2000 && jobs.back().queued_at_ms == 2000);
    CHECK(jobs.front().event.asr_ms == pending.asr_ms && jobs.back().event.asr_ms == pending.asr_ms);
    CHECK(jobs.front().event.confidence == pending.transcript.confidence &&
        jobs.back().event.confidence == pending.transcript.confidence);
    CHECK(jobs.front().event.tts_ms < 0.0 && jobs.back().event.tts_ms < 0.0);
    std::vector<std::string> operations;
    hmi::action::Context context;
    context.insert_text = [&](std::string_view text) {
        operations.push_back("text");
        CHECK(text == pending.transcript.text);
        return true;
    };
    context.speak = [&](std::string_view text) {
        operations.push_back("speak");
        CHECK(text == pending.transcript.text);
        return true;
    };
    for (const auto &queued : jobs)
        for (const auto &action : queued.actions)
            CHECK(hmi::action::execute(action, context).ok);
    CHECK(operations == std::vector<std::string>({"text", "speak"}));
    hmi::app::remove_pending_speech(jobs);
    CHECK(jobs.size() == 1 && jobs.front().actions.front().kind == "text");
}

HMI_TEST(live_draft_finalization_does_not_queue_duplicate_text_and_preserves_readback)
{
    hmi::app::Pending pending;
    pending.transcript = {"终稿会修正草稿。", true, -1.0f};
    pending.request_id = 902;
    const auto final = hmi::app::transcript_job(pending, 1000);
    std::deque<hmi::app::ActionJob> jobs;
    CHECK(!hmi::app::enqueue_transcript_actions(jobs, final, false, 2, true));
    CHECK(jobs.empty());
    CHECK(hmi::app::enqueue_transcript_actions(jobs, final, true, 3, true));
    CHECK(jobs.size() == 1);
    if (jobs.size() != 1) return;
    CHECK(jobs.front().automatic_readback && jobs.front().event.request_id == 902);
    CHECK(jobs.front().actions.size() == 1 && jobs.front().actions.front().kind == "speak");
}

HMI_TEST(automatic_readback_requires_enabled_final_dictation)
{
    hmi::app::Pending pending;
    pending.transcript = {"普通语句最终稿。", true, -1.0f};
    std::deque<hmi::app::ActionJob> jobs;
    CHECK(!hmi::app::enqueue_transcript_actions(jobs,
        hmi::app::transcript_job(pending, 1000), false, 1));
    CHECK(jobs.size() == 1 && jobs.front().actions.front().kind == "text");
    jobs.clear();
    for (const auto &text : {"", "　\t", "普通草稿"})
    {
        pending.transcript = {text, false, -1.0f};
        CHECK(!hmi::app::enqueue_transcript_actions(jobs,
            hmi::app::transcript_job(pending, 1000), true, 2));
        CHECK(jobs.empty());
    }
    pending.transcript = {"嗯，呃。", true, -1.0f};
    CHECK(!hmi::app::enqueue_transcript_actions(jobs,
        hmi::app::transcript_job(pending, 1000), true, 3));
    CHECK(jobs.empty());
}

HMI_TEST(automatic_readback_keeps_text_when_only_one_queue_slot_remains)
{
    hmi::app::Pending pending;
    pending.transcript = {"优先保留文字输入。", true, -1.0f};
    std::deque<hmi::app::ActionJob> jobs(15);
    CHECK(!hmi::app::enqueue_transcript_actions(jobs,
        hmi::app::transcript_job(pending, 1000), true, 5));
    CHECK(jobs.size() == 16 && jobs.back().actions.front().kind == "text");
}

HMI_TEST(automatic_readback_never_replays_a_stale_final_or_speaks_during_capture)
{
    hmi::app::Pending pending;
    pending.transcript = {"已完成的录音。", true, -1.0f};
    pending.speech_generation = 7;
    hmi::app::CaptureGate gate;
    CHECK(hmi::app::transcript_readback_allowed(pending, gate, true, 7));
    CHECK(!hmi::app::transcript_readback_allowed(pending, gate, false, 7));
    // A newer recording or an off/on cycle cannot revive an older final.
    CHECK(!hmi::app::transcript_readback_allowed(pending, gate, true, 8));
    for (const auto phase : {hmi::app::CaptureGate::Phase::Opening,
                            hmi::app::CaptureGate::Phase::Recording,
                            hmi::app::CaptureGate::Phase::Processing})
    {
        gate.phase = phase;
        CHECK(!hmi::app::transcript_readback_allowed(pending, gate, true, 7));
    }
    gate.phase = hmi::app::CaptureGate::Phase::Idle;
    gate.requested = true;
    CHECK(!hmi::app::transcript_readback_allowed(pending, gate, true, 7));
    gate.requested = false;
    pending.transcript.final = false;
    CHECK(!hmi::app::transcript_readback_allowed(pending, gate, true, 7));
}

HMI_TEST(recording_terminal_outcomes_keep_identity_and_distinguish_skip_failure_and_cancel)
{
    hmi::app::Recording recording;
    recording.request_id = 901;
    const auto skipped = hmi::app::recording_terminal_event(recording, "early_release", "released", false, true);
    CHECK(skipped.request_id == 901 && skipped.ok && skipped.skipped && !skipped.cancelled);
    CHECK(skipped.stop_reason == "early_release" && skipped.at_ms == 0 && skipped.latency_ms < 0.0);
    const auto failed = hmi::app::recording_terminal_event(recording, "mic_open_failed", "not opened");
    CHECK(failed.request_id == 901 && !failed.ok && !failed.skipped && !failed.cancelled);
    CHECK(failed.stop_reason == "mic_open_failed" && failed.asr_ms < 0.0 && failed.tts_ms < 0.0);
    recording.released_at = hmi::app::milliseconds() - 5;
    const auto cancelled = hmi::app::recording_terminal_event(recording, "runtime_stopped", "stopped", true);
    CHECK(cancelled.request_id == 901 && cancelled.ok && cancelled.cancelled && !cancelled.skipped);
    CHECK(cancelled.stop_reason == "runtime_stopped" && cancelled.at_ms == recording.released_at && cancelled.latency_ms >= 5.0);
}

HMI_TEST(recording_discard_outcomes_preserve_the_actual_failure_reason)
{
    using Discard = hmi::app::Recording::Discard;
    CHECK(hmi::app::recording_discard_reason(Discard::Overrun) == "audio_overrun");
    CHECK(hmi::app::recording_discard_reason(Discard::BoardLink) == "board_disconnected");
    CHECK(hmi::app::recording_discard_reason(Discard::Inference) == "asr_failed");
}
