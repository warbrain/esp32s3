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
 * StopWatch with realtime enabled defaults to a held-mic call: hold yellow to
 * talk, release to listen in the same call, blue to end. Release hides the mic
 * meter immediately and keeps at most 120 ms of capture tail for codec lag.
 * Settings > Sound can select voice notes instead. Other boards retain their
 * existing note/tap flow.
 * Notes recorded out of reach are saved to PSRAM on boards with PSRAM.
 * Consumes voice_input_event_t from `queue` and drives voice_state for the UI.
 */
esp_err_t voice_session_start(QueueHandle_t queue);

/* UI-loop state, including startup and teardown. PTT is pinned for the call. */
typedef enum {
    VOICE_VOICE_VIEW_NONE,
    VOICE_VOICE_VIEW_CONNECTING,
    VOICE_VOICE_VIEW_READY,
    VOICE_VOICE_VIEW_LISTENING,
    VOICE_VOICE_VIEW_THINKING,
    VOICE_VOICE_VIEW_WORKING,   /* nothing playing or said, Muse still has a caller turn open */
    VOICE_VOICE_VIEW_SPEAKING,
    VOICE_VOICE_VIEW_ENDING,
} voice_session_view_t;
voice_session_view_t voice_session_call_view(void);
bool voice_session_in_call(void);
bool voice_session_ptt_call(void);
bool voice_session_ptt_enabled(void);   /* next press, not the current call */
const char *voice_session_call_label(void);   /* NULL outside a PTT call */
const char *voice_session_call_hint(void);    /* yellow button, NULL outside PTT */
/* Bounded best effort before software poweroff; suppresses new calls until
 * shutdown is cancelled (only when the board's power-off operation fails). */
void voice_session_shutdown(int wait_ms);
void voice_session_cancel_shutdown(void);

#if CONFIG_VOICE_LOCAL_OTA_ENABLED
/* Pause idle monitoring, auto-listening and PTT for an admitted OTA transfer.
 * A recording or reply already in progress prevents admission. */
bool voice_session_suspend_for_ota(void);
void voice_session_resume_after_ota(void);
#endif

#if CONFIG_VOICE_WAKEWORD_ENABLE
/* Wake word: the next record() starts with this audio (copied,
 * whole 20 ms chunks, at most a second) instead of the push-to-talk
 * pre-roll ring, so a hands-free note includes the wake word itself. */
void voice_session_seed_preroll(const int16_t *pcm, size_t frames);   /* NULL clears */
#endif

/* While on (settings' Sound page), idle mic audio feeds voice_session_monitor_db(). */
void voice_session_set_monitor(bool on);
/* Smoothed mic level in dBFS (fast attack, slow release). */
float voice_session_monitor_db(void);

/* Plays a short chirp at the current volume (when idle). */
void voice_session_request_chirp(void);

/* Runs voice_audio_loopback_test() at the current volume (when idle); results go to the log. */
void voice_session_request_loopback(void);

/* Bench test: decodes and plays a built-in MP3 reply. */
void voice_session_request_mp3test(void);

/* Asleep with nothing to play: codecs off, Wi-Fi dozing. */
bool voice_session_resting(void);

/* Reply audio has drained: use a quiet avatar pose, retaining reply status,
 * captions and progress. False again as soon as more audio plays. */
bool voice_session_reply_waiting(void);

/* Voice notes recorded out of Muse's reach wait to go, the oldest from the
 * last half hour: worth keeping Wi-Fi up for. */
bool voice_session_notes_waiting(void);
