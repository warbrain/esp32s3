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

#include "ww_detector.h"

#include <string.h>

void ww_detector_reset(ww_detector_t *detector)
{
    memset(detector, 0, sizeof(*detector));
    detector->holdoff = WW_DETECTOR_HOLDOFF_FRAMES;
}

void ww_detector_tick(ww_detector_t *detector)
{
    if (detector->holdoff > 0 && detector->last < WW_DETECTOR_CUTOFF) {
        detector->holdoff--;
    }
}

bool ww_detector_push(ww_detector_t *detector, uint8_t probability)
{
    detector->last = probability;
    ww_detector_tick(detector);
    detector->sum -= detector->probs[detector->head];
    detector->sum += probability;
    detector->probs[detector->head] = probability;
    detector->head = (detector->head + 1) % WW_DETECTOR_WINDOW;
    if (detector->holdoff == 0 && detector->sum > WW_DETECTOR_CUTOFF * WW_DETECTOR_WINDOW) {
        ww_detector_reset(detector);
        return true;
    }
    return false;
}
