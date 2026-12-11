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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"

/*
 * Firmware glue for hands-free wake word detection: the audio
 * tap in voice_session's read loop, the wake task that feeds the runner
 * and ticks the session core, synthetic-PTT posts to the voice_device_input
 * queue, and the runtime opt-in. The pure
 * logic lives in the voice_wakeword component (voice_wakeword.h); this
 * glue lives here, beside voice_session/voice_state, because the voice
 * loop calls *into* it while it needs voice_session's seeding and
 * voice_state's captions, and components cannot require each other.
 *
 * Every entry point is safe to call with the feature compiled out
 * (CONFIG_VOICE_WAKEWORD_ENABLE=n): the inline stubs at the end do
 * nothing and report the runner as "off", so call sites need no
 * conditionals and builds without the feature compile no code for it.
 */

typedef struct {
    bool enabled;
    bool listening;
    const char *runner;
    int state;   /* voice_ww_state_t, kept as int to stay dependency-free */
    uint32_t wakes, cancels, submits, conversions, suppressed_wakes;
    uint32_t dropped_frames;   /* ring overload evidence */
} voice_wakeword_status_t;

#if CONFIG_VOICE_WAKEWORD_ENABLE

/* Once, after voice_session_start. Synthetic events go to `queue` (the
 * voice_device_input queue). Failure only loses wake word; voice still runs. */
esp_err_t voice_wakeword_init(QueueHandle_t queue);

/* Tap hook: one chunk just read by voice_session. Cheap and
 * non-blocking (a ring copy); inference never runs here. */
void voice_wakeword_on_audio(const int16_t *pcm, size_t frames);

/* A physical talk-button press (down=true) or release seen by
 * voice_session, for the preemption rules. Synthetic events are
 * never reported through here. */
void voice_wakeword_note_ptt(bool down);

/* Runtime opt-in: persists via voice_settings. The setters in this
 * header only publish flags; the wake task applies them at its next
 * tick (disabling closes any hands-free capture in progress). */
void voice_wakeword_set_enabled(bool on);
bool voice_wakeword_enabled(void);
/* Whether a hands-free turn whose press carries `disables` may still go:
 * false once listening was turned off after its wake was heard. */
bool voice_wakeword_turn_wanted(uint32_t disables);
/* Enabled, not suppressed by playback, and not resting: what the
 * listening indicator shows. Resting follows voice_wakeword_enabled(). */
bool voice_wakeword_listening(void);

/* Reply audio (or a chirp/test) is playing: wakes are discarded and
 * pre-roll is cleared, so Muse never triggers on its own voice. */
void voice_wakeword_set_playback(bool on);

/* A physical push-to-talk turn is recording: the runner is paused
 * so the speech being recorded cannot wake a second turn.
 * Ending it clears pre-roll and resets the runner, like
 * voice_session's own pre_reset() after a turn. */
void voice_wakeword_set_ptt_turn(bool active);

/* Voice task only, once per hands-free turn, before anything of it goes:
 * the chunks it had already tapped past the seed's end when the wake task
 * seeded the turn (the wake task can trail by up to a tap's worth), oldest
 * first, so the note continues without a gap. Pointers into the glue's
 * copy, valid until the next tap; *count says how many (0 once taken).
 * Returns false if some of them were already overwritten (sustained
 * overload): the note can't be continuous, so the turn must end unsent. */
#define VOICE_WAKEWORD_BACKLOG_CHUNKS 32   /* the 25-chunk tap plus the few read before record(); a power of two */
bool voice_wakeword_take_backlog(const int16_t *chunks[], size_t max, size_t *count);

/* voice_session ended a hands-free turn by itself (its 15 s cap, a failure,
 * or a turn that never started or didn't qualify), not at the glue's own
 * release: the glue closes its capture so the next wake is heard. */
void voice_wakeword_turn_ended(void);

/* "tflm", or "off" (not compiled in): the runner in logs/status. */
const char *voice_wakeword_runner_kind(void);

void voice_wakeword_status(voice_wakeword_status_t *out);

#if CONFIG_VOICE_LOCAL_VOICE
/* The local microphone task calls this only with 20 ms of 16 kHz mono.
 * A NULL block closes the tap and invalidates any queued detection. */
bool voice_wakeword_local_audio(const int16_t *pcm);
#if CONFIG_VOICE_WAKEWORD_DIAGNOSTIC
bool voice_wakeword_sample_command(const char *line);
#endif
#endif

#else   /* !CONFIG_VOICE_WAKEWORD_ENABLE */

static inline esp_err_t voice_wakeword_init(QueueHandle_t queue)
{
    (void)queue;
    return ESP_OK;
}
static inline void voice_wakeword_on_audio(const int16_t *pcm, size_t frames)
{
    (void)pcm;
    (void)frames;
}
static inline void voice_wakeword_note_ptt(bool down) { (void)down; }
static inline void voice_wakeword_set_enabled(bool on) { (void)on; }
static inline bool voice_wakeword_enabled(void) { return false; }
static inline bool voice_wakeword_turn_wanted(uint32_t disables) { (void)disables; return false; }
static inline bool voice_wakeword_listening(void) { return false; }
static inline void voice_wakeword_set_playback(bool on) { (void)on; }
static inline void voice_wakeword_set_ptt_turn(bool active) { (void)active; }
static inline void voice_wakeword_turn_ended(void) {}
static inline const char *voice_wakeword_runner_kind(void) { return "off"; }
static inline void voice_wakeword_status(voice_wakeword_status_t *out)
{
    if (out) {
        *out = (voice_wakeword_status_t){ .runner = "off" };
    }
}

#endif
