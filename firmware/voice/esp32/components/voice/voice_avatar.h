/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 * http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once
#include "sdkconfig.h"
#include "voice_avatar_render.h"

/* Backend owns immutable pixels. Every acquire, including a decoder's open,
 * must be paired with release after the last strip read. */
typedef struct voice_avatar_image {
    voice_avatar_pixels_t data;
    uint32_t revision;
#if CONFIG_VOICE_AVATAR_ANIMATIONS
    void (*release)(const struct voice_avatar_image *image);
#endif
} voice_avatar_image_t;

void voice_avatar_start(void);
voice_avatar_source_t voice_avatar_source(void);
void voice_avatar_select(voice_avatar_source_t source);
void voice_avatar_refresh(void);
void voice_avatar_clear(void);
const char *voice_avatar_status(void);
const voice_avatar_image_t *voice_avatar_acquire(void);
void voice_avatar_release(const voice_avatar_image_t *image);
void voice_avatar_pairing_changed(void);
/* Changes when saved content is cleared or its account/VM binding changes.
 * Source selection alone does not invalidate content-derived metadata. Zero
 * means no image from the current context has been published yet. */
uint32_t voice_avatar_content_epoch(void);
/* Also used by Apps when avatar support is compiled in: one shared mount. */
bool voice_avatar_files_mount(void);

#if CONFIG_VOICE_AVATAR_ANIMATIONS
bool voice_avatar_files_space(size_t needed);
/* Pairing changes hide all personal surfaces immediately, before worker cleanup. */
bool voice_avatar_personal_allowed(void);
#endif
