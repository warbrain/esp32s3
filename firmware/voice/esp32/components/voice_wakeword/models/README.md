<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Hey Jarvis wake-word model

`hey_jarvis.tflite` is the English v2 int8 microWakeWord model by Kevin
Ahrendt, distributed in the [ESPHome model collection][source]. Its SHA-256
is `21a7976add39ee24ec96c63d96b7aaa18e24d1d9824b963e451da8feb4b78b77`
and its size is 52,272 bytes. See [license](ESPHome-LICENSE) and
[notice](ESPHome-NOTICE).

The [upstream manifest][manifest] uses a 10 ms feature step, a five-score
window, and a cutoff of 0.97. The watch uses 0.95. In an initial USB replay
of one user utterance at 30 different 1 ms frame alignments, the cutoff
change moved detections from 23/30 to 30/30 with identical PCM and weights.
Unity gain with the existing 80 Hz high-pass also triggered at all
30 alignments and avoids clipping from the former fixed 6 dB boost.
Each invocation consumes an int8 `[1, 3, 40]` input in frame-major order, at scale
`0.10196078568696976` and zero point `-128`. Its uint8 `[1, 1]` result
uses scale `1/256` and zero point `0`. The interpreter preserves
streaming state between invocations and resets it when a listening
session restarts.

[source]: https://github.com/esphome/micro-wake-word-models/tree/main/models/v2
[manifest]: https://github.com/esphome/micro-wake-word-models/blob/main/models/v2/hey_jarvis.json
