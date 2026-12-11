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

#include "voice_ui_mouth.h"
#include "voice_state.h"

/*
 * Procedural pixel-art renderer for the Muse character.
 *
 * Muse is drawn on a coarse VOICE_PX_W x VOICE_PX_H grid with a small palette,
 * ordered dithering and hard outlines, then blown up to the screen with
 * nearest-neighbour blocks so the pixels stay chunky.
 */

#define VOICE_PX_W 64
#define VOICE_PX_H 64

typedef enum {
    VOICE_EXPRESSION_NONE,
    VOICE_EXPRESSION_HAPPY,
    VOICE_EXPRESSION_CALM,
    VOICE_EXPRESSION_SAD,
    VOICE_EXPRESSION_TENSE,
    VOICE_EXPRESSION_SURPRISED,
    VOICE_EXPRESSION_ANGRY,
} voice_expression_t;

typedef struct {
    voice_mode_t mode;
    float t;         /* seconds since boot */
    float mode_t;    /* seconds in current mode */
    float level;     /* 0..1 live audio level */
    float happy;     /* 0..1 pet reaction */
    float working;   /* 0 or 1 in THINKING: a call's Muse is busy on work it was asked
                      * for, nothing playing. A renderer that ignores it shows THINKING. */
    voice_expression_t expression; /* Emotion changes the face independently of mode. */
    uint32_t voice_accent; /* Local Voice eye motif, with a 0xRRGGBB state accent. */
    voice_mouth_pose_t mouth_pose; /* Articulation from the active PCM source. */
} voice_pose_t;

/* Accent colour of a mode (for the surrounding UI), as 0xRRGGBB. */
uint32_t voice_pixel_accent(voice_mode_t mode);

/* Optional: the accent of the working pose (pose->working), as 0xRRGGBB, so
 * the UI around the avatar matches it. 0, or a renderer without it (the UI
 * links a weak default), keeps THINKING's accent. */
uint32_t voice_pixel_working_accent(void);

/* Render one frame into Muse's own VOICE_PX_W x VOICE_PX_H grid. */
void voice_pixel_render(const voice_pose_t *pose);

/* Optional fast path for dirty detection. Write one row of unshaded RGB565
 * cells and return true. Older custom renderers can use the scaled fallback. */
bool voice_pixel_cell_row(uint16_t *dst, int row);

/* Size (square, in screen pixels) voice_pixel_scale() blows the grid up to. */
void voice_pixel_set_size(int px);

/*
 * Write screen pixels [x0, x1] x [y0, y1] of the blown-up frame as RGB565,
 * stride_px apart. Cheap enough to call per display strip, so the full-size
 * image never has to exist in RAM.
 */
void voice_pixel_scale(uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1);

/* Optional local Voice portrait. A nonzero revision identifies the visible
 * pose and palette. Render at either the main image size or an independent
 * settings canvas size without modifying the active image decoder. */
uint32_t voice_pixel_voice_revision(void);
void voice_pixel_voice_scale(uint16_t *dst, int stride_px, int size, int x0, int x1, int y0, int y1);

typedef struct {
    int x1, y1, x2, y2;
} voice_pixel_damage_t;

/* Inclusive pixel bounds for a localized change since previous_revision.
 * False means the caller must use its regular repaint. */
bool voice_pixel_voice_damage(uint32_t previous_revision, int size, voice_pixel_damage_t *damage);

/* Optional theme hook. The bundled renderer recolors only its backdrop. */
void voice_pixel_set_background(uint32_t rgb);
