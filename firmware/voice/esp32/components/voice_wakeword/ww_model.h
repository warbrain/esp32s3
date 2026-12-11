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

/* Hey Jarvis v2 takes int8 [1, 3, 40] in frame-major order and returns
 * uint8 [1, 1]. TFLM resource variables carry its streaming state. */

#define WW_MODEL_FEATURES 40              /* microfrontend channels */
#define WW_MODEL_STRIDE 3                 /* feature frames per inference */
#define WW_MODEL_INPUT_BYTES (WW_MODEL_FEATURES * WW_MODEL_STRIDE)
#define WW_MODEL_INPUT_SCALE 0.10196078568696976f
#define WW_MODEL_INPUT_ZERO_POINT (-128)
#define WW_MODEL_OUTPUT_SCALE (1.0f / 256.0f)
#define WW_MODEL_OUTPUT_ZERO_POINT 0
