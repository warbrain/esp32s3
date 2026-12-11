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
typedef enum { VOICE_THEME_AUTO, VOICE_THEME_DARK, VOICE_THEME_LIGHT } voice_theme_mode_t;
typedef struct { bool light; uint32_t background; bool original_dark; } voice_theme_palette_t;
voice_theme_palette_t voice_theme_palette(voice_theme_mode_t mode, bool hint_valid, uint32_t hint);
/* Legacy RGB is a stable semantic key. Dark without a hint is byte-for-byte
 * the existing palette. Only UI style colors pass through this function. */
uint32_t voice_theme_map(const voice_theme_palette_t *palette,uint32_t legacy,bool foreground);
uint32_t voice_theme_text_on(const voice_theme_palette_t *palette,uint32_t legacy,uint32_t surface);
float voice_theme_contrast(uint32_t a,uint32_t b);
uint16_t voice_theme_rgb565(uint32_t rgb);
