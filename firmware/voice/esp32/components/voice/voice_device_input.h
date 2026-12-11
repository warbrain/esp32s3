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
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "sdkconfig.h"

/*
 * Buttons, as the board reports them. The talk button is push-to-talk. On touch
 * boards the aux button puts the screen to sleep; holding it 1.5 s powers off,
 * and two quick presses toggle BLE phone setup. Without touch it opens the
 * two-button menu instead (voice_menu.h), where talk selects. On the
 * StopWatch with live calls, the speaker button (blue) hangs up during a
 * push-to-talk call, or once a press that starts one is queued. Either button
 * wakes from sleep; the talk button's press is also posted, marked `wake`, so
 * holding it on through waking records a note. Waking also retries Wi-Fi at
 * once if it's down. Also runs auto-sleep and refreshes battery status into
 * voice_state. The Watcher's single wheel instead uses a click for sleep/wake,
 * a 300 ms hold for talk, and rotation for reviewing reply pages.
 */

typedef enum {
    VOICE_PTT_DOWN,
    VOICE_PTT_UP,
    VOICE_PTT_END_CALL,   /* StopWatch speaker (blue) press in a call; never a talk-button release */
} voice_ptt_t;

typedef struct {
    voice_ptt_t type;
    bool wake;   /* a press that woke the screen: a tap only wakes */
    uint32_t epoch;   /* a dropped call edge invalidates this and all older gestures */
    uint32_t mark;    /* DOWN: its pending-call mark (voice_input_clear_call_pending), or 0 */
    int64_t at_us;    /* input edge time, before queueing or voice-task delays */
#if CONFIG_VOICE_WAKEWORD_ENABLE
    bool synthetic;   /* posted by the wake word glue, not a finger: an
                       * intentional hold, ended by endpointing, and a real
                       * press during it takes over instead of retriggering */
    uint32_t disables;   /* synthetic: the disable generation at the wake */
#endif
} voice_input_event_t;

/*
 * With CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP: takes the CPU's light-sleep
 * retention memory (about 15 KB of internal RAM on an S3) for good, before
 * Wi-Fi, BLE and the display fragment internal RAM, and turns light sleep on
 * for the rest of the boot behind a power lock that set_cpu_low() lets go of
 * only while resting. If the memory isn't there it logs once and light sleep
 * keeps the CPU powered, as without the option. Call once, early in boot.
 */
void voice_input_power_init(void);

/* Whether the CPU powers down in light sleep (voice_input_power_init() got its memory). */
bool voice_input_cpu_pd(void);

/* PTT events are posted to `queue` (items are voice_input_event_t). */
esp_err_t voice_input_start(QueueHandle_t queue);
/* The voice task has entered the call this DOWN's `mark` started, or dropped
 * or rejected that press. Clears the mark only if no newer press has set its
 * own since. */
void voice_input_clear_call_pending(uint32_t mark);
/* Sticky generation fence: queue overflow invalidates a call without relying
 * on another queued event. Only a fresh DOWN in the new epoch can start one. */
uint32_t voice_input_call_epoch(void);

/* CONFIG_VOICE_VOICE_NOTE_TOGGLE: a toggled note is recording, so the other
 * buttons act as if talk were held (no menu, no sleep). From the voice task. */
void voice_input_note_toggled(bool on);

/*
 * Console '>' lines go to hook first, without the '>'; it returns false for a
 * line that isn't its own. The app sets the SDK token this way
 * (main/sdk_token_console.h). Set it before voice_input_start().
 */
void voice_input_set_console_hook(bool (*hook)(const char *line));

/* LVGL microphone press/release edges; handled by the existing input task. */
void voice_input_touch_talk(bool pressed);

/* VOICE_BTN_* edges, consumed by the existing input task. */
void voice_input_inject(unsigned events);

/* Plays the goodbye animation and powers off (from the input task). */
void voice_input_request_power_off(void);

/* Queues a restart on a dedicated task. End the call and show the restart before rebooting. */
void voice_input_request_restart(void);
