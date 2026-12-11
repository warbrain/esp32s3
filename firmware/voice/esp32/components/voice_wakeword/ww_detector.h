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

#ifdef __cplusplus
extern "C" {
#endif

#define WW_DETECTOR_WINDOW 5
/* Waveshare 1.75C calibration: floor(0.95 * 255). The model ships with 0.97. */
#define WW_DETECTOR_CUTOFF 242
#define WW_DETECTOR_HOLDOFF_FRAMES 100     /* 10 ms feature frames below cutoff */

typedef struct {
    uint8_t probs[WW_DETECTOR_WINDOW];
    uint8_t head;
    uint8_t last;
    uint8_t holdoff;
    uint16_t sum;
} ww_detector_t;

void ww_detector_reset(ww_detector_t *detector);
/* One tick per feature frame. Push includes the tick for an inference frame. */
void ww_detector_tick(ww_detector_t *detector);
bool ww_detector_push(ww_detector_t *detector, uint8_t probability);

#ifdef __cplusplus
}
#endif
