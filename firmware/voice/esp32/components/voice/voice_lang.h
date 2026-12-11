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

#include "sdkconfig.h"
#if !CONFIG_VOICE_UI_FREEINK
#include "lvgl.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Translate the screen's English text, including format strings. Local Voice
 * uses the saved language; other builds use CONFIG_VOICE_UI_LANGUAGE.
 * The console and its tools continue to use English.
 */

/* The state label's short, upper-case names ("READY") and the power label's. */
const char *voice_lang_status(const char *en);

/* Captions ("CAN'T REACH MUSE"). */
const char *voice_lang_message(const char *en);

/* The button menu and the pairing card ("Volume", "Pairing code"), and on
 * touch boards the settings pages. */
const char *voice_lang_menu(const char *en);

/* True when text contains CJK on Local Voice, or only supported accented
 * letters on a Portuguese build. These labels keep their original text. */
bool voice_lang_showable(const char *text);

#if !CONFIG_VOICE_UI_FREEINK   /* the LVGL UI's fonts; e-paper draws English only */
/* A Montserrat font LVGL builds in, with the language's letters to fall back
 * on, or `font` itself. */
const lv_font_t *voice_lang_montserrat(const lv_font_t *font);

/* A label's font for its text: `plain` (unscii), or the caption font if the
 * text has accented letters (CONFIG_VOICE_LATIN_FONT). */
const lv_font_t *voice_lang_label_font(const char *text, const lv_font_t *plain);
#endif

#ifdef __cplusplus
}
#endif
