/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Built only with CONFIG_VOICE_WAKEWORD_ENABLE (components/voice/CMakeLists.txt);
 * the header has the no-op stubs for builds without it. */
#include "voice_wakeword_glue.h"

#include "sdkconfig.h"

#if CONFIG_VOICE_WAKEWORD_ENABLE

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#include "voice_audio.h"
#include "voice_device_input.h"
#include "voice_mem.h"
#include "voice_settings.h"
#include "voice_state.h"
#include "voice_session.h"
#include "voice_wakeword.h"
#include "ww_runner.h"

#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
#include <stdio.h>

#include "voice_console.h"
#endif

static const char *TAG = "muse_wake";

#if CONFIG_VOICE_LOCAL_VOICE

typedef struct {
    uint32_t generation;
    uint32_t sequence;
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
    uint32_t queued_us;
#endif
    int16_t pcm[VOICE_WW_CHUNK_FRAMES];
} local_wake_block_t;

static QueueHandle_t s_local_tap;
static ww_runner_t *s_local_runner;
static atomic_bool s_local_ready, s_local_enabled, s_local_tap_open, s_local_runner_ok;
static atomic_uint s_local_generation = 1, s_local_detection, s_local_wakes, s_local_drops;

#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
enum {
    SAMPLE_BLOCKS = 150,
    SAMPLE_PRE_BLOCKS = 15,
    SAMPLE_FRAMES = SAMPLE_BLOCKS * VOICE_WW_CHUNK_FRAMES,
    SAMPLE_ARM_MS = 20000,
    SAMPLE_COLLECT_MS = 4000,
    SAMPLE_READY_MS = 30000,
    SAMPLE_EXPORT_MS = 20000,
    SAMPLE_ONSET_RMS = 328, /* -40 dBFS, on two consecutive 20 ms blocks */
    SAMPLE_USB_BYTES = 96,
};

typedef enum {
    SAMPLE_IDLE, SAMPLE_ARMED, SAMPLE_COLLECTING, SAMPLE_READY, SAMPLE_EXPORTING,
    SAMPLE_CANCEL_REQUESTED, SAMPLE_CLEARING, SAMPLE_CANCELLED, SAMPLE_TIMEOUT, SAMPLE_INTERRUPTED,
} wake_sample_state_t;

typedef struct {
    int16_t pcm[SAMPLE_FRAMES];
    int16_t preroll[SAMPLE_PRE_BLOCKS][VOICE_WW_CHUNK_FRAMES];
} wake_sample_buffer_t;

_Static_assert(SAMPLE_FRAMES == 48000, "USB sample protocol uses 48000 mono frames");

/* Wake task owns the buffer until it publishes READY. The serial task
 * must claim READY before reading it. Other commands change flags only. */
static wake_sample_buffer_t *s_sample;
static _Atomic(wake_sample_state_t) s_sample_state;
static atomic_uint s_sample_expiry, s_sample_arm_us;
static unsigned s_sample_pos, s_preroll_next, s_preroll_count, s_onset_count;
static uint32_t s_sample_generation, s_sample_sequence;

static bool sample_active(wake_sample_state_t state)
{
    return state == SAMPLE_ARMED || state == SAMPLE_COLLECTING || state == SAMPLE_CANCEL_REQUESTED;
}

static uint32_t sample_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool sample_expired(uint32_t now_ms)
{
    return (int32_t)(now_ms - atomic_load(&s_sample_expiry)) >= 0;
}

static void sample_reset_cursor(void)
{
    s_sample_pos = s_preroll_next = s_preroll_count = s_onset_count = 0;
    s_sample_generation = s_sample_sequence = 0;
}

static void sample_discard(wake_sample_state_t state, wake_sample_state_t result)
{
    if (atomic_compare_exchange_strong(&s_sample_state, &state, SAMPLE_CLEARING)) {
        memset(s_sample, 0, sizeof(*s_sample));
        sample_reset_cursor();
        atomic_store(&s_sample_state, result);
    }
}

static void sample_poll(uint32_t now_ms)
{
    wake_sample_state_t state = atomic_load(&s_sample_state);
    if (state == SAMPLE_CANCEL_REQUESTED) {
        sample_discard(state, SAMPLE_CANCELLED);
    } else if (sample_active(state) || state == SAMPLE_READY) {
        if (sample_expired(now_ms)) {
            sample_discard(state, SAMPLE_TIMEOUT);
        } else if (!voice_console_host() || (state == SAMPLE_COLLECTING && !s_local_tap_open)) {
            sample_discard(state, SAMPLE_INTERRUPTED);
        }
    }
}

static bool sample_take_block(const local_wake_block_t *block, uint32_t now_ms)
{
    wake_sample_state_t state = atomic_load(&s_sample_state);
    if (state != SAMPLE_ARMED && state != SAMPLE_COLLECTING) return sample_active(state);
    if (state == SAMPLE_ARMED && (int32_t)(block->queued_us - atomic_load(&s_sample_arm_us)) <= 0) {
        return true;
    }
    if (s_sample_generation != 0 && (s_sample_generation != block->generation ||
                                    s_sample_sequence + 1 != block->sequence)) {
        sample_discard(state, SAMPLE_INTERRUPTED);
        return true;
    }
    s_sample_generation = block->generation;
    s_sample_sequence = block->sequence;
    if (state == SAMPLE_ARMED) {
        memcpy(s_sample->preroll[s_preroll_next], block->pcm, sizeof(block->pcm));
        s_preroll_next = (s_preroll_next + 1) % SAMPLE_PRE_BLOCKS;
        if (s_preroll_count < SAMPLE_PRE_BLOCKS) ++s_preroll_count;
        uint64_t energy = 0;
        for (unsigned i = 0; i < VOICE_WW_CHUNK_FRAMES; ++i) {
            const int32_t x = block->pcm[i];
            energy += x * x;
        }
        if (energy >= (uint64_t)SAMPLE_ONSET_RMS * SAMPLE_ONSET_RMS * VOICE_WW_CHUNK_FRAMES) {
            ++s_onset_count;
        } else {
            s_onset_count = 0;
        }
        if (s_onset_count == 2 && atomic_compare_exchange_strong(&s_sample_state, &state, SAMPLE_COLLECTING)) {
            atomic_store(&s_sample_expiry, now_ms + SAMPLE_COLLECT_MS);
            s_sample_pos = SAMPLE_PRE_BLOCKS - s_preroll_count;
            unsigned oldest = (s_preroll_next + SAMPLE_PRE_BLOCKS - s_preroll_count) % SAMPLE_PRE_BLOCKS;
            while (s_sample_pos < SAMPLE_PRE_BLOCKS) {
                memcpy(s_sample->pcm + s_sample_pos++ * VOICE_WW_CHUNK_FRAMES,
                       s_sample->preroll[oldest], sizeof(block->pcm));
                oldest = (oldest + 1) % SAMPLE_PRE_BLOCKS;
            }
            memset(s_sample->preroll, 0, sizeof(s_sample->preroll));
        }
    } else {
        memcpy(s_sample->pcm + s_sample_pos++ * VOICE_WW_CHUNK_FRAMES, block->pcm, sizeof(block->pcm));
        if (s_sample_pos == SAMPLE_BLOCKS) {
            sample_reset_cursor();
            atomic_store(&s_sample_expiry, now_ms + SAMPLE_READY_MS);
            atomic_compare_exchange_strong(&s_sample_state, &state, SAMPLE_READY);
        }
    }
    return true;
}

static bool sample_line(const char *line)
{
    return voice_console_write(line, strlen(line));
}

static void sample_status(wake_sample_state_t state)
{
    static const char *const lines[] = {
        [SAMPLE_IDLE] = "@wake_sample state=idle\n",
        [SAMPLE_ARMED] = "@wake_sample state=armed rate=16000 samples=48000\n",
        [SAMPLE_COLLECTING] = "@wake_sample state=collecting\n",
        [SAMPLE_READY] = "@wake_sample state=ready\n",
        [SAMPLE_EXPORTING] = "@wake_sample state=busy\n",
        [SAMPLE_CANCEL_REQUESTED] = "@wake_sample state=cancelled\n",
        [SAMPLE_CLEARING] = "@wake_sample state=busy\n",
        [SAMPLE_CANCELLED] = "@wake_sample state=cancelled\n",
        [SAMPLE_TIMEOUT] = "@wake_sample state=timeout\n",
        [SAMPLE_INTERRUPTED] = "@wake_sample state=interrupted\n",
    };
    sample_line(lines[state]);
}

static bool sample_write_pcm(void)
{
    static const char hex[] = "0123456789abcdef";
    const uint8_t *pcm = (const uint8_t *)s_sample->pcm;
    const unsigned total = sizeof(s_sample->pcm);
    const uint32_t started_ms = sample_now_ms();
    if (!sample_line("@wake_sample begin rate=16000 samples=48000 format=s16le\n")) return false;
    for (unsigned offset = 0; offset < total; offset += SAMPLE_USB_BYTES) {
        if (sample_now_ms() - started_ms >= SAMPLE_EXPORT_MS) return false;
        char line[48 + 2 * SAMPLE_USB_BYTES];
        const int header = snprintf(line, sizeof(line), "@wake_sample data offset=%u hex=", offset);
        const unsigned left = total - offset;
        const unsigned count = left < SAMPLE_USB_BYTES ? left : SAMPLE_USB_BYTES;
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t byte = pcm[offset + i];
            line[header + 2 * i] = hex[byte >> 4];
            line[header + 2 * i + 1] = hex[byte & 15];
        }
        line[header + 2 * count] = '\n';
        if (!voice_console_write(line, header + 2 * count + 1)) return false;
    }
    return sample_line("@wake_sample end bytes=96000\n");
}

bool voice_wakeword_sample_command(const char *line)
{
    if (strncmp(line, "wake.sample.", 12) != 0) return false;
    if (!s_local_ready || s_sample == NULL) {
        sample_line("@wake_sample state=unavailable\n");
        return true;
    }
    wake_sample_state_t state = atomic_load(&s_sample_state);
    const char *action = line + 12;
    if (!strcmp(action, "arm")) {
        if (sample_active(state) || state == SAMPLE_READY || state == SAMPLE_CLEARING || state == SAMPLE_EXPORTING) {
            sample_line("@wake_sample state=busy\n");
        } else if (!voice_wakeword_listening() || !voice_console_host()) {
            sample_line("@wake_sample state=not_listening\n");
        } else {
            atomic_store(&s_local_detection, 0);
            atomic_store(&s_sample_arm_us, (uint32_t)esp_timer_get_time());
            atomic_store(&s_sample_expiry, sample_now_ms() + SAMPLE_ARM_MS);
            atomic_store(&s_sample_state, SAMPLE_ARMED);
            sample_status(SAMPLE_ARMED);
        }
    } else if (!strcmp(action, "cancel")) {
        while (state == SAMPLE_ARMED || state == SAMPLE_COLLECTING || state == SAMPLE_READY) {
            if (atomic_compare_exchange_strong(&s_sample_state, &state, SAMPLE_CANCEL_REQUESTED)) {
                state = SAMPLE_CANCEL_REQUESTED;
                break;
            }
        }
        sample_status(state);
    } else if (!strcmp(action, "export")) {
        if (state == SAMPLE_READY && !sample_expired(sample_now_ms()) &&
            atomic_compare_exchange_strong(&s_sample_state, &state, SAMPLE_EXPORTING)) {
            const bool sent = sample_write_pcm();
            memset(s_sample, 0, sizeof(*s_sample));
            atomic_store(&s_sample_state, sent ? SAMPLE_IDLE : SAMPLE_INTERRUPTED);
            if (!sent) sample_status(SAMPLE_INTERRUPTED);
        } else {
            sample_status(state);
        }
    } else if (!strcmp(action, "status")) {
        sample_status(state);
    } else {
        sample_line("@wake_sample state=invalid_command\n");
    }
    return true;
}
#endif

typedef struct {
    unsigned fed, scored, clipped, gaps;
    uint64_t raw_peak_power, input_peak_power;
    float peak_score;
} local_wake_window_t;

static void local_wake_score(void *context, float probability)
{
    local_wake_window_t *window = context;
    ++window->scored;
    if (probability > window->peak_score) window->peak_score = probability;
}

static double local_wake_dbfs(uint64_t power)
{
    return 10.0 * log10((power + 1.0) / (VOICE_WW_CHUNK_FRAMES * 32768.0 * 32768.0));
}

static void local_wake_task(void *arg)
{
    (void)arg;
    uint32_t generation = 0, sequence = 0;
    uint32_t next_log_ms = 0;
    float previous_in = 0, previous_out = 0;
    local_wake_block_t block;
    local_wake_window_t window = {0};
    ww_runner_set_score_hook(s_local_runner, local_wake_score, &window);
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
    for (;;) {
        const BaseType_t received = xQueueReceive(s_local_tap, &block, pdMS_TO_TICKS(100));
        sample_poll(sample_now_ms());
        if (received != pdTRUE) continue;
#else
    while (xQueueReceive(s_local_tap, &block, portMAX_DELAY) == pdTRUE) {
#endif
        if (block.generation != atomic_load(&s_local_generation) || !s_local_enabled || !s_local_tap_open) continue;
        const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        bool suppress_wake = false;
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
        suppress_wake = sample_take_block(&block, now_ms);
#endif
        if (generation != block.generation || block.sequence != sequence + 1) {
            if (generation == block.generation) ++window.gaps;
            else {
                window = (local_wake_window_t){0};
                next_log_ms = now_ms + 5000;
            }
            previous_in = previous_out = 0;
            ww_runner_reset(s_local_runner);
            ww_runner_set_listening(s_local_runner, true);
        }
        generation = block.generation;
        sequence = block.sequence;
        /* The keyword input keeps an 80 Hz high-pass at unity gain.
         * The fixed 6 dB boost clipped loud input in the watch logs. */
        const float high_pass = 1.0f / (1.0f + 2.0f * 3.14159265f * 80.0f / 16000.0f);
        uint64_t raw_power = 0, input_power = 0;
        for (unsigned i = 0; i < VOICE_WW_CHUNK_FRAMES; ++i) {
            const int32_t raw = block.pcm[i];
            raw_power += raw * raw;
            previous_out = high_pass * (previous_out + raw - previous_in);
            previous_in = (float)raw;
            int32_t sample = (int32_t)previous_out;
            if (sample > INT16_MAX) { sample = INT16_MAX; ++window.clipped; }
            else if (sample < INT16_MIN) { sample = INT16_MIN; ++window.clipped; }
            block.pcm[i] = (int16_t)sample;
            input_power += sample * sample;
        }
        if (raw_power > window.raw_peak_power) window.raw_peak_power = raw_power;
        if (input_power > window.input_peak_power) window.input_peak_power = input_power;
        ++window.fed;
        const ww_event_t event = ww_runner_feed(s_local_runner, block.pcm, VOICE_WW_CHUNK_FRAMES);
        atomic_store(&s_local_runner_ok, ww_runner_ok(s_local_runner));
        if ((int32_t)(now_ms - next_log_ms) >= 0 || event == WW_EVENT_WAKE) {
            ESP_LOGI(TAG, "local wake audio: blocks=%u scores=%u raw_peak=%.1f dBFS input_peak=%.1f dBFS "
                          "score_peak=%.3f clipped=%u gaps=%u dropped_samples=%u detected=%d screen_asleep=%d",
                     window.fed, window.scored, local_wake_dbfs(window.raw_peak_power),
                     local_wake_dbfs(window.input_peak_power), (double)window.peak_score, window.clipped,
                     window.gaps, atomic_load(&s_local_drops), event == WW_EVENT_WAKE, voice_state_asleep());
            window = (local_wake_window_t){0};
            next_log_ms = now_ms + 5000;
        }
        if (event == WW_EVENT_WAKE && !suppress_wake && generation == s_local_generation && s_local_enabled &&
            s_local_tap_open
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
            && !sample_active(atomic_load(&s_sample_state))
#endif
        ) {
            atomic_store(&s_local_detection, generation);
        }
    }
    vTaskDeleteWithCaps(NULL);
}

esp_err_t voice_wakeword_init(QueueHandle_t queue)
{
    (void)queue;
    if (s_local_ready) return ESP_OK;
    s_local_tap = xQueueCreateWithCaps(6, sizeof(local_wake_block_t), VOICE_BIG_CAPS);
    const ww_config_t config = {
        .sample_rate_hz = 16000,
        .vad = WW_VAD_ENERGY,
    };
    s_local_runner = s_local_tap ? ww_runner_create(&config) : NULL;
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
    if (s_local_runner != NULL) {
        s_sample = heap_caps_calloc(1, sizeof(*s_sample), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
#endif
    if (!s_local_runner || xTaskCreatePinnedToCoreWithCaps(local_wake_task, "voice_wake", 8192,
            NULL, 4, NULL, VOICE_AUDIO_CORE, VOICE_BIG_CAPS) != pdPASS) {
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
        heap_caps_free(s_sample);
        s_sample = NULL;
#endif
        if (s_local_runner) ww_runner_destroy(s_local_runner);
        if (s_local_tap) vQueueDeleteWithCaps(s_local_tap);
        s_local_runner = NULL;
        s_local_tap = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_local_enabled = voice_settings_wakeword_on();
    s_local_ready = true;
    ESP_LOGI(TAG, "local keyword ready: model=hey_jarvis_v2 runner=%s opt_in=%d",
             voice_wakeword_runner_kind(), s_local_enabled);
    return ESP_OK;
}

const char *voice_wakeword_runner_kind(void) { return "tflm"; }

bool voice_wakeword_enabled(void) { return s_local_ready && s_local_enabled; }

bool voice_wakeword_listening(void)
{
    return voice_wakeword_enabled() && s_local_tap_open && s_local_runner_ok;
}

void voice_wakeword_set_enabled(bool on)
{
    if (on && !s_local_ready) return;
    if (atomic_exchange(&s_local_enabled, on) != on) atomic_fetch_add(&s_local_generation, 1);
    voice_settings_set_wakeword_on(on);
    voice_state_nudge();
}

bool voice_wakeword_local_audio(const int16_t *pcm)
{
    static uint32_t sequence;
    const bool open = pcm != NULL && voice_wakeword_enabled();
    if (atomic_exchange(&s_local_tap_open, open) != open) atomic_fetch_add(&s_local_generation, 1);
    if (!open) return false;
    const uint32_t generation = s_local_generation;
    if (atomic_exchange(&s_local_detection, 0) == generation
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
        && !sample_active(atomic_load(&s_sample_state))
#endif
    ) {
        atomic_fetch_add(&s_local_wakes, 1);
        return true;
    }
    local_wake_block_t block = { .generation = generation, .sequence = ++sequence };
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
    block.queued_us = (uint32_t)esp_timer_get_time();
#endif
    memcpy(block.pcm, pcm, sizeof(block.pcm));
    if (xQueueSend(s_local_tap, &block, 0) != pdTRUE) atomic_fetch_add(&s_local_drops, VOICE_WW_CHUNK_FRAMES);
    return false;
}

void voice_wakeword_status(voice_wakeword_status_t *out)
{
    if (out) {
        *out = (voice_wakeword_status_t){
            .enabled = voice_wakeword_enabled(), .listening = voice_wakeword_listening(),
            .runner = voice_wakeword_runner_kind(), .wakes = s_local_wakes, .dropped_frames = s_local_drops,
        };
    }
}

#else   /* Upstream voice-note wake word. */

#define TAP_CHUNKS 25                                  /* 500 ms of scheduling slack */
#define ITEM_BYTES (sizeof(voice_ww_chunk_t))           /* a numbered chunk */
_Static_assert(VOICE_AUDIO_CHUNK == VOICE_WW_CHUNK_FRAMES, "the tap carries whole muse_audio chunks");
_Static_assert(VOICE_WAKEWORD_BACKLOG_CHUNKS >= TAP_CHUNKS + 2,
               "the recorder's backlog must cover a full tap plus the chunks read before it starts");
_Static_assert((VOICE_WAKEWORD_BACKLOG_CHUNKS & (VOICE_WAKEWORD_BACKLOG_CHUNKS - 1)) == 0,
               "a power of two keeps the history's slots continuous across the number wrap");
#define PRE_FRAMES (VOICE_AUDIO_RATE)                   /* 1 s of upload pre-roll */
#define WAKE_TASK_STACK 8192
#define WAKE_TASK_PRIO 5                               /* below voice_session (6) */

static QueueHandle_t s_queue;
static ww_runner_t *s_runner;
static voice_wakeword_core_t s_core;
/* voice_task -> wake task. A stream buffer is FreeRTOS's single-writer,
 * single-reader primitive: the writer owns the head and the reader the
 * tail, so neither needs a lock. Only whole chunks are ever written. */
static StreamBufferHandle_t s_tap;
static volatile uint32_t s_tap_drops;   /* frames; voice_task only writes */
/* voice_task only: its numbered copy of the last 32 chunks it tapped,
 * for the recorder's backlog (voice_wakeword_take_backlog). */
static voice_ww_history_t s_hist;
static voice_ww_chunk_t *s_hist_slots;
/* Set by the wake task before it posts a hands-free press: the number of
 * the first chunk after the seed, which the recorder appends from. */
static atomic_uint s_seed_end;
static atomic_bool s_backlog_owed;
static uint32_t s_last_seq;    /* wake task only: the chunk being ticked */
static bool s_have_seq;        /* wake task only: s_last_seq is set */
static voice_ww_ring_t s_pre;    /* wake task only: upload pre-roll */
static int16_t *s_snap;         /* PRE_FRAMES, for voice_session_seed_preroll */
static bool s_started;
/* Cross-task control surface: other tasks only publish the desired
 * flags below (and the PTT edge flags). The wake task is the single
 * reader of the tap and the single writer of the pre-roll ring, the
 * session core, and the runner, applying flag transitions at its loop
 * boundary in apply_requests(). That keeps the runner single-threaded
 * (see ww_runner.h). Writers: s_enabled and s_disables any task;
 * s_playback, s_ptt_turn and s_pending_* voice_session; s_applied_* and the
 * rest the wake task. */
static volatile bool s_enabled;      /* desired listening opt-in */
/* Disable generation: bumped by every disable. A press carries the value
 * from when its wake was heard, and voice_session drops the turn once it
 * moves (voice_wakeword_turn_wanted): audio already streamed has left, but
 * nothing more leaves once listening is off, and the note isn't committed
 * or kept. */
static atomic_uint s_disables;
static uint32_t s_arm_gen;           /* wake task only: s_disables when the wake was heard */
static volatile bool s_playback;     /* desired: own-voice playback active */
static volatile bool s_ptt_turn;     /* desired: physical PTT turn recording */
static atomic_bool s_pending_down, s_pending_up;   /* physical, from voice_session */
static volatile bool s_applied_enabled;   /* wake task applies; taps/status read */
static bool s_applied_playback;           /* wake task only */
static bool s_applied_ptt_turn;           /* wake task only */
static voice_wakeword_stats_t s_stats_snap;   /* wake task writes, status reads */
static int s_state_snap;
static volatile bool s_runner_ok = true;   /* wake task writes: the runner can detect */
static uint32_t s_capture_chunks;                    /* wake task only, for the log */
static size_t s_seeded_frames;
static bool s_up_owed;   /* wake task only: a synthetic release the full queue refused */
static int64_t s_armed_us;   /* wake task only: when the waiting wake was heard */
static volatile bool s_turn_end_req;   /* voice_session ended the hands-free turn itself */

const char *voice_wakeword_runner_kind(void)
{
    return "tflm";
}

bool voice_wakeword_enabled(void)
{
    return s_started && s_enabled;
}

bool voice_wakeword_turn_wanted(uint32_t disables)
{
    return s_started && atomic_load(&s_disables) == disables;
}

bool voice_wakeword_listening(void)
{
    /* A runner whose model failed to load or run hears nothing:
     * not listening until a reset reloads it. */
    /* Off as soon as a disable is requested (s_enabled), not only once the
     * wake task applies it: the wake task applies it before the next chunk,
     * so nothing more is heard, and wakeword.disable's reply and the
     * indicator must not say listening. On only once applied. */
    return s_started && s_enabled && s_applied_enabled && s_runner_ok && !s_applied_playback &&
           !s_applied_ptt_turn && !voice_session_resting();
}

void voice_wakeword_set_ptt_turn(bool active)
{
    if (!s_started) {
        return;
    }
    s_ptt_turn = active;   /* applied by the wake task */
}

void voice_wakeword_on_audio(const int16_t *pcm, size_t frames)
{
    if (!s_started || !s_applied_enabled) {
        return;   /* one branch while off: keep the tap cheap */
    }
    if (frames != VOICE_AUDIO_CHUNK) {
        s_tap_drops += frames;   /* the voice loops only ever pass whole chunks */
        return;
    }
    /* Numbered and kept for the recorder first, so a chunk the full tap
     * drops still reaches a hands-free note. */
    const voice_ww_chunk_t *item = voice_ww_history_push(&s_hist, pcm);
    /* Whole items or nothing: a send into too little space would be
     * partial, so check first. Space only grows between the check and the
     * send (this is the only writer). On overload the newest chunk drops. */
    if (xStreamBufferSpacesAvailable(s_tap) >= ITEM_BYTES) {
        xStreamBufferSend(s_tap, item, ITEM_BYTES, 0);
    } else {
        s_tap_drops += frames;
    }
}

void voice_wakeword_note_ptt(bool down)
{
    if (down) {
        atomic_store(&s_pending_down, true);
    } else {
        atomic_store(&s_pending_up, true);
    }
}

bool voice_wakeword_take_backlog(const int16_t *chunks[], size_t max, size_t *count)
{
    *count = 0;
    if (!s_started || !atomic_exchange(&s_backlog_owed, false)) {
        return true;   /* nothing owed: the seed stands alone */
    }
    bool complete;
    *count = voice_ww_history_since(&s_hist, atomic_load(&s_seed_end), chunks, max, &complete);
    if (!complete) {
        ESP_LOGW(TAG, "hands-free note dropped: audio after its seed was lost to overload");
    }
    return complete;
}

void voice_wakeword_turn_ended(void)
{
    if (!s_started) {
        return;
    }
    s_turn_end_req = true;   /* applied by the wake task */
}

void voice_wakeword_set_playback(bool on)
{
    if (!s_started) {
        return;
    }
    s_playback = on;   /* applied by the wake task */
}

void voice_wakeword_set_enabled(bool on)
{
    if (!s_started) {
        /* Init failed, so nothing listens. Saving "on" would start
         * listening at a later boot nobody asked for; "off" still saves. */
        if (!on) {
            voice_settings_set_wakeword_on(false);
        }
        return;
    }
    voice_settings_set_wakeword_on(on);
    /* Publish only. The wake task applies the transition, so a
     * redundant enable cannot reset a live session out from under
     * voice_session (which would orphan the synthetic hold). */
    s_enabled = on;
    if (!on) {
        atomic_fetch_add(&s_disables, 1);
    }
    /* A voice task resting asleep on battery re-checks now rather than at
     * its 60 s backstop: listening keeps the codecs on. */
    voice_state_nudge();
}

static bool post_ptt(voice_ptt_t type)
{
    /* The current input epoch, like a real edge: voice_session cancels a press
     * whose epoch is stale, so a zero here would end every hands-free turn
     * once any real edge had been dropped. */
    voice_input_event_t ev = { .type = type, .synthetic = true, .epoch = voice_input_call_epoch(),
                              .at_us = esp_timer_get_time(), .disables = s_arm_gen };
    if (xQueueSend(s_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "input queue full, synthetic %s %s", type == VOICE_PTT_DOWN ? "down" : "up",
                 type == VOICE_PTT_DOWN ? "dropped" : "retried next chunk");
        return false;
    }
    return true;
}

/* One core tick and everything its actions mean for the device. */
static void tick(const voice_wakeword_input_t *in)
{
    /* A release the full queue refused goes first: without it the turn
     * it ends would record to its 15 s cap. */
    if (s_up_owed && post_ptt(VOICE_PTT_UP)) {
        s_up_owed = false;
    }
    voice_ww_state_t before = voice_wakeword_core_state(&s_core);
    uint32_t act = voice_wakeword_core_tick(&s_core, in);
    voice_ww_state_t now = voice_wakeword_core_state(&s_core);
    if (now == VOICE_WW_CAPTURING || now == VOICE_WW_CAPTURING_PTT) {
        s_capture_chunks++;
    }
    if (before == VOICE_WW_IDLE && now == VOICE_WW_ARMED) {
        ESP_LOGI(TAG, "wake heard (runner=%s), listening for speech", voice_wakeword_runner_kind());
        s_armed_us = esp_timer_get_time();
        s_arm_gen = atomic_load(&s_disables);
        voice_state_set_asleep(false);   /* like a talk press: the prompt must be seen */
        voice_state_set_caption("HEY MUSE HEARD - SPEAK NOW");
    }
    if (act & VOICE_WW_ACTION_POST_PTT_DOWN) {
        /* The seed is the pre-roll through this chunk (at most 1 s). The
         * voice task may already have tapped later chunks that this task
         * hasn't reached (up to TAP_CHUNKS under load): the recorder takes
         * those from its own numbered copy, from s_seed_end on, so the note
         * runs on without a gap or a repeat. Endpointing still trails live
         * audio by that backlog. */
        s_seeded_frames = voice_ww_ring_snapshot(&s_pre, s_snap, PRE_FRAMES);
        voice_session_seed_preroll(s_snap, s_seeded_frames);
        atomic_store(&s_seed_end, s_last_seq + 1);
        atomic_store(&s_backlog_owed, true);
        s_capture_chunks = 0;
        /* Show the capture state here, before posting: record() sets the
         * same state when it accepts the turn, and replaces it with the
         * reason when it cannot (for example, Muse is not set up yet). */
        voice_state_set_mode(VOICE_MODE_LISTENING);
        voice_state_set_caption("LISTENING...");
        /* Never a press ahead of an owed release. A press the queue
         * refused opens no turn: drop the session and its seed, so no
         * stray release or stale pre-roll follows it. */
        if (!s_up_owed && post_ptt(VOICE_PTT_DOWN)) {
            ESP_LOGI(TAG, "speech started, pre-roll %.2fs", (double)s_seeded_frames / VOICE_AUDIO_RATE);
        } else {
            voice_wakeword_core_abort(&s_core);
            voice_session_seed_preroll(NULL, 0);
            atomic_store(&s_backlog_owed, false);
            /* And take back the capture state shown above: no turn will
             * replace it, and auto-sleep waits for IDLE. */
            if (voice_state_mode(NULL) == VOICE_MODE_LISTENING) {
                voice_state_set_mode(VOICE_MODE_IDLE);
                voice_state_set_caption("%s", "");
            }
        }
    }
    /* A press noted since this tick's input was read (the voice side
     * consumed it during inference) has taken the turn over: the finger's
     * release ends it, so no synthetic release goes. The next tick sees
     * the press with the core already idle. */
    bool taken_over = atomic_load(&s_pending_down);
    if ((act & VOICE_WW_ACTION_POST_PTT_UP) && !taken_over && !post_ptt(VOICE_PTT_UP)) {
        s_up_owed = true;
    }
    if (act & VOICE_WW_ACTION_CONVERTED_TO_PTT) {
        ESP_LOGI(TAG, "the talk button took over");
    }
    if (act & VOICE_WW_ACTION_SUBMITTED) {
        ESP_LOGI(TAG, "wake: captured %.1fs, preroll %.1fs",
                 s_capture_chunks * (double)VOICE_AUDIO_CHUNK / VOICE_AUDIO_RATE,
                 (double)s_seeded_frames / VOICE_AUDIO_RATE);
    }
    if (act & VOICE_WW_ACTION_CANCELLED) {
        if (before == VOICE_WW_ARMED) {
            voice_state_set_caption("%s", "");   /* ours to clear; no churn beyond that */
            ESP_LOGI(TAG, "wake ignored (no speech followed)");
        } else {
            ESP_LOGI(TAG, "hands-free note dropped (listening turned off)");
        }
    }
}

/* Wake task only: turn the published desire flags into transitions
 * on the pre-roll ring, core, and runner. Outside init this is the one place
 * those objects are mutated, so no other task can race them. */
static void apply_requests(void)
{
    if (s_enabled != s_applied_enabled) {
        bool on = s_enabled;
        if (on) {
            /* Re-enabled while a disable is still closing a capture:
             * let the core post its up/submit first, then reset. */
            if (voice_wakeword_core_state(&s_core) != VOICE_WW_IDLE) {
                voice_wakeword_input_t in = { 0 };
                tick(&in);
            }
            xStreamBufferReset(s_tap);   /* no task blocks on it here: we are its reader */
            s_have_seq = false;          /* the chunks skipped while off weren't lost */
            voice_ww_ring_clear(&s_pre);
            voice_wakeword_core_reset(&s_core);   /* an owed release still goes */
            atomic_store(&s_pending_down, false);
            atomic_store(&s_pending_up, false);
            ww_runner_reset(s_runner);
        } else {
            voice_ww_ring_clear(&s_pre);
            /* The core closes an open capture on its next ticks with
             * enabled=false; the task keeps ticking until it is idle. */
        }
        s_applied_enabled = on;
        ww_runner_set_listening(s_runner, on);
        ESP_LOGI(TAG, "listening %s (runner=%s)", on ? "on" : "off", voice_wakeword_runner_kind());
    }
    if (s_turn_end_req) {
        s_turn_end_req = false;
        /* The turn is over on the voice side: close a capture still open
         * here (its release would be stray now) and forget an owed one.
         * An arming is a new session, not this turn's. */
        s_up_owed = false;
        voice_ww_state_t st = voice_wakeword_core_state(&s_core);
        if (st == VOICE_WW_CAPTURING || st == VOICE_WW_CAPTURING_PTT) {
            voice_wakeword_core_abort(&s_core);
            ESP_LOGI(TAG, "hands-free turn ended by the recorder");
        }
    }
    if (s_playback != s_applied_playback) {
        s_applied_playback = s_playback;
        ww_runner_set_suppressed(s_runner, s_applied_playback || s_applied_ptt_turn);
        voice_ww_ring_clear(&s_pre);   /* Muse's own output is never pre-roll */
        if (!s_applied_playback) {
            ww_runner_reset(s_runner);   /* no stale model state across turns */
        }
    }
    if (s_ptt_turn != s_applied_ptt_turn) {
        bool turned_off = s_applied_ptt_turn && !s_ptt_turn;
        s_applied_ptt_turn = s_ptt_turn;
        ww_runner_set_suppressed(s_runner, s_applied_playback || s_applied_ptt_turn);
        if (turned_off) {
            voice_ww_ring_clear(&s_pre);
            ww_runner_reset(s_runner);
        }
    }
}

static void snapshot_status(void)
{
    s_stats_snap = voice_wakeword_core_stats(&s_core);
    s_state_snap = (int)voice_wakeword_core_state(&s_core);
    bool ok = ww_runner_ok(s_runner);
    if (ok != s_runner_ok) {
        if (ok) {
            ESP_LOGI(TAG, "runner recovered");
        } else {
            ESP_LOGW(TAG, "runner stopped: not listening until it reloads");
        }
        s_runner_ok = ok;
    }
}

static voice_wakeword_input_t next_input(const int16_t *pcm)
{
    /* One suppression gate for the core: own-voice playback and a
     * physical turn both mean "discard wakes". Runner listening and
     * suppression were applied with the transitions above. */
    voice_wakeword_input_t in = {
        .voiced = voice_wakeword_energy_voiced(pcm, VOICE_AUDIO_CHUNK, VOICE_WAKEWORD_ENERGY_RMS_DEFAULT),
        /* Read and clear at once: a press noted in between must not be lost. */
        .ptt_down = atomic_exchange(&s_pending_down, false),
        .ptt_up = atomic_exchange(&s_pending_up, false),
        .playback = s_applied_playback || s_applied_ptt_turn,
        .enabled = s_applied_enabled,
    };
    in.event = ww_runner_feed(s_runner, pcm, VOICE_AUDIO_CHUNK);
    return in;
}

static void wake_task(void *arg)
{
    (void)arg;
    static voice_ww_chunk_t item;
    for (;;) {
        apply_requests();
        /* A waiting wake ends on the clock too, whether or not audio came
         * meanwhile (a stalled tap, a reply playing): end it and its pre-roll. */
        if (voice_wakeword_core_state(&s_core) == VOICE_WW_ARMED &&
            esp_timer_get_time() - s_armed_us >= (int64_t)CONFIG_VOICE_WAKEWORD_START_TIMEOUT_MS * 1000 &&
            voice_wakeword_core_gap(&s_core, &s_pre)) {
            voice_state_set_caption("%s", "");
            ESP_LOGI(TAG, "wake ignored (no speech followed)");
        }
        /* The timeout keeps requests applied while the tap is dry. */
        if (xStreamBufferReceive(s_tap, &item, ITEM_BYTES, pdMS_TO_TICKS(10)) != ITEM_BYTES) {
            /* Disabled mid-capture with the tap now dry: one silent
             * tick is what closes the synthetic hold. */
            if (!s_applied_enabled && voice_wakeword_core_state(&s_core) != VOICE_WW_IDLE) {
                voice_wakeword_input_t in = { 0 };
                tick(&in);
            } else if (s_up_owed && post_ptt(VOICE_PTT_UP)) {
                s_up_owed = false;   /* the tap is dry, but the release still goes */
            }
            snapshot_status();
            continue;
        }
        if (s_have_seq && item.seq != s_last_seq + 1) {
            /* The voice side dropped chunks while the tap was full: no seed
             * may span the gap or come from before it. */
            ESP_LOGW(TAG, "tap gap: audio dropped before chunk %" PRIu32, item.seq);
            if (voice_wakeword_core_gap(&s_core, &s_pre)) {
                voice_state_set_caption("%s", "");   /* the wake's prompt, as when no speech follows */
            }
            ww_runner_reset(s_runner);   /* nor the model's history */
        }
        s_have_seq = true;
        if (!s_applied_playback && !s_applied_ptt_turn) {
            voice_ww_ring_push(&s_pre, item.pcm, VOICE_AUDIO_CHUNK);
        }
        s_last_seq = item.seq;
        voice_wakeword_input_t in = next_input(item.pcm);
        tick(&in);
        snapshot_status();
    }
}

esp_err_t voice_wakeword_init(QueueHandle_t queue)
{
    if (s_started) {
        return ESP_OK;
    }
    if (VOICE_AUDIO_RATE != 16000) {   /* runner front-end is 16 kHz only */
        ESP_LOGE(TAG, "audio rate %d is not the runner's 16000", VOICE_AUDIO_RATE);
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_queue = queue;
    s_tap = xStreamBufferCreateWithCaps(TAP_CHUNKS * ITEM_BYTES, ITEM_BYTES, VOICE_BIG_CAPS);
    s_hist_slots = heap_caps_malloc(VOICE_WAKEWORD_BACKLOG_CHUNKS * sizeof(*s_hist_slots), VOICE_BIG_CAPS);
    int16_t *pre_storage = heap_caps_malloc(PRE_FRAMES * sizeof(int16_t), VOICE_BIG_CAPS);
    s_snap = heap_caps_malloc(PRE_FRAMES * sizeof(int16_t), VOICE_BIG_CAPS);
    ww_config_t cfg = {
        .sample_rate_hz = VOICE_AUDIO_RATE,
        .vad = WW_VAD_ENERGY,
    };
    s_runner = (s_tap && s_hist_slots && pre_storage && s_snap) ? ww_runner_create(&cfg) : NULL;
    if (!s_runner) {
        if (s_tap) {
            vStreamBufferDeleteWithCaps(s_tap);
            s_tap = NULL;
        }
        free(s_hist_slots);
        s_hist_slots = NULL;
        free(pre_storage);
        free(s_snap);
        s_snap = NULL;
        ESP_LOGE(TAG, "no memory for wake word");
        return ESP_ERR_NO_MEM;
    }
    voice_ww_ring_init(&s_pre, pre_storage, PRE_FRAMES);
    voice_ww_history_init(&s_hist, s_hist_slots, VOICE_WAKEWORD_BACKLOG_CHUNKS);
    voice_wakeword_config_t core_cfg = {
        .start_timeout_chunks = voice_wakeword_ms_to_chunks(CONFIG_VOICE_WAKEWORD_START_TIMEOUT_MS),
        .end_silence_chunks = voice_wakeword_ms_to_chunks(CONFIG_VOICE_WAKEWORD_END_SILENCE_MS),
        .max_capture_chunks = voice_wakeword_ms_to_chunks(CONFIG_VOICE_WAKEWORD_MAX_CAPTURE_MS),
        .energy_endpointing = true,
    };
    voice_wakeword_core_init(&s_core, &core_cfg);
    s_enabled = s_applied_enabled = voice_settings_wakeword_on();
    ww_runner_set_listening(s_runner, s_applied_enabled);
    if (xTaskCreatePinnedToCoreWithCaps(wake_task, "muse_wake", WAKE_TASK_STACK, NULL,
                                        WAKE_TASK_PRIO, NULL, VOICE_AUDIO_CORE,
                                        VOICE_BIG_CAPS) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the wake task");
        ww_runner_destroy(s_runner);
        s_runner = NULL;
        vStreamBufferDeleteWithCaps(s_tap);
        s_tap = NULL;
        voice_ww_history_init(&s_hist, NULL, 0);
        free(s_hist_slots);
        s_hist_slots = NULL;
        free(pre_storage);
        voice_ww_ring_init(&s_pre, NULL, 0);
        free(s_snap);
        s_snap = NULL;
        return ESP_ERR_NO_MEM;   /* s_started stays false: every hook no-ops */
    }
    s_started = true;
    ESP_LOGI(TAG, "wake word ready: runner=%s, listening %s", voice_wakeword_runner_kind(),
             s_enabled ? "on (saved opt-in)" : "off (Settings > Sound or wake.on turns it on)");
    return ESP_OK;
}

void voice_wakeword_status(voice_wakeword_status_t *out)
{
    if (!out) {
        return;
    }
    /* Diagnostic snapshot refreshed by the wake task; individual
     * fields are word-sized and may tear across one refresh. */
    *out = (voice_wakeword_status_t){
        .enabled = voice_wakeword_enabled(),
        .listening = voice_wakeword_listening(),
        .runner = voice_wakeword_runner_kind(),
        .state = s_state_snap,
        .wakes = s_stats_snap.wakes,
        .cancels = s_stats_snap.cancels,
        .submits = s_stats_snap.submits,
        .conversions = s_stats_snap.conversions,
        .suppressed_wakes = s_stats_snap.suppressed_wakes,
        .dropped_frames = s_tap_drops,
    };
}

#endif   /* CONFIG_VOICE_LOCAL_VOICE */
#endif   /* CONFIG_VOICE_WAKEWORD_ENABLE */
