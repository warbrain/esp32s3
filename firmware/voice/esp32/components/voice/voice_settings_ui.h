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

#include "lvgl.h"
#if CONFIG_VOICE_LOCAL_VOICE
#include "voice_pixel.h"
#endif

/*
 * The settings tile (swipe left from Muse): Wi-Fi, Muse, Bluetooth, Sound,
 * Sleep and Power pages. Runs entirely in the LVGL task; hardware state is
 * polled from the owning modules.
 */

void voice_settings_ui_build(lv_obj_t *tile);

/* Call periodically from the LVGL task; `visible` = settings tile is showing. */
void voice_settings_ui_tick(bool visible);

/* True when a sub-page is open (the tileview must not steal horizontal swipes). */
bool voice_settings_ui_in_subpage(void);

#if CONFIG_VOICE_LOCAL_VOICE
/* Open from the face in the LVGL task. Read active state from any task. */
void voice_settings_ui_open_voice(void);
void voice_settings_ui_set_assistant_reply(const char *text, bool ok);
bool voice_settings_ui_set_assistant_options(const char *json, char *question, size_t capacity);
bool voice_settings_ui_voice_active(void);
/* Draw the local voice page's small avatar in the LVGL task. */
void voice_settings_ui_render_voice_avatar(const voice_pose_t *pose);
#endif

#if LV_USE_SNAPSHOT
/* Bench screenshots: opens a settings page by name ("home", "wifi", "muse",
 * "ble", "sound", "sleep", "battery", "power") on the next tick. */
bool voice_settings_ui_bench_open(const char *name);
#if CONFIG_VOICE_AVATAR_SYNC && CONFIG_VOICE_UI_THEME
/* Bench regression only: queue a click on the current Avatar/Appearance
 * primary row or back button. Executed by the LVGL owner, never the console. */
bool voice_settings_ui_bench_action(const char *action);
#endif
#endif
