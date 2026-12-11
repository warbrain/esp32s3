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
#include "sdkconfig.h"

#if CONFIG_VOICE_MOTION_GESTURES
/* Input-task only. Returns a lift event; caller owns screen waking. */
bool voice_motion_tick(uint32_t now_ms);
bool voice_motion_active(void);
/* Shared with the input task's sleep wait so its cadence cannot delay reads. */
uint32_t voice_motion_poll_ms(void);
/* Transient playback suppression; never writes the saved speaker setting. */
bool voice_motion_quiet(void);
void voice_motion_status(void);
#else
static inline bool voice_motion_quiet(void) { return false; }
#endif
