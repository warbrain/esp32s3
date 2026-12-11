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

# Offline wake word

The watch listens for "Hey, Jarvis!" on the watch face when both Wake word
and voice detection are enabled. A detection wakes the display and arms
dictation for the next speech. The audio before detection is processed on
the watch. Voice still handles transcription over the selected BLE or
Wi-Fi QUIC connection.

Build the Waveshare 1.75C image with
`tools/build-agent.ps1 -Target VoiceFirmware -FirmwareWakeWord` or
`bash tools/build-firmware-wsl.sh gcc-o2 wake-word`. The feature needs PSRAM and
the LVGL UI. Enable listening in Settings > Sound > Wake word. The setting
is retained in NVS. While listening, the microphone stays powered with the
display off.

The ESPHome v2 model runs in TensorFlow Lite Micro with ESP-NN. The
microfrontend creates 40 features every 10 ms from 16 kHz mono audio, and
the runner consumes three feature frames per inference. See the
[model card](models/README.md) for the exact weights and cutoff.

On USB, `>wake` prints the engine and counters. The telemetry collector
keeps the model identifier, input levels, peak model score, queue gaps,
dropped samples and detection events. The detection threshold applies
to the five-score window. The telemetry peak is a single score.

For an end-to-end check, turn off readout, place focus in an empty editor,
and turn off the display from the watch face. Say "Hey, Jarvis!", then speak
after the display lights. Check the wake, capture and final delivery events
on the same run. Repeat in silence and with ordinary speech to check for
unintended wakes.

