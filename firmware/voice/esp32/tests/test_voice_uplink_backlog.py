"""Exercise the production mic backlog functions with a bounded fake TX ring."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_link_ota import function_source


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "components/voice/local_voice/local_voice.c"


class VoiceUplinkBacklogTest(unittest.TestCase):
    def test_retention_sequence_gaps_and_bounded_drain(self) -> None:
        configured = os.environ.get("CC", "cc")
        compiler = [configured] if Path(configured).is_file() else shlex.split(configured)
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("C compiler unavailable")

        source = SOURCE.read_text(encoding="utf-8")
        types = source[source.index("typedef struct {\n    uint32_t sample_started_ms;"):
                       source.index("static void log_capture_source(")]
        for declaration in ("enum mic_queue_policy {", "enum capture_mode {", "enum auto_capture_stop {"):
            start = source.index(declaration)
            types += source[start:source.index(";", start) + 1]
        profile = source[source.index("enum frame_pcm_path {"):
                         source.index("} frame_capture_profile_t;") + len("} frame_capture_profile_t;")]
        endpoint_config = "\n".join(line for line in source.splitlines() if line.split()[:2] in (
            ["#define", "VAD_FAST_SILENCE_FRAMES"],
            ["#define", "VAD_FAST_SPEECH_FRAMES"],
            ["#define", "VAD_FAST_CAPTURE_FRAMES"],
            ["#define", "VAD_SILENCE_FRAMES"],
            ["#define", "VAD_HOLD_SPEECH_FRAMES"],
            ["#define", "VAD_HOLD_SILENCE_FRAMES"],
            ["#define", "VAD_SILENCE_KEEP_FRAMES"],
            ["#define", "VAD_BUFFER_FRAMES"],
            ["#define", "WIENER_ONSET_GUARD_FRAMES"],
        )).replace("VAD_BUFFER_FRAMES", "BOARD_VAD_BUFFER_FRAMES")
        functions = "\n".join(function_source(source, signature) for signature in (
            "static void begin_mic_capture_progress(", "static unsigned auto_capture_silence_limit(",
            "static void clear_auto_audio(", "static void guard_wiener_onset(", "static unsigned buffer_auto_audio(",
            "static void buffer_recording_audio(",
            "static void prepare_mic_audio(", "static void count_offered_mic_audio(",
            "static bool queue_mic_audio(", "static bool queue_buffered_audio(",
            "static void send_auto_audio(", "static enum capture_mode mic_capture_mode_after_read(",
            "static void submit_recording_audio(",
            "static bool drain_auto_audio(", "static bool wiener_queue_pressured(",
            "static void finish_quiet_auto_capture(", "static void submit_auto_capture_audio(",
        ))
        wake_transition = function_source(source, "static bool wake_keeps_preroll(")
        program = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { BOARD_AUDIO_CAPTURE_BYTES = 6, FRAME_MS = 20,
       VAD_END_DRAIN_MS = 1000, WIFI_CATCHUP_COOLDOWN_MS = 250, WIFI_CATCHUP_GUARD_US = 1000 };
static unsigned fixture_buffer_frames = 4;
#define VAD_BUFFER_FRAMES fixture_buffer_frames
''' + endpoint_config + r'''
enum capture_transport { CAPTURE_TRANSPORT_BLE, CAPTURE_TRANSPORT_QUIC };
enum { MIC_AUDIO, pdTRUE = 1 };
typedef int vad_handle_t;
typedef unsigned UBaseType_t;
#ifdef VOICE_VOICE_FRAME_PROFILE
typedef struct { uint64_t read_end_us; } board_audio_read_timing_t;
''' + profile + r'''
typedef unsigned frame_profile_record_t;
#endif
typedef struct {
    uint32_t gain_epoch;
    uint32_t speaker_active_ms;
    bool context_valid;
    bool learn_noise;
} mic_wiener_frame_t;
typedef struct {
    unsigned epoch, capture_id, listening_epoch, type;
    uint32_t queued_us, sample_started_ms, pcm_epoch;
    uint16_t audio_sequence, grant_age_ms;
    mic_wiener_frame_t wiener;
    uint8_t pcm24[BOARD_AUDIO_CAPTURE_BYTES];
#ifdef VOICE_VOICE_FRAME_PROFILE
    frame_capture_profile_t profile;
#endif
} mic_frame_t;

static unsigned s_up_ring, admitted, reserved, published, live_epoch = 1, ring_pending;
static bool ring_writable, wifi_up, quic_pressured, reset_during_acquire;
static mic_frame_t *pending_item;
static mic_frame_t queued_frames[256];
static uint32_t now_ms = 100;
static uint32_t clock_reads;
static atomic_uint s_vad_grant_ms = 90, s_mic_dropped, s_mic_frames;
static atomic_uint s_wifi_audio_pressure_ms, s_uplink_send_us = 10000, s_wifi_catchup_frames;
static atomic_bool s_uplink_in_flight;
static atomic_bool s_talking;
static atomic_int s_capture_mode;
static atomic_int s_capture_transport = CAPTURE_TRANSPORT_QUIC;

static bool mic_capture_current(const mic_frame_t *frame) {
    return frame->capture_id == 1 && frame->epoch == live_epoch;
}
static bool is_wifi_transport(enum capture_transport transport) { return transport != CAPTURE_TRANSPORT_BLE; }
static bool wifi_voice_link_up(void) { return wifi_up; }
static bool voice_quic_audio_pressured(void) { return quic_pressured; }
static uint32_t voice_now_ms(void) { return now_ms; }
static uint64_t esp_timer_get_time(void) { return (uint64_t)now_ms * 1000 + clock_reads++; }
#ifdef VOICE_VOICE_FRAME_PROFILE
static frame_profile_record_t frame_profile_record(const mic_frame_t *frame, const char *result) {
    assert(frame && result);
    return 0;
}
static void frame_profile_enqueue(const frame_profile_record_t *record) { assert(record); }
#endif

static int xRingbufferSendAcquire(unsigned ring, void **item, size_t size, unsigned wait) {
    assert(ring == s_up_ring && size == sizeof(mic_frame_t) && wait == 0 && !pending_item);
    *item = NULL;
    if (!ring_writable) return 0;
    assert(admitted < sizeof(queued_frames) / sizeof(*queued_frames));
    pending_item = &queued_frames[admitted];
    *item = pending_item;
    ++reserved;
    if (reset_during_acquire) ++live_epoch;
    return pdTRUE;
}

static int xRingbufferSendComplete(unsigned ring, void *item) {
    assert(ring == s_up_ring && pending_item && item == pending_item);
    assert(pending_item->queued_us == (uint32_t)((uint64_t)now_ms * 1000 + clock_reads - 1));
    pending_item = NULL;
    ++admitted;
    ++published;
    ++ring_pending;
    return pdTRUE;
}

static void vRingbufferGetInfo(unsigned ring, void *one, void *two, void *three, void *four, unsigned *pending) {
    assert(ring == s_up_ring && !one && !two && !three && !four);
    *pending = ring_pending;
}
''' + types + r'''

static bool finish_lock_available = true;
static unsigned finish_attempts;

static bool finish_auto_capture(const mic_frame_t *frame, enum auto_capture_stop stop) {
    assert(mic_capture_current(frame) && stop == AUTO_STOP_SILENCE);
    ++finish_attempts;
    return finish_lock_available;
}

''' + functions + r'''

typedef enum {
    LOCAL_VOICE_LISTENING_OFF,
    LOCAL_VOICE_LISTENING_DICTATION,
    LOCAL_VOICE_LISTENING_KEYWORD,
    LOCAL_VOICE_LISTENING_ASSISTANT,
} local_voice_listening_mode_t;
#define CONFIG_VOICE_WAKEWORD_START_TIMEOUT_MS 2500
''' + wake_transition + r'''

static void test_wake_foreground_transition(void) {
    const local_voice_listening_mode_t dictation = LOCAL_VOICE_LISTENING_DICTATION;
    const local_voice_listening_mode_t assistant = LOCAL_VOICE_LISTENING_ASSISTANT;
    const local_voice_listening_mode_t keyword = LOCAL_VOICE_LISTENING_KEYWORD;
    assert(wake_keeps_preroll(dictation, dictation, 1, 100, 120));
    assert(wake_keeps_preroll(assistant, assistant, 1, UINT32_MAX - 9, 10));
    assert(!wake_keeps_preroll(dictation, dictation, 0, 100, 120));
    assert(!wake_keeps_preroll(dictation, dictation, 2, 100, 120));
    assert(!wake_keeps_preroll(dictation, dictation, 1, 0, 120));
    assert(!wake_keeps_preroll(dictation, dictation, 1, 100, 2600));
    assert(!wake_keeps_preroll(dictation, assistant, 1, 100, 120));
    assert(!wake_keeps_preroll(keyword, keyword, 1, 100, 120));
}

static void append(auto_capture_t *capture, mic_capture_progress_t *progress, mic_frame_t *frame, unsigned value) {
    frame->pcm24[0] = (uint8_t)value;
    frame->sample_started_ms = value;
    buffer_recording_audio(capture, frame, progress);
}

static void test_live_admission_order(vad_buffered_frame_t *frames) {
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {.transport = CAPTURE_TRANSPORT_QUIC, .drain_started_ms = 100};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch, .listening_epoch = 3,
                         .sample_started_ms = 91, .pcm_epoch = 7, .pcm24 = {10}};
    const unsigned first = admitted;
    const unsigned first_reserved = reserved;
#ifdef VOICE_VOICE_FRAME_PROFILE
    frame.profile.sample = 8;
#endif
    frames[0].pcm24[0] = 0xff;
    ring_writable = true;
    submit_recording_audio(&capture, &frame, &progress, CAPTURE_AUTO);
    assert(capture.count == 0 && frames[0].pcm24[0] == 0xff);
    assert(admitted == first + 1 && progress.offered_frames == 1);
    assert(reserved == first_reserved + 1 && reserved == published && !pending_item);
    assert(progress.auto_direct_frames == 1);
    assert(queued_frames[first].audio_sequence == 0 && queued_frames[first].grant_age_ms == 0);
    assert(queued_frames[first].pcm24[0] == 10 && queued_frames[first].pcm_epoch == 7);
#ifdef VOICE_VOICE_FRAME_PROFILE
    assert(queued_frames[first].profile.pcm_path == FRAME_PCM_DIRECT);
    assert(queued_frames[first].profile.pcm_vad_copy_us == 0);
    assert(queued_frames[first].profile.pcm_ring_copy_us == 1);
#endif

    ring_writable = false;
    frame.pcm24[0] = 11;
    frame.pcm24[BOARD_AUDIO_CAPTURE_BYTES - 1] = 0xa1;
    frame.sample_started_ms = 111;
    frame.wiener = (mic_wiener_frame_t){.gain_epoch = 8, .speaker_active_ms = 81,
                                        .context_valid = true, .learn_noise = true};
    submit_recording_audio(&capture, &frame, &progress, CAPTURE_AUTO);
    assert(capture.count == 1 && progress.offered_frames == 1 && progress.ring_full_retained == 1);
    const uint32_t reads_before_failed_reserve = clock_reads;
    send_auto_audio(&capture, &frame, &progress);
    send_auto_audio(&capture, &frame, &progress);
    assert(capture.count == 1 && progress.offered_frames == 1 && progress.ring_full_retained == 3);
    assert(reserved == first_reserved + 1 && clock_reads == reads_before_failed_reserve);

    ring_writable = true;
    atomic_store(&s_uplink_in_flight, true);
    frame.pcm24[0] = 12;
    frame.pcm24[BOARD_AUDIO_CAPTURE_BYTES - 1] = 0xb2;
    frame.sample_started_ms = 131;
    frame.wiener = (mic_wiener_frame_t){.gain_epoch = 9, .speaker_active_ms = 101, .context_valid = true};
    submit_recording_audio(&capture, &frame, &progress, CAPTURE_AUTO);
    assert(capture.count == 1 && queued_frames[first + 1].pcm24[0] == 11);
    assert(frame.pcm24[0] == 12 && frame.sample_started_ms == 131);
    assert(queued_frames[first + 1].pcm24[BOARD_AUDIO_CAPTURE_BYTES - 1] == 0xa1);
    assert(queued_frames[first + 1].listening_epoch == 3 && queued_frames[first + 1].pcm_epoch == 7);
    assert(queued_frames[first + 1].audio_sequence == 1 && queued_frames[first + 1].sample_started_ms == 111);
    assert(queued_frames[first + 1].wiener.gain_epoch == 8 && queued_frames[first + 1].wiener.speaker_active_ms == 81);
    assert(queued_frames[first + 1].wiener.context_valid && queued_frames[first + 1].wiener.learn_noise);
#ifdef VOICE_VOICE_FRAME_PROFILE
    assert(queued_frames[first + 1].profile.pcm_path == FRAME_PCM_BUFFERED);
    assert(queued_frames[first + 1].profile.pcm_vad_copy_us == 1);
    assert(queued_frames[first + 1].profile.pcm_ring_copy_us == 1);
#endif
    assert(drain_auto_audio(&capture, &frame, &progress, 110));
    assert(capture.count == 0 && progress.offered_frames == 3 && progress.ring_dropped == 0);
    assert(queued_frames[first + 2].audio_sequence == 2 && queued_frames[first + 2].pcm24[0] == 12);
    assert(queued_frames[first + 2].wiener.gain_epoch == 9 && !queued_frames[first + 2].wiener.learn_noise);
    assert(reserved == first_reserved + 3 && reserved == published && !pending_item);

    frame.pcm24[0] = 13;
    submit_recording_audio(&capture, &frame, &progress, CAPTURE_AUTO_WAITING);
    assert(capture.count == 1 && progress.offered_frames == 3 && admitted == first + 3);
    assert(progress.auto_direct_frames == 1);

    clear_auto_audio(&capture);
    frame.capture_id = 2;
    submit_recording_audio(&capture, &frame, &progress, CAPTURE_AUTO);
    assert(capture.count == 0 && progress.offered_frames == 3 && admitted == first + 3);
}

static void test_reset_after_reserve(vad_buffered_frame_t *frames) {
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {.transport = CAPTURE_TRANSPORT_BLE};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch, .pcm24 = {19}};
    const unsigned first = admitted;
    ring_writable = true;
    reset_during_acquire = true;
    buffer_recording_audio(&capture, &frame, &progress);
    assert(queue_buffered_audio(&capture, &frame, &progress));
    assert(admitted == first + 1 && reserved == published && !pending_item);
    assert(!mic_capture_current(&queued_frames[first]) && queued_frames[first].pcm24[0] == 19);

    assert(!queue_mic_audio(&frame, &progress, MIC_DROP_IF_FULL));
    assert(admitted == first + 1 && progress.offered_frames == 1);
    frame.epoch = live_epoch;
    frame.pcm24[0] = 20;
    assert(queue_mic_audio(&frame, &progress, MIC_DROP_IF_FULL));
    assert(admitted == first + 2 && reserved == published && !pending_item);
    assert(!mic_capture_current(&queued_frames[first + 1]) && queued_frames[first + 1].pcm24[0] == 20);

    reset_during_acquire = false;
    frame.epoch = live_epoch;
    frame.pcm24[0] = 21;
    assert(queue_mic_audio(&frame, &progress, MIC_DROP_IF_FULL));
    assert(admitted == first + 3 && reserved == published && !pending_item);
    assert(mic_capture_current(&queued_frames[first + 2]) && queued_frames[first + 2].pcm24[0] == 21);
}

static void test_quic_catchup_pacing(vad_buffered_frame_t *frames) {
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {.transport = CAPTURE_TRANSPORT_QUIC};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch};
    const unsigned first = admitted;
    const unsigned prior_catchup = atomic_load(&s_wifi_catchup_frames);
    ring_writable = true;
    now_ms = UINT32_MAX / 1000 - 7;
    atomic_store(&s_uplink_in_flight, false);
    atomic_store(&s_uplink_send_us, 16000);
    for (unsigned pcm = 1; pcm <= VAD_BUFFER_FRAMES; ++pcm) append(&capture, &progress, &frame, pcm);

    ring_pending = 0;
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 2 && ring_pending == 2);
    now_ms += FRAME_MS; // The microsecond counter wraps during this interval.
    ring_pending = 0;
    append(&capture, &progress, &frame, 5);
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 3 && progress.wifi_catchup_credit_us == 3000);

    // A second call in the same period can drain the next frame but cannot earn credit.
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 4 && progress.wifi_catchup_credit_us == 0);

    atomic_store(&s_uplink_send_us, 9000);
    now_ms += FRAME_MS;
    ring_pending = 0;
    append(&capture, &progress, &frame, 6);
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 5 && progress.wifi_catchup_credit_us == 3000);

    now_ms += FRAME_MS;
    ring_pending = 1;
    append(&capture, &progress, &frame, 7);
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 6 && progress.wifi_catchup_worker_busy == 1);
    assert(progress.wifi_catchup_credit_us == 0);

    now_ms += FRAME_MS;
    ring_pending = 0;
    atomic_store(&s_wifi_audio_pressure_ms, now_ms - 1);
    append(&capture, &progress, &frame, 8);
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 7 && progress.wifi_catchup_credit_us == 0);

    // A pause longer than a frame does not credit unobserved intervals.
    now_ms += WIFI_CATCHUP_COOLDOWN_MS;
    append(&capture, &progress, &frame, 9);
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 8 && progress.wifi_catchup_credit_us == 0);

    now_ms += FRAME_MS;
    atomic_store(&s_uplink_send_us, 19000);
    append(&capture, &progress, &frame, 10);
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 9 && progress.wifi_catchup_budget == 1);

    now_ms += FRAME_MS;
    atomic_store(&s_uplink_send_us, 9000);
    quic_pressured = true;
    append(&capture, &progress, &frame, 11);
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == first + 10 && progress.wifi_catchup_pressure == 2);
    assert(atomic_load(&s_wifi_catchup_frames) == prior_catchup + 1);
    for (unsigned offset = 0; offset < 10; ++offset) {
        assert(queued_frames[first + offset].audio_sequence == offset);
        assert(queued_frames[first + offset].pcm24[0] == offset + 1);
    }
    quic_pressured = false;
}

static unsigned fixture_work(const unsigned *work, unsigned count, unsigned period) {
    return work[period < count ? period : count - 1];
}

static unsigned legacy_catchup_periods(const unsigned *work, unsigned count) {
    // The previous policy discarded the fractional headroom after each extra frame.
    const unsigned frame_us = FRAME_MS * 1000;
    unsigned extras = 0, last = 0;
    for (unsigned period = 0; period < 32; ++period) {
        const unsigned work_us = fixture_work(work, count, period);
        const unsigned cost_us = work_us + WIFI_CATCHUP_GUARD_US;
        if (work_us == 0 || cost_us >= frame_us) continue;
        const unsigned spare_us = frame_us - cost_us;
        if (extras != 0 && period - last < (cost_us + spare_us - 1) / spare_us) continue;
        last = period;
        if (++extras == VAD_BUFFER_FRAMES - 1) return period;
    }
    assert(false);
    return 0;
}

static unsigned catchup_periods(vad_buffered_frame_t *frames, const unsigned *work, unsigned count,
                                uint32_t busy_periods, bool discard_credit_on_busy) {
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {.transport = CAPTURE_TRANSPORT_QUIC};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch};
    const unsigned first = admitted;
    unsigned next = 1;
    now_ms = 1000;
    atomic_store(&s_wifi_audio_pressure_ms, 0);
    for (; next < VAD_BUFFER_FRAMES; ++next) append(&capture, &progress, &frame, next);
    for (unsigned period = 0; period < 32; ++period) {
        const unsigned work_us = fixture_work(work, count, period);
        atomic_store(&s_uplink_send_us, work_us);
        const bool in_flight = (busy_periods & (UINT32_C(1) << period)) != 0;
        ring_pending = 0;
        atomic_store(&s_uplink_in_flight, in_flight);
        const unsigned before = admitted;
        const unsigned busy_before = progress.wifi_catchup_worker_busy;
        append(&capture, &progress, &frame, next++);
        send_auto_audio(&capture, &frame, &progress);
        if (discard_credit_on_busy && progress.wifi_catchup_worker_busy != busy_before) {
            // dc961205 discards all prior credit when the worker vetoes an extra.
            progress.wifi_catchup_credit_us = 0;
            progress.wifi_catchup_held_credit = false;
        }
        assert(admitted > before && admitted <= before + 2);
        assert(ring_pending == admitted - before);
        if (in_flight) assert(ring_pending == 1);
        if (work_us == 0 || work_us + WIFI_CATCHUP_GUARD_US >= FRAME_MS * 1000) {
            assert(admitted == before + 1 && progress.wifi_catchup_credit_us == 0);
        }
        if (capture.count == 0) {
            atomic_store(&s_uplink_in_flight, false);
            assert(progress.wifi_catchup_credit_us == 0 && progress.wifi_catchup_cost_us == 0);
            for (unsigned offset = 0; offset < admitted - first; ++offset) {
                assert(queued_frames[first + offset].audio_sequence == offset);
                assert(queued_frames[first + offset].pcm24[0] == offset + 1);
            }
            return period;
        }
        now_ms += FRAME_MS;
    }
    assert(false);
    return 0;
}

static void test_quic_catchup_headroom(vad_buffered_frame_t *frames) {
    const unsigned fixed[] = {10000};
    assert(legacy_catchup_periods(fixed, 1) == 4);
    assert(catchup_periods(frames, fixed, 1, 0, false) == 3);

    const unsigned startup[] = {0, 10000};
    assert(legacy_catchup_periods(startup, 2) == 5);
    assert(catchup_periods(frames, startup, 2, 0, false) == 4);

    const unsigned burst[] = {11000, 11000, 26000, 11000, 11000};
    assert(legacy_catchup_periods(burst, 5) == 5);
    assert(catchup_periods(frames, burst, 5, 0, false) == 6);

    assert(catchup_periods(frames, fixed, 1, 1u << 2, true) == 5);
    assert(catchup_periods(frames, fixed, 1, 1u << 2, false) == 4);
    assert(catchup_periods(frames, fixed, 1, (1u << 2) | (1u << 3), false) == 6);
}

static void test_quic_grant_during_read(vad_buffered_frame_t *frames) {
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {.transport = CAPTURE_TRANSPORT_QUIC, .drain_started_ms = 2020};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch};
    const unsigned first = admitted;
    now_ms = 2000;
    atomic_store(&s_capture_mode, CAPTURE_AUTO_WAITING);
    atomic_store(&s_talking, true);
    append(&capture, &progress, &frame, 61);
    assert(mic_capture_mode_after_read(&frame, &progress, CAPTURE_AUTO_WAITING) == CAPTURE_AUTO_WAITING);
    assert(admitted == first && !progress.wifi_grant_read_overlap);

    atomic_store(&s_capture_mode, CAPTURE_AUTO);
    frame.epoch = live_epoch - 1;
    assert(mic_capture_mode_after_read(&frame, &progress, CAPTURE_AUTO_WAITING) == CAPTURE_AUTO_WAITING);
    frame.epoch = live_epoch;
    progress.transport = CAPTURE_TRANSPORT_BLE;
    assert(mic_capture_mode_after_read(&frame, &progress, CAPTURE_AUTO_WAITING) == CAPTURE_AUTO_WAITING);
    progress.transport = CAPTURE_TRANSPORT_QUIC;
    atomic_store(&s_talking, false);
    assert(mic_capture_mode_after_read(&frame, &progress, CAPTURE_AUTO_WAITING) == CAPTURE_AUTO_WAITING);
    assert(!progress.wifi_grant_read_overlap);
    atomic_store(&s_talking, true);

    now_ms += FRAME_MS;
    atomic_store(&s_uplink_send_us, 0);
    const enum capture_mode mode = mic_capture_mode_after_read(&frame, &progress, CAPTURE_AUTO_WAITING);
    assert(mode == CAPTURE_AUTO && progress.wifi_grant_read_overlap);
    frame.pcm24[0] = 62;
    submit_recording_audio(&capture, &frame, &progress, mode);
    assert(admitted == first + 1 && capture.count == 1);
    assert(queued_frames[first].audio_sequence == 0 && queued_frames[first].pcm24[0] == 61);
    assert(drain_auto_audio(&capture, &frame, &progress, now_ms));
    assert(admitted == first + 2 && progress.offered_frames == 2);
    assert(queued_frames[first + 1].audio_sequence == 1 && queued_frames[first + 1].pcm24[0] == 62);
    atomic_store(&s_talking, false);
}

static void test_automatic_silence_window(void) {
    mic_capture_progress_t progress = {0};
    mic_frame_t frame = {.capture_id = 1, .epoch = 1};
    auto_capture_t preroll = {.count = 3};
    begin_mic_capture_progress(&progress, &frame, &preroll);
    assert(progress.preroll_frames == 3);

    // Short VAD runs keep the conservative default, even at a high level.
    for (unsigned i = 0; i < 9; ++i)
        assert(auto_capture_silence_limit(&progress, true, true) * FRAME_MS == 900);
    assert(auto_capture_silence_limit(&progress, false, false) * FRAME_MS == 900);

    ++frame.capture_id;
    begin_mic_capture_progress(&progress, &frame, &preroll);
    // Quiet speech still gets the full window, including loud non-speech frames.
    for (unsigned i = 0; i < 6; ++i)
        assert(auto_capture_silence_limit(&progress, false, true) * FRAME_MS == 900);
    for (unsigned i = 0; i < 9; ++i)
        assert(auto_capture_silence_limit(&progress, true, false) * FRAME_MS == 900);
    assert(auto_capture_silence_limit(&progress, true, false) * FRAME_MS == 1500);

    // Re-entering the same capture keeps the latch through a pause and resumed speech.
    begin_mic_capture_progress(&progress, &frame, &preroll);
    for (unsigned i = 0; i < 50; ++i)
        assert(auto_capture_silence_limit(&progress, false, false) * FRAME_MS == 1500);
    assert(auto_capture_silence_limit(&progress, true, false) * FRAME_MS == 1500);

    // A new capture cannot inherit the extended window or another utterance's level evidence.
    ++frame.capture_id;
    begin_mic_capture_progress(&progress, &frame, &preroll);
    assert(auto_capture_silence_limit(&progress, false, false) * FRAME_MS == 900);
    for (unsigned i = 0; i < VAD_HOLD_SPEECH_FRAMES; ++i)
        auto_capture_silence_limit(&progress, true, i + 1 < VAD_FAST_SPEECH_FRAMES);
    assert(auto_capture_silence_limit(&progress, false, false) * FRAME_MS == 1500);
    assert(auto_capture_silence_limit(&progress, true, true) * FRAME_MS == 760);
    assert(auto_capture_silence_limit(&progress, false, false) * FRAME_MS == 760);
    progress.read_frames = VAD_FAST_CAPTURE_FRAMES + 1;
    assert(auto_capture_silence_limit(&progress, false, false) * FRAME_MS == 760);
    assert(auto_capture_silence_limit(&progress, true, true) * FRAME_MS == 1500);
    assert(auto_capture_silence_limit(&progress, false, false) * FRAME_MS == 1500);

    // Continuous speech classified in pre-roll counts toward the quiet-speech window.
    ++frame.capture_id;
    preroll.voiced_frames = VAD_HOLD_SPEECH_FRAMES - 1;
    begin_mic_capture_progress(&progress, &frame, &preroll);
    assert(auto_capture_silence_limit(&progress, true, false) * FRAME_MS == 1500);
}

static void test_short_auto_capture(void) {
    vad_buffered_frame_t frames[BOARD_VAD_BUFFER_FRAMES];
    const unsigned small_capacity = VAD_BUFFER_FRAMES;
    fixture_buffer_frames = BOARD_VAD_BUFFER_FRAMES;
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {0};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch};
    begin_mic_capture_progress(&progress, &frame, NULL);
    const unsigned attempts_before = finish_attempts;
    ring_writable = false;
    for (unsigned i = 0; i < VAD_HOLD_SPEECH_FRAMES; ++i)
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, true, true);
    for (unsigned i = 0; i + 1 < VAD_FAST_SILENCE_FRAMES; ++i)
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
    assert(finish_attempts == attempts_before);
    submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, true, true);
    assert(capture.silent_frames == 0);
    for (unsigned i = 0; i < VAD_FAST_SILENCE_FRAMES; ++i)
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
    assert(finish_attempts == attempts_before + 1);
    assert(progress.endpoint_silence_frames == VAD_FAST_SILENCE_FRAMES && !progress.endpoint_backlog_stop);
    assert(progress.trimmed_frames == VAD_FAST_SILENCE_FRAMES - VAD_SILENCE_KEEP_FRAMES);
    fixture_buffer_frames = small_capacity;
}

static void test_delayed_grant_keeps_weak_speech(enum capture_transport transport) {
    const unsigned small_capacity = VAD_BUFFER_FRAMES;
    fixture_buffer_frames = BOARD_VAD_BUFFER_FRAMES;
    vad_buffered_frame_t frames[BOARD_VAD_BUFFER_FRAMES];
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {0};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch};
    begin_mic_capture_progress(&progress, &frame, NULL);
    progress.transport = transport;
    const unsigned attempts_before = finish_attempts;
    const unsigned wait_quiet_frames = transport == CAPTURE_TRANSPORT_QUIC ? 50 : 20;
    ring_writable = false;

    for (unsigned i = 0; i < 15; ++i)
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO_WAITING, true, false);
    for (unsigned i = 0; i < wait_quiet_frames; ++i)
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO_WAITING, false, false);
    assert(progress.grant_wait_speech_frames == 15);
    assert(finish_attempts == attempts_before);

    for (unsigned i = wait_quiet_frames; i < 51; ++i)
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
    assert(capture.silent_frames == 51 && finish_attempts == attempts_before);

    submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, true, false);
    assert(capture.silent_frames == 0);
    for (unsigned i = 0; i + 1 < VAD_HOLD_SILENCE_FRAMES; ++i)
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
    assert(finish_attempts == attempts_before);
    submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
    assert(finish_attempts == attempts_before + 1);
    assert(progress.endpoint_silence_frames == VAD_HOLD_SILENCE_FRAMES && !progress.endpoint_backlog_stop);
    assert(progress.trimmed_frames == VAD_HOLD_SILENCE_FRAMES - VAD_SILENCE_KEEP_FRAMES);
    fixture_buffer_frames = small_capacity;
}

static void test_automatic_silence_under_backpressure(bool ring_recovers) {
    vad_buffered_frame_t frames[BOARD_VAD_BUFFER_FRAMES];
    const unsigned small_capacity = VAD_BUFFER_FRAMES;
    fixture_buffer_frames = BOARD_VAD_BUFFER_FRAMES;
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {0};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch};
    begin_mic_capture_progress(&progress, &frame, NULL);
    progress.transport = ring_recovers ? CAPTURE_TRANSPORT_QUIC : CAPTURE_TRANSPORT_BLE;
    const unsigned first = admitted;
    const unsigned attempts_before = finish_attempts;
    const unsigned speech_frames = 110;
    const unsigned quiet_to_fill = BOARD_VAD_BUFFER_FRAMES - speech_frames;
    assert(quiet_to_fill > VAD_SILENCE_FRAMES && quiet_to_fill < VAD_HOLD_SILENCE_FRAMES);

    ring_writable = false;
    for (unsigned i = 0; i < speech_frames; ++i) {
        frame.pcm24[0] = (uint8_t)(i + 1);
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, true, false);
    }
    frame.pcm24[0] = 0;
    for (unsigned i = 0; i < quiet_to_fill; ++i) {
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
    }
    assert(finish_attempts == attempts_before && capture.count == BOARD_VAD_BUFFER_FRAMES);
    assert(admitted == first && progress.backlog_peak_frames == BOARD_VAD_BUFFER_FRAMES);

    if (ring_recovers) {
        // The full buffer can accept another quiet frame once its oldest PCM has reached the ring.
        ring_writable = true;
        atomic_store(&s_uplink_send_us, 0);
        for (unsigned i = quiet_to_fill; i < VAD_HOLD_SILENCE_FRAMES; ++i) {
            submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
        }
        const unsigned sent = VAD_HOLD_SILENCE_FRAMES - quiet_to_fill;
        assert(finish_attempts == attempts_before + 1 && !progress.endpoint_backlog_stop);
        assert(admitted == first + sent && progress.offered_frames == sent);
        assert(progress.endpoint_silence_frames == VAD_HOLD_SILENCE_FRAMES && progress.endpoint_quiet_skipped == 0);
        assert(progress.trimmed_frames == VAD_HOLD_SILENCE_FRAMES - VAD_SILENCE_KEEP_FRAMES);
        assert(capture.count == speech_frames + VAD_SILENCE_KEEP_FRAMES - sent);
        assert(queued_frames[first].pcm24[0] == 1 && queued_frames[first].audio_sequence == 0);
        assert(capture.buffer[capture.head].pcm24[0] == sent + 1);
    } else {
        finish_lock_available = false;
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
        assert(finish_attempts == attempts_before + 1 && capture.count == BOARD_VAD_BUFFER_FRAMES);
        assert(progress.endpoint_quiet_skipped == 1 && progress.trimmed_frames == 0);

        finish_lock_available = true;
        submit_auto_capture_audio(&capture, &frame, &progress, CAPTURE_AUTO, false, false);
        const unsigned remaining = speech_frames + VAD_SILENCE_KEEP_FRAMES;
        assert(finish_attempts == attempts_before + 2 && progress.endpoint_backlog_stop);
        assert(progress.endpoint_silence_frames == quiet_to_fill && progress.endpoint_quiet_skipped == 2);
        assert(progress.trimmed_frames == quiet_to_fill - VAD_SILENCE_KEEP_FRAMES);
        assert(capture.count == remaining && progress.offered_frames == 0);
        for (unsigned i = 0; i < speech_frames; ++i) {
            assert(capture.buffer[(capture.head + i) % VAD_BUFFER_FRAMES].pcm24[0] == i + 1);
        }

        progress.drain_started_ms = now_ms;
        ring_writable = true;
        assert(!drain_auto_audio(&capture, &frame, &progress, now_ms));
        assert(admitted == first + 1 && queued_frames[first].pcm24[0] == 1);
        assert(queued_frames[first].audio_sequence == 0 && progress.offered_frames == 1);
        ring_writable = false;
        assert(drain_auto_audio(&capture, &frame, &progress, now_ms + VAD_END_DRAIN_MS));
        assert(progress.offered_frames == remaining && progress.drain_dropped_frames == remaining - 1);
    }
    assert(progress.overwritten_frames == 0 && progress.ring_dropped == 0);
    fixture_buffer_frames = small_capacity;
}

static void test_wiener_preserves_weak_onset_frames(void) {
    vad_buffered_frame_t frames[VAD_BUFFER_FRAMES];
    memset(frames, 0, sizeof(frames));
    for (unsigned i = 0; i < VAD_BUFFER_FRAMES; ++i) frames[i].wiener.learn_noise = true;
    auto_capture_t capture = {.buffer = frames, .head = VAD_BUFFER_FRAMES - 2, .count = 3};
    guard_wiener_onset(&capture);
    assert(capture.head == VAD_BUFFER_FRAMES - 2 && capture.count == 3);
    assert(frames[capture.head].wiener.learn_noise);
    assert(!frames[VAD_BUFFER_FRAMES - 1].wiener.learn_noise && !frames[0].wiener.learn_noise);
    assert(frames[1].wiener.learn_noise);
}

int main(void) {
    test_wake_foreground_transition();
    test_automatic_silence_window();
    test_short_auto_capture();
    test_wiener_preserves_weak_onset_frames();
    assert(!wiener_queue_pressured(false, 19999));
    assert(wiener_queue_pressured(false, 20000));
    assert(wiener_queue_pressured(true, 10001));
    assert(!wiener_queue_pressured(true, 10000));

    vad_buffered_frame_t frames[VAD_BUFFER_FRAMES];
    auto_capture_t capture = {.buffer = frames};
    mic_capture_progress_t progress = {.transport = CAPTURE_TRANSPORT_BLE, .drain_started_ms = 100};
    mic_frame_t frame = {.capture_id = 1, .epoch = live_epoch};
    wifi_up = true;

    append(&capture, &progress, &frame, 1);
    append(&capture, &progress, &frame, 2);
    send_auto_audio(&capture, &frame, &progress);
    assert(capture.count == 2 && progress.offered_frames == 0 && progress.ring_full_retained == 1);
    assert(progress.ring_dropped == 0 && atomic_load(&s_mic_dropped) == 0);

    ring_writable = true;
    assert(!drain_auto_audio(&capture, &frame, &progress, 110));
    assert(admitted == 1 && queued_frames[0].pcm24[0] == 1 && queued_frames[0].audio_sequence == 0);
    assert(drain_auto_audio(&capture, &frame, &progress, 130));
    assert(admitted == 2 && queued_frames[1].pcm24[0] == 2 && queued_frames[1].audio_sequence == 1);
    assert(progress.offered_frames == 2 && progress.overwritten_frames == 0);

    ring_writable = false;
    for (unsigned i = 3; i <= 7; ++i) append(&capture, &progress, &frame, i);
    assert(capture.count == VAD_BUFFER_FRAMES && progress.backlog_peak_frames == VAD_BUFFER_FRAMES);
    assert(progress.offered_frames == 3 && progress.overwritten_frames == 1);

    progress.transport = CAPTURE_TRANSPORT_QUIC;
    ring_writable = true;
    ring_pending = 0;
    send_auto_audio(&capture, &frame, &progress);
    assert(admitted == 4 && atomic_load(&s_wifi_catchup_frames) == 1);
    assert(queued_frames[2].pcm24[0] == 4 && queued_frames[2].audio_sequence == 3);
    assert(queued_frames[3].pcm24[0] == 5 && queued_frames[3].audio_sequence == 4);

    ring_writable = false;
    assert(!drain_auto_audio(&capture, &frame, &progress, 1099));
    assert(capture.count == 2 && progress.offered_frames == 5);
    assert(drain_auto_audio(&capture, &frame, &progress, 1100));
    assert(capture.count == 0 && progress.offered_frames == 7 && progress.drain_dropped_frames == 2);
    assert(drain_auto_audio(&capture, &frame, &progress, 1101) && progress.offered_frames == 7);
    assert(progress.ring_queued == 4 && progress.ring_dropped == 0);

    assert(!queue_mic_audio(&frame, &progress, MIC_DROP_IF_FULL));
    assert(progress.offered_frames == 8 && progress.ring_dropped == 1 && atomic_load(&s_mic_dropped) == 1);
    test_live_admission_order(frames);
    test_quic_catchup_pacing(frames);
    test_quic_catchup_headroom(frames);
    test_quic_grant_during_read(frames);
    test_delayed_grant_keeps_weak_speech(CAPTURE_TRANSPORT_QUIC);
    test_delayed_grant_keeps_weak_speech(CAPTURE_TRANSPORT_BLE);
    test_automatic_silence_under_backpressure(false);
    test_automatic_silence_under_backpressure(true);
    test_reset_after_reserve(frames);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            temp = Path(directory)
            case = temp / "voice_uplink_backlog.c"
            binary = temp / ("voice_uplink_backlog.exe" if os.name == "nt" else "voice_uplink_backlog")
            case.write_text(program, encoding="utf-8")
            for flags in ([], ["-DVOICE_VOICE_FRAME_PROFILE"]):
                with self.subTest(profile=bool(flags)):
                    subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                                               str(case), "-o", str(binary)], check=True)
                    subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
