# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Wake word session, audio handoff and production Hey Jarvis runner regressions."""

import concurrent.futures
import hashlib
import json
import os
import re
import shlex
import struct
import subprocess
import tempfile
import unittest
from collections import deque
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WW = ROOT / 'components/voice_wakeword'
SANITIZE = ['-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
ENV = {**os.environ,
       'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
       'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}

IDLE, ARMED, CAPTURING, CAPTURING_PTT = 0, 1, 2, 3
POST_DOWN, POST_UP, CANCELLED, SUBMITTED, CONVERTED = 1, 2, 4, 8, 16
NONE, WAKE, SPEECH_START, SPEECH_END = 0, 1, 2, 3
EV = {'.': NONE, 'W': WAKE, 's': SPEECH_START, 'e': SPEECH_END}


def model(ticks, start, end, cap, energy):
    """State machine restated: wake arms only; speech opens the turn (POST_DOWN);
    T_start cancels with nothing posted; trailing silence or the hard cap
    posts up; playback discards wakes; a real press cancels arming and
    converts a capture, whose own release then ends it."""
    start, end, cap = max(1, start), max(1, end), max(1, cap)   # init clamp
    state, armed, capture, silence = IDLE, 0, 0, 0
    stats = [0, 0, 0, 0, 0]   # wakes, cancels, submits, conversions, suppressed
    trace = []
    for ev_ch, voiced, down, up, playback, enabled in ticks:
        if ev_ch == 'A':
            # The glue could not post the press: back to idle, a cancel.
            if state != IDLE:
                stats[1] += 1
            state, armed, capture, silence = IDLE, 0, 0, 0
            trace.append((state, 0))
            continue
        ev = EV[ev_ch] if enabled else NONE   # harness: listening == enabled
        act = 0
        if not enabled:
            if state == CAPTURING:   # a hands-free note is dropped, not sent
                act = POST_UP | CANCELLED
                stats[1] += 1
            elif state == ARMED:
                act = CANCELLED
                stats[1] += 1
            elif state == CAPTURING_PTT:
                act = SUBMITTED
                stats[2] += 1
            state, armed, capture, silence = IDLE, 0, 0, 0
            trace.append((state, act))
            continue
        if down:
            # A real press wins over playback suppression: it cancels
            # arming or converts a capture even on a suppressed tick. A
            # release noted in the same tick ends the button's capture.
            if state == ARMED:
                state, act = IDLE, CANCELLED
                stats[1] += 1
            elif state == CAPTURING:
                stats[3] += 1
                if up:
                    state, act = IDLE, CONVERTED | SUBMITTED
                    stats[2] += 1
                else:
                    state, act = CAPTURING_PTT, CONVERTED
            elif state == CAPTURING_PTT and up:
                state, act = IDLE, SUBMITTED
                stats[2] += 1
            trace.append((state, act))
            continue
        if state == CAPTURING_PTT:
            # The release also wins over suppression, or a converted
            # capture could outlive the button turn that took it over.
            capture += 1
            if up or capture >= cap:
                state, act = IDLE, SUBMITTED
                stats[2] += 1
            trace.append((state, act))
            continue
        if playback:
            if ev == WAKE:
                stats[4] += 1
            if state == ARMED:   # a reply (or button turn) ends a waiting wake
                state, act = IDLE, CANCELLED
                stats[1] += 1
            trace.append((state, act))
            continue
        if state == IDLE:
            if ev == WAKE:
                state, armed = ARMED, 0
                stats[0] += 1
        elif state == ARMED:
            if ev == SPEECH_START or (energy and voiced):
                state, capture, silence, act = CAPTURING, 0, 0, POST_DOWN
            else:
                armed += 1
                if armed >= start:
                    state, act = IDLE, CANCELLED
                    stats[1] += 1
        elif state == CAPTURING:
            capture += 1
            silence = 0 if ev == SPEECH_START or (energy and voiced) else silence + 1
            if ev == SPEECH_END or (energy and silence >= end) or capture >= cap:
                state, act = IDLE, POST_UP | SUBMITTED
                stats[2] += 1
        trace.append((state, act))
    return trace, stats


def tick(ev='.', voiced=0, down=0, up=0, playback=0, enabled=1):
    return (ev, voiced, down, up, playback, enabled)


class WakeWordCore(unittest.TestCase):
    START, END, CAP = 5, 3, 10

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binary = Path(cls.tmp.name) / 'voice_wakeword_harness'
        cc = shlex.split(os.environ.get('CC', 'cc'))
        result = subprocess.run(
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *SANITIZE,
             '-include', str(ROOT / 'tests/host_compat.h'),
             '-I', str(WW / 'include'), '-I', str(ROOT / 'tests'),
             str(ROOT / 'tests/voice_wakeword_harness.c'),
             str(WW / 'voice_wakeword_core.c'),
             '-o', str(cls.binary)],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_core(self, ticks, energy=1, start=None, end=None, cap=None):
        start = self.START if start is None else start
        end = self.END if end is None else end
        cap = self.CAP if cap is None else cap
        data = ''.join(f'{e}{v}{d}{u}{p}{n}\n' for e, v, d, u, p, n in ticks)
        ran = subprocess.run([str(self.binary), 'core', str(start), str(end),
                              str(cap), str(energy)],
                             input=data.encode(), capture_output=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr.decode(errors='replace'))
        self.assertEqual(ran.stderr, b'')
        lines = ran.stdout.decode().splitlines()
        trace = [tuple(map(int, line.split())) for line in lines[:-1]]
        stats = list(map(int, lines[-1].split()[1:]))
        want_trace, want_stats = model(ticks, start, end, cap, energy)
        self.assertEqual(trace, want_trace)
        self.assertEqual(stats, want_stats)
        return trace

    def test_false_trigger_cancels_without_opening_a_turn(self):
        trace = self.run_core([tick('W')] + [tick()] * 8)
        # No POST_DOWN on wake, and a cancel posts nothing at all.
        self.assertFalse(any(a & POST_DOWN for _, a in trace))
        self.assertFalse(any(a & POST_UP for _, a in trace))
        self.assertIn(CANCELLED, [a for _, a in trace])

    def test_wake_then_speech_events_open_and_close(self):
        trace = self.run_core([tick('W'), tick('s'), tick(), tick('e'), tick()], energy=0)
        self.assertEqual([a for _, a in trace if a], [POST_DOWN, POST_UP | SUBMITTED])

    def test_energy_endpointing_without_runner_events(self):
        ticks = [tick('W'), tick(voiced=1)] + [tick()] * (self.END + 1)
        trace = self.run_core(ticks, energy=1)
        self.assertEqual([a for _, a in trace if a], [POST_DOWN, POST_UP | SUBMITTED])

    def test_zero_silence_config_clamps_to_one_chunk(self):
        # end=0 must not submit a voiced capture on its first tick:
        # core_init clamps every chunk count to at least 1.
        ticks = [tick('W'), tick(voiced=1), tick(voiced=1), tick()]
        trace = self.run_core(ticks, energy=1, end=0)
        self.assertEqual(trace[2], (CAPTURING, 0))
        self.assertEqual(trace[3][1], POST_UP | SUBMITTED)

    def test_hard_cap_ends_capture_without_endpointing(self):
        ticks = [tick('W'), tick('s')] + [tick('s')] * (self.CAP + 2)
        trace = self.run_core(ticks, energy=0)
        self.assertEqual(trace[1 + self.CAP][1], POST_UP | SUBMITTED)

    def test_playback_suppresses_wake(self):
        trace = self.run_core([tick('W', playback=1), tick('s'), tick()])
        self.assertEqual(trace[0], (IDLE, 0))

    def test_playback_ends_a_waiting_wake_for_good(self):
        # Regression: ARMED used to survive playback with its start timer
        # paused, so a wake just before a late reply opened a note on the
        # first loud chunk after the reply, however long it was.
        ticks = [tick('W'), tick()] + [tick(playback=1)] * 200 + [tick(voiced=1)] * 3
        trace = self.run_core(ticks)
        self.assertEqual(trace[2], (IDLE, CANCELLED))
        self.assertFalse(any(a & POST_DOWN for _, a in trace))

    def test_real_press_cancels_arming_and_converts_capture(self):
        armed = self.run_core([tick('W'), tick(down=1), tick('s')])
        self.assertEqual(armed[1][1], CANCELLED)
        ticks = [tick('W'), tick('s'), tick(down=1), tick(), tick(up=1)]
        trace = self.run_core(ticks, energy=0)
        # The physical release ends it: SUBMITTED alone, no synthetic POST_UP.
        self.assertEqual(trace[-1][1], SUBMITTED)
        self.assertFalse(any(a & POST_UP for _, a in trace))

    def test_press_and_release_in_one_tick_end_the_capture(self):
        # Regression: the release used to be lost with the press, leaving
        # CAPTURING_PTT (and every wake ignored) until the hard cap.
        ticks = [tick('W'), tick('s'), tick(down=1, up=1), tick('W'), tick('s')]
        trace = self.run_core(ticks, energy=0)
        self.assertEqual(trace[2], (IDLE, CONVERTED | SUBMITTED))
        self.assertEqual(trace[4], (CAPTURING, POST_DOWN))   # wakes work again
        converted = [tick('W'), tick('s'), tick(down=1), tick(down=1, up=1)]
        trace = self.run_core(converted, energy=0)
        self.assertEqual(trace[3], (IDLE, SUBMITTED))

    def test_abort_drops_a_capture_whose_press_never_went(self):
        ticks = [tick('W'), tick('s'), tick('A'), tick(), tick(), tick(), tick()]
        trace = self.run_core(ticks, energy=0)
        self.assertEqual(trace[2], (IDLE, 0))
        # Nothing posts afterwards: no stray release for a turn that never opened.
        self.assertFalse(any(a & POST_UP for _, a in trace))

    def test_press_during_playback_cancels_arming(self):
        # Regression: the glue reports a physical PTT turn through the
        # same suppression gate as playback, so the cancel press can
        # arrive on a suppressed tick. It must still cancel; otherwise
        # the stale ARMED opens a synthetic turn on the next voiced
        # chunk after the button turn ends.
        ticks = [tick('W'), tick(down=1, playback=1), tick(voiced=1)]
        trace = self.run_core(ticks)
        self.assertEqual(trace[1], (IDLE, CANCELLED))
        self.assertFalse(any(a & POST_DOWN for _, a in trace))

    def test_release_during_playback_ends_converted_capture(self):
        ticks = [tick('W'), tick('s'), tick(down=1), tick(up=1, playback=1)]
        trace = self.run_core(ticks, energy=0)
        self.assertEqual(trace[-1], (IDLE, SUBMITTED))

    def test_disable_closes_an_open_capture_and_cancels_arming(self):
        ticks = [tick('W'), tick('s'), tick(), tick(enabled=0), tick('W', enabled=0)]
        trace = self.run_core(ticks, energy=0)
        # Turning listening off cancels the hands-free note: never submitted.
        self.assertEqual(trace[3][1], POST_UP | CANCELLED)
        self.assertEqual(trace[4], (IDLE, 0))
        armed = self.run_core([tick('W'), tick(enabled=0)])
        self.assertEqual(armed[1][1], CANCELLED)

    def run_ring(self, cap, chunk, pushes, pops):
        ran = subprocess.run([str(self.binary), 'ring', str(cap), str(chunk),
                              str(pushes), str(pops)], capture_output=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr.decode(errors='replace'))
        self.assertEqual(ran.stderr, b'')
        popped_line, snap_line, drops_line = ran.stdout.decode().splitlines()
        # deque model of the ring: overflow drops the oldest frames, counted.
        held, drops, nxt = deque(), 0, 0
        for _ in range(pushes):
            for _ in range(chunk):
                if len(held) == cap:
                    held.popleft()
                    drops += 1
                held.append(nxt)
                nxt += 1
        popped = []
        for _ in range(pops):
            for _ in range(chunk):
                if held:
                    popped.append(held.popleft())
        got_popped = [int(x) for x in popped_line.split()[1:] if x != '-']
        got_snap = [int(x) for x in snap_line.split()[1:]]
        self.assertEqual(got_popped, popped)
        self.assertEqual(got_snap, list(held))
        self.assertEqual(drops_line.split(), ['drops', str(drops), 'fill', str(len(held))])

    def test_ring_drops_oldest_and_snapshots_in_order(self):
        self.run_ring(cap=8, chunk=4, pushes=1, pops=0)      # partial fill
        self.run_ring(cap=8, chunk=4, pushes=3, pops=1)      # overflow by a chunk
        self.run_ring(cap=10, chunk=4, pushes=4, pops=2)     # unaligned wrap
        self.run_ring(cap=320 * 25, chunk=320, pushes=30, pops=5)   # handoff ring size
        self.run_ring(cap=4, chunk=4, pushes=1, pops=3)      # pop past empty

    def run_energy(self, samples, threshold):
        ran = subprocess.run([str(self.binary), 'energy', str(threshold)],
                             input=(' '.join(map(str, samples))).encode(),
                             capture_output=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr.decode(errors='replace'))
        want = bool(samples) and sum(s * s for s in samples) >= threshold * threshold * len(samples)
        self.assertEqual(int(ran.stdout.decode().strip()), int(want))

    def test_energy_voiced_is_a_mean_square_check(self):
        self.run_energy([], 512)
        self.run_energy([0] * 320, 512)
        self.run_energy([511] * 320, 512)
        self.run_energy([512] * 320, 512)     # exactly at the threshold: voiced
        self.run_energy([-4000] * 320, 512)
        self.run_energy([100] * 319 + [9000], 512)   # one loud sample is not speech energy


def between(source, start, end):
    at = source.index(start)
    return source[at:source.index(end, at)]


class WakeWordFirmwareContract(unittest.TestCase):
    """The firmware wiring that only exists as source relationships:
    commands advertised exactly where they are dispatched under the
    same option, the tap inside both read loops, and the opt-in
    defaulting off. Behaviour is the other classes' job."""

    def test_tflm_runner_and_jarvis_asset_build_together(self):
        cmake = (WW / 'CMakeLists.txt').read_text()
        self.assertIn('ww_runner_tflm.cpp', cmake)
        self.assertIn('models/hey_jarvis.tflite', cmake)
        self.assertNotIn('executorch_add_backend', cmake)
        manifest = (WW / 'idf_component.yml').read_text()
        self.assertIn('espressif/esp-tflite-micro', manifest)

    def test_shipped_jarvis_weights_match_the_manifest(self):
        models = WW / 'models'
        manifest = json.loads((models / 'hey_jarvis.json').read_text())
        self.assertEqual(manifest['wake_word'], 'Hey Jarvis')
        self.assertEqual(manifest['type'], 'micro')
        self.assertEqual(manifest['version'], 2)
        self.assertEqual(manifest['trained_languages'], ['en'])
        self.assertEqual(manifest['model'], 'hey_jarvis.tflite')
        micro = manifest['micro']
        self.assertEqual(micro['feature_step_size'], 10)
        self.assertEqual(micro['sliding_window_size'], 5)
        self.assertEqual(micro['probability_cutoff'], 0.97)
        self.assertEqual(micro['tensor_arena_size'], 22860)
        model = (models / manifest['model']).read_bytes()
        self.assertEqual(model[4:8], b'TFL3')
        self.assertEqual(hashlib.sha256(model).hexdigest(),
                         '21a7976add39ee24ec96c63d96b7aaa18e24d1d9824b963e451da8feb4b78b77')
        self.assertTrue((models / 'ESPHome-LICENSE').is_file())
        self.assertTrue((models / 'ESPHome-NOTICE').is_file())

    def test_frontend_uses_micro_wake_word_feature_parameters(self):
        frontend = (WW / 'ww_frontend.c').read_text()
        for setting in ('window.size_ms = 30', 'window.step_size_ms = 10',
                        'lower_band_limit = 125.0f', 'upper_band_limit = 7500.0f',
                        'smoothing_bits = 10', 'strength = 0.95f', 'offset = 80.0f',
                        'gain_bits = 21', 'scale_shift = 6'):
            self.assertIn(setting, frontend)

    def test_remote_link_can_only_turn_keyword_listening_off(self):
        # Keep activation of keyword listening in local settings.
        noise = (ROOT / 'main/noise_control.cpp').read_text()
        block = between(noise, '#if CONFIG_VOICE_WAKEWORD_ENABLE', '#endif')
        self.assertIn('add_command(commands, "wakeword.disable"', block)
        self.assertEqual(block.count('add_command('), 1)
        app = (ROOT / 'main/app.c').read_text()
        dispatch = between(app, 'static cJSON *on_ws_command(', 'unsupported command')
        block = between(dispatch, '#if CONFIG_VOICE_WAKEWORD_ENABLE', '#endif')
        self.assertIn('"wakeword.disable"', block)
        self.assertEqual(block.count('strcmp(command,'), 1)
        for name in ('enable_wakeword', 'disable_wakeword', 'wakeword.enable'):
            self.assertNotIn(name, noise)
            self.assertNotIn(name, app)
        # The only call from the Link side sets it off.
        main_calls = [line.strip() for path in (ROOT / 'main').glob('*.c*')
                      for line in path.read_text().splitlines()
                      if 'voice_wakeword_set_enabled(' in line]
        self.assertEqual(main_calls, ['voice_wakeword_set_enabled(false);'])

    def test_feature_off_builds_allocate_no_seed(self):
        # The one-second seed is only used by wake word turns: a build
        # without the feature (no-PSRAM boards included) must not pay
        # 32 KB of internal RAM for it.
        voice = (ROOT / 'components/voice/voice_session.c').read_text()
        start = between(voice, 'esp_err_t voice_session_start(', '\n}\n')
        gated = between(start, '#if CONFIG_VOICE_WAKEWORD_ENABLE', '#endif')
        self.assertIn('s_seed = heap_caps_malloc(', gated)
        self.assertEqual(voice.count('s_seed = heap_caps_malloc('), 1)
        kconfig = (WW / 'Kconfig').read_text()
        enable = between(kconfig, 'config VOICE_WAKEWORD_ENABLE', 'config VOICE_WAKEWORD_START_TIMEOUT_MS')
        self.assertIn('depends on SPIRAM', enable)

    def test_feature_off_builds_compile_no_wake_word_code(self):
        # Builds without the feature must not change: the glue isn't
        # compiled, its hooks are inline no-ops, and every wake word line in
        # shared files is behind the option.
        cmake = (ROOT / 'components/voice/CMakeLists.txt').read_text()
        self.assertIn('if(CONFIG_VOICE_WAKEWORD_ENABLE)\n        # Wake word tap and task', cmake)
        header = (ROOT / 'components/voice/voice_wakeword_glue.h').read_text()
        stubs = header[header.index('#else   /* !CONFIG_VOICE_WAKEWORD_ENABLE */'):]
        self.assertIn('static inline void voice_wakeword_on_audio(', stubs)
        self.assertNotIn('!CONFIG_VOICE_WAKEWORD_ENABLE', (ROOT / 'components/voice/voice_wakeword_glue.c').read_text())
        self.assertNotIn('voice_wakeword', (ROOT / 'components/voice/voice_app.c').read_text())
        main_yml = (ROOT / 'main/idf_component.yml').read_text()
        self.assertNotIn('esp-tflite-micro', main_yml)
        manifest = (WW / 'idf_component.yml').read_text()
        self.assertIn('espressif/esp-tflite-micro', manifest)
        self.assertIn('$CONFIG{VOICE_WAKEWORD', manifest)

    def test_wakeword_overlay_is_committed_and_wired(self):
        # Wake word builds come from a committed overlay, not local
        # sdkconfig fragments, and board.sh builds it in its own dir.
        overlay = (ROOT / 'devices/sdkconfig.voice-wakeword').read_text()
        self.assertIn('CONFIG_VOICE_WAKEWORD_ENABLE=y', overlay)
        self.assertIn('CONFIG_HOMEHUB_SETUP_TASKS_IN_PSRAM=y', overlay)
        self.assertIn('CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512', overlay)
        board = (ROOT / 'tools/voice/board.sh').read_text()
        self.assertIn('B=$B-wakeword; defaults="$defaults;devices/sdkconfig.voice-wakeword"', board)

    def test_option_needs_psram_and_the_lvgl_ui(self):
        # The audio buffers (~133 KB) only fit in PSRAM, and only the LVGL UI
        # has the controls and the listening indicator.
        kconfig = (WW / 'Kconfig').read_text()
        enable = between(kconfig, 'config VOICE_WAKEWORD_ENABLE', 'config VOICE_WAKEWORD_START_TIMEOUT_MS')
        self.assertIn('depends on SPIRAM && !VOICE_UI_FREEINK', enable)

    def test_serial_keys_and_off_by_default(self):
        input_c = (ROOT / 'components/voice/voice_device_input.c').read_text()
        for key in ('"wake"', '"wake.on"', '"wake.off"'):
            self.assertIn(key, input_c)
        # No bench triggers: only the model can start a turn.
        for key in ('"wake=1"', '"wake.test=1"', 'bench_trigger'):
            self.assertNotIn(key, input_c)
        # The toggle must compare the whole key: an index check here once
        # made "wake.on" turn listening off (caught on the BOX-3).
        self.assertIn('voice_wakeword_set_enabled(!strcmp(line, "wake.on"))', input_c)
        kconfig = (WW / 'Kconfig').read_text()
        enable = between(kconfig, 'config VOICE_WAKEWORD_ENABLE', 'config VOICE_WAKEWORD_START_TIMEOUT_MS')
        self.assertIn('default n', enable)
        settings = (ROOT / 'components/voice/voice_settings.c').read_text()
        self.assertIn('"ww_on"', settings)   # the persisted opt-in


DETECTOR_HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ww_detector.h"

/* stdin: tick, reset or one probability byte. stdout: 0-based ticks that fire. */
int main(void) {
    ww_detector_t detector;
    ww_detector_reset(&detector);
    printf("%d %d %d\n", WW_DETECTOR_CUTOFF, WW_DETECTOR_WINDOW, WW_DETECTOR_HOLDOFF_FRAMES);
    char line[64];
    int tick = 0;
    while (fgets(line, sizeof line, stdin)) {
        if (!strncmp(line, "reset", 5)) {
            ww_detector_reset(&detector);
            continue;
        }
        if (!strncmp(line, "tick", 4)) {
            ww_detector_tick(&detector);
        } else if (ww_detector_push(&detector, (uint8_t)strtoul(line, NULL, 10))) {
            printf("%d\n", tick);
        }
        ++tick;
    }
    return 0;
}
"""


class WakeWordDetector(unittest.TestCase):
    """Check whole-byte inference decisions and the holdoff between detections."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        harness = Path(cls.tmp.name) / 'detector.c'
        harness.write_text(DETECTOR_HARNESS)
        cls.binary = Path(cls.tmp.name) / 'detector'
        cc = shlex.split(os.environ.get('CC', 'cc'))
        subprocess.run(
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *SANITIZE,
             '-I', str(WW), str(harness), str(WW / 'ww_detector.c'), '-o', str(cls.binary)],
            check=True)

    def run_detector(self, frames):
        ran = subprocess.run([str(self.binary)], input='\n'.join(map(str, frames)) + '\n',
                             capture_output=True, text=True, check=True, env=ENV)
        header, *events = ran.stdout.splitlines()
        return tuple(map(int, header.split())), list(map(int, events))

    def test_deployment_cutoff_and_upstream_window(self):
        micro = json.loads((WW / 'models/hey_jarvis.json').read_text())['micro']
        header, _ = self.run_detector([])
        self.assertEqual(header, (242, micro['sliding_window_size'], 100))

    def test_deployment_cutoff_boundary_is_strict(self):
        ready = ['tick'] * 100
        self.assertEqual(self.run_detector(ready + [255] * 4)[1], [])
        self.assertEqual(self.run_detector(ready + [242] * 4 + [241])[1], [])
        self.assertEqual(self.run_detector(ready + [242] * 10)[1], [])
        self.assertEqual(self.run_detector(ready + [242] * 4 + [243])[1], [104])

    def test_holdoff_counts_low_score_feature_frames(self):
        # A high score also holds off non-inference ticks until a low score arrives.
        self.assertEqual(self.run_detector([255] + ['tick'] * 130 + [255] * 5)[1], [])
        ready = ['tick'] * 100 + [255] * 5
        self.assertEqual(self.run_detector(ready + [1] + ['tick'] * 98 + [255] * 5)[1], [104])
        self.assertEqual(self.run_detector(ready + [1] + ['tick'] * 99 + [255] * 5)[1], [104, 209])

    def test_reset_discards_a_partial_detection(self):
        frames = ['tick'] * 100 + [255] * 4 + ['reset'] + ['tick'] * 100
        self.assertEqual(self.run_detector(frames + [255] * 4)[1], [])
        self.assertEqual(self.run_detector(frames + [255] * 5)[1], [208])


def wake_word_deps():
    """Find the same TFLM and microfrontend components used by firmware."""
    names = ('espressif__esp-tflite-micro', 'esphome__esp-micro-speech-features')
    for base in (os.environ.get('VOICE_WAKEWORD_DEPS'), ROOT / 'managed_components'):
        if base:
            paths = tuple(Path(base) / name for name in names)
            if all((path / 'idf_component.yml').is_file() for path in paths):
                return paths
    return None


RUNNER_HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ww_runner.h"

static unsigned scores;
static void on_score(void *ctx, float p) {
    (void)ctx;
    printf("%02x", (unsigned)(p * 255.0f + 0.5f));
    ++scores;
}

static unsigned feed(ww_runner_t *runner, const int16_t *pcm, size_t samples, size_t chunk) {
    unsigned wakes = 0;
    for (size_t offset = 0; offset < samples; offset += chunk) {
        const size_t count = samples - offset < chunk ? samples - offset : chunk;
        wakes += ww_runner_feed(runner, pcm + offset, count) == WW_EVENT_WAKE;
    }
    return wakes;
}

int main(int argc, char **argv) {
    if (argc != 4) return 1;
    FILE *input = fopen(argv[2], "rb");
    if (!input || fseek(input, 0, SEEK_END) != 0) return 2;
    const long bytes = ftell(input);
    if (bytes < 2 || bytes % 2 || fseek(input, 0, SEEK_SET) != 0) return 2;
    int16_t *pcm = malloc((size_t)bytes);
    const size_t samples = (size_t)bytes / sizeof(*pcm);
    if (!pcm || fread(pcm, sizeof(*pcm), samples, input) != samples) return 2;
    fclose(input);
    const size_t chunk = strtoul(argv[3], NULL, 10);
    if (!chunk) return 2;

    ww_runner_t *runner = ww_runner_create(NULL);
    if (!runner || !ww_runner_ok(runner)) return 3;
    ww_runner_set_score_hook(runner, on_score, NULL);
    if (!strcmp(argv[1], "reset")) {
        feed(runner, pcm, samples / 2, chunk);
        putchar('\n');
        scores = 0;
        ww_runner_reset(runner);
    } else if (!strcmp(argv[1], "gates")) {
        ww_runner_set_listening(runner, false);
        const unsigned disabled = feed(runner, pcm, samples, chunk);
        ww_runner_set_listening(runner, true);
        ww_runner_set_suppressed(runner, true);
        const unsigned suppressed = feed(runner, pcm, samples, chunk);
        printf("muted %u %u\n", scores, disabled + suppressed);
        ww_runner_set_suppressed(runner, false);
    }

    const unsigned wakes = feed(runner, pcm, samples, chunk);
    printf("\ncount %u wakes %u ok %d\n", scores, wakes, ww_runner_ok(runner));
    ww_runner_destroy(runner);
    free(pcm);
    return 0;
}
"""


class WakeWordRunner(unittest.TestCase):
    """Run production frontend, TFLM reference kernels and detector on the host."""

    @classmethod
    def setUpClass(cls):
        deps = wake_word_deps()
        if deps is None:
            raise unittest.SkipTest('configure the wake word build or set VOICE_WAKEWORD_DEPS')
        tflm, frontend = deps
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        tmp = Path(cls.tmp.name)
        cc = shlex.split(os.environ.get('CC', 'cc'))
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        micro = tflm / 'tensorflow/lite/micro'
        kernels = micro / 'kernels'
        cmake = (tflm / 'CMakeLists.txt').read_text()
        core = re.findall(r'"\$\{tfmicro_dir\}/([^"]+\.cc)"',
                          between(cmake, 'set(srcs_micro', 'list(REMOVE_ITEM srcs_micro'))
        # Use the generic kernels on the host. Device ESP-NN is verified by the firmware build.
        ops = ('assign_variable call_once concatenation conv conv_common depthwise_conv '
               'depthwise_conv_common fully_connected fully_connected_common kernel_util '
               'logistic logistic_common quantize quantize_common read_variable reshape '
               'reshape_common strided_slice strided_slice_common var_handle')
        sources = [micro / name for name in core]
        sources += [kernels / (name + '.cc') for name in ops.split()]
        sources += sorted((kernels / 'internal').glob('*.cc'))
        sources += sorted((micro / 'arena_allocator').glob('*.cc'))
        sources += sorted((micro / 'memory_planner').glob('*.cc'))
        tflm_flags = ['-DTF_LITE_STATIC_MEMORY', '-DTF_LITE_DISABLE_X86_NEON',
                      '-DFLATBUFFERS_LOCALE_INDEPENDENT=0', '-DFLATBUFFERS_PREFER_PRINTF=1',
                      '-isystem', str(tflm), '-isystem', str(tflm / 'third_party/flatbuffers/include')]
        frontend_flags = ['-I', str(frontend / 'include'), '-I', str(frontend / 'src')]
        app_flags = ['-I', str(WW), '-I', str(WW / 'include'), '-Wall', '-Wextra', '-Werror']
        cxx_flags = ['-std=c++17', '-fno-rtti', '-fno-exceptions']
        jobs = [(cxx, [*cxx_flags, *tflm_flags, '-w'], src) for src in sources]
        jobs += [(cc, ['-std=c11', *frontend_flags, '-w'], src)
                 for src in sorted((frontend / 'src').glob('*.c'))]
        jobs += [(cc, ['-std=c11', *app_flags, *frontend_flags, '-ffp-contract=off'], WW / 'ww_frontend.c'),
                 (cc, ['-std=c11', *app_flags], WW / 'ww_detector.c'),
                 (cxx, [*cxx_flags, *tflm_flags, *app_flags], WW / 'ww_runner_tflm.cpp')]
        assembly = tmp / 'model.S'
        assembly.write_text((WW / 'hey_jarvis_tflite.S.in').read_text().replace(
            '@HEY_JARVIS_TFLITE_PATH@', str(WW / 'models/hey_jarvis.tflite')))
        harness = tmp / 'runner.c'
        harness.write_text(RUNNER_HARNESS)
        jobs += [(cc, [], assembly), (cc, ['-std=c11', *app_flags], harness)]

        def compile_one(job):
            i, (compiler, flags, src) = job
            obj = tmp / f'{i}.o'
            ran = subprocess.run([*compiler, '-O1', *flags, '-c', str(src), '-o', str(obj)],
                                 capture_output=True, text=True)
            if ran.returncode:
                raise AssertionError(f'{src}: {ran.stderr}')
            return str(obj)

        with concurrent.futures.ThreadPoolExecutor(min(os.cpu_count() or 2, 8)) as workers:
            objects = list(workers.map(compile_one, enumerate(jobs)))
        cls.binary = tmp / 'runner'
        ran = subprocess.run([*cxx, *objects, '-lm', '-o', str(cls.binary)], capture_output=True, text=True)
        if ran.returncode:
            raise AssertionError(ran.stderr)
        cls.silence = tmp / 'silence.pcm'
        cls.silence.write_bytes(bytes(16000 * 2 * 3))
        # Deterministic low-amplitude noise exercises nonzero features without an external fixture.
        cls.noise = tmp / 'noise.pcm'
        state, samples = 43, []
        for _ in range(24000):
            state = (1103515245 * state + 12345) & 0x7fffffff
            samples.append(((state >> 8) % 500) - 250)
        cls.noise.write_bytes(struct.pack('<%dh' % len(samples), *samples))

    def run_mode(self, mode, audio, chunk=320):
        ran = subprocess.run([str(self.binary), mode, str(audio), str(chunk)],
                             capture_output=True, text=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        values = ran.stdout.splitlines()
        self.assertRegex(values[-1], r'^count [1-9][0-9]* wakes [0-9]+ ok 1$')
        return values

    def test_scores_keep_the_same_cadence_across_chunks(self):
        expected = self.run_mode('feed', self.noise)
        self.assertEqual(len(expected[0]) // 2, 49)
        self.assertEqual(expected[1], 'count 49 wakes 0 ok 1')
        for chunk in (1, 7, 999, 16000):
            self.assertEqual(self.run_mode('feed', self.noise, chunk), expected, chunk)

    def test_reset_restarts_the_streaming_state(self):
        _, after_reset, _ = self.run_mode('reset', self.noise)
        expected, _ = self.run_mode('feed', self.noise)
        self.assertEqual(after_reset, expected)

    def test_pause_and_suppression_produce_no_scores_or_wakes(self):
        muted, scores, _ = self.run_mode('gates', self.noise)
        self.assertEqual(muted, 'muted 0 0')
        self.assertEqual(scores, self.run_mode('feed', self.noise)[0])

    def test_silence_does_not_wake(self):
        scores, status = self.run_mode('feed', self.silence)
        self.assertEqual(len(scores) // 2, 99)
        self.assertEqual(status, 'count 99 wakes 0 ok 1')

    def test_user_supplied_jarvis_fixture_triggers(self):
        fixture = os.environ.get('VOICE_WAKEWORD_POSITIVE_PCM')
        if not fixture:
            self.skipTest('set VOICE_WAKEWORD_POSITIVE_PCM to a 16 kHz PCM16 mono sample with leading silence')
        _, status = self.run_mode('feed', fixture)
        self.assertGreater(int(status.split()[3]), 0)

    def test_optional_negative_fixtures_do_not_wake(self):
        fixtures = os.environ.get('VOICE_WAKEWORD_NEGATIVE_PCM')
        if not fixtures:
            self.skipTest('set VOICE_WAKEWORD_NEGATIVE_PCM to a path list of 16 kHz PCM16 mono samples')
        for fixture in fixtures.split(os.pathsep):
            with self.subTest(fixture=Path(fixture).name):
                _, status = self.run_mode('feed', fixture)
                self.assertEqual(int(status.split()[3]), 0)


HANDOFF_HARNESS = r"""
/* The wake task -> recorder hand-off with the wake task trailing: the
 * voice task numbers and keeps every chunk it taps (voice_ww_history) and
 * queues it for the wake task; the wake task pre-rolls what it consumes
 * and, at the speech start, seeds the turn and notes the next number; the
 * recorder sends the seed, the history from that number, then live chunks.
 * Each chunk's samples are its absolute index, so the note must count up
 * by one with nothing missing or repeated. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "voice_wakeword.h"

#define CHUNK VOICE_WW_CHUNK_FRAMES
#define TAP 25
#define HIST 32
#define PRE (16000)

static void fill(int16_t *pcm, long k) { for (int i = 0; i < CHUNK; i++) pcm[i] = (int16_t)(k % 30000); }

static int run(long start_seq, int lag)
{
    static voice_ww_chunk_t slots[HIST];
    static int16_t pre_store[PRE], seed[PRE], note[PRE * 4];
    voice_ww_history_t hist;
    voice_ww_history_init(&hist, slots, HIST);
    hist.next_seq = (uint32_t)start_seq;   /* numbers may wrap */
    voice_ww_ring_t pre;
    voice_ww_ring_init(&pre, pre_store, PRE);
    voice_ww_chunk_t tap[TAP];   /* the stream buffer, as a FIFO */
    int tap_n = 0;
    long produced = 0, speech_at = 120;   /* the wake task seeds at chunk 120 */
    uint32_t seed_end = 0;
    size_t seed_frames = 0;
    int seeded = 0;
    /* Voice task runs ahead; the wake task consumes only once `lag` chunks are queued. */
    while (!seeded) {
        int16_t pcm[CHUNK];
        fill(pcm, produced++);
        const voice_ww_chunk_t *item = voice_ww_history_push(&hist, pcm);
        if (tap_n < TAP) tap[tap_n++] = *item; else return 10;   /* never drops here */
        while (tap_n > lag) {
            voice_ww_chunk_t got = tap[0];
            memmove(tap, tap + 1, (size_t)--tap_n * sizeof(tap[0]));
            voice_ww_ring_push(&pre, got.pcm, CHUNK);
            if ((long)(got.seq - (uint32_t)start_seq) == speech_at) {
                seed_frames = voice_ww_ring_snapshot(&pre, seed, PRE);
                seed_end = got.seq + 1;
                seeded = 1;
                break;
            }
        }
    }
    /* Two more chunks are read before the press reaches the recorder. */
    for (int j = 0; j < 2; j++) {
        int16_t pcm[CHUNK];
        fill(pcm, produced++);
        voice_ww_history_push(&hist, pcm);
    }
    size_t n = 0;
    memcpy(note, seed, seed_frames * sizeof(int16_t)); n += seed_frames;
    const int16_t *later[HIST];
    bool complete;
    size_t k = voice_ww_history_since(&hist, seed_end, later, HIST, &complete);
    if (!complete) return 14;
    for (size_t i = 0; i < k; i++) { memcpy(note + n, later[i], CHUNK * sizeof(int16_t)); n += CHUNK; }
    for (int j = 0; j < 5; j++) { fill(note + n, produced++); n += CHUNK; }   /* live */
    if (seed_frames > PRE) return 11;   /* at most 1 s before the speech start */
    long first = note[0];
    for (size_t c = 0; c < n / CHUNK; c++)
        for (int i = 0; i < CHUNK; i++)
            if (note[c * CHUNK + i] != (int16_t)((first + (long)c) % 30000)) return 12;
    if ((long)(n / CHUNK) != produced - first) return 13;
    printf("lag %d backlog %zu seed %zu\n", lag, k, seed_frames / CHUNK);
    return 0;
}

/* Sustained overload: the wake task stalls while the voice task keeps
 * reading. The tap holds the first TAP chunks and drops the rest, but the
 * history numbers and keeps every chunk, so it moves past what the tap
 * still holds. A seed from those old items can't be followed without a
 * hole: since() must say so. After the gap, the pre-roll restarts, and a
 * seed there has no audio from before the gap and a complete backlog. */
static int overload(void)
{
    static voice_ww_chunk_t slots[HIST];
    static int16_t pre_store[PRE], seed[PRE];
    voice_ww_history_t hist;
    voice_ww_history_init(&hist, slots, HIST);
    voice_ww_ring_t pre;
    voice_ww_ring_init(&pre, pre_store, PRE);
    voice_wakeword_config_t cfg = { 0 };
    voice_wakeword_core_t core;
    voice_wakeword_core_init(&core, &cfg);
    voice_ww_chunk_t tap[TAP];
    int tap_n = 0;
    long produced = 0;
    for (; produced < 65; produced++) {   /* the stall: 65 chunks read, 25 queued */
        int16_t pcm[CHUNK];
        fill(pcm, produced);
        const voice_ww_chunk_t *item = voice_ww_history_push(&hist, pcm);
        if (tap_n < TAP) tap[tap_n++] = *item;
    }
    /* The wake task wakes and works through the queue; a seed at the last
     * queued item (chunk 24) can't be followed: 25-32 are gone. */
    uint32_t last = 0;
    int have = 0;
    for (int i = 0; i < tap_n; i++) {
        if (have && tap[i].seq != last + 1) return 30;   /* the queued items run on */
        voice_ww_ring_push(&pre, tap[i].pcm, CHUNK);
        last = tap[i].seq; have = 1;
    }
    const int16_t *later[HIST];
    bool complete = true;
    voice_ww_history_since(&hist, last + 1, later, HIST, &complete);
    if (complete) return 31;
    /* The next chunk the tap takes is 65: a gap. The pre-roll restarts. */
    int16_t pcm[CHUNK];
    fill(pcm, produced);
    voice_ww_chunk_t next = *voice_ww_history_push(&hist, pcm);
    produced++;
    if (next.seq == last + 1) return 32;
    voice_wakeword_core_gap(&core, &pre);
    if (voice_ww_ring_fill(&pre) != 0) return 33;
    voice_ww_ring_push(&pre, next.pcm, CHUNK);
    for (int j = 0; j < 9; j++) {   /* the wake task keeps up again */
        fill(pcm, produced++);
        const voice_ww_chunk_t *it = voice_ww_history_push(&hist, pcm);
        voice_ww_ring_push(&pre, it->pcm, CHUNK);
        last = it->seq;
    }
    size_t seed_frames = voice_ww_ring_snapshot(&pre, seed, PRE);
    if (seed[0] != 65 || seed_frames != 10 * CHUNK) return 34;   /* nothing from before the gap */
    size_t k = voice_ww_history_since(&hist, last + 1, later, HIST, &complete);
    if (!complete || k != 0) return 35;
    printf("overload ok\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "overload")) {
        return overload();
    }
    if (argc > 1 && !strcmp(argv[1], "gap")) {
        /* A gap ends a wake still waiting for speech and empties the
         * pre-roll; a running capture is left alone. */
        static int16_t store[PRE];
        voice_ww_ring_t pre;
        voice_ww_ring_init(&pre, store, PRE);
        voice_wakeword_config_t cfg = { .start_timeout_chunks = 100, .end_silence_chunks = 100,
                                       .max_capture_chunks = 1000, .energy_endpointing = true };
        voice_wakeword_core_t core;
        voice_wakeword_core_init(&core, &cfg);
        int16_t pcm[CHUNK] = {0};
        voice_wakeword_input_t wake = { .enabled = true, .event = WW_EVENT_WAKE };
        voice_wakeword_core_tick(&core, &wake);
        if (voice_wakeword_core_state(&core) != VOICE_WW_ARMED) return 40;
        voice_ww_ring_push(&pre, pcm, CHUNK);
        if (!voice_wakeword_core_gap(&core, &pre)) return 41;
        if (voice_wakeword_core_state(&core) != VOICE_WW_IDLE || voice_ww_ring_fill(&pre)) return 42;
        voice_wakeword_core_tick(&core, &wake);
        voice_wakeword_input_t talk = { .enabled = true, .voiced = true };
        voice_wakeword_core_tick(&core, &talk);
        if (voice_wakeword_core_state(&core) != VOICE_WW_CAPTURING) return 43;
        voice_ww_ring_push(&pre, pcm, CHUNK);
        if (voice_wakeword_core_gap(&core, &pre)) return 44;
        if (voice_wakeword_core_state(&core) != VOICE_WW_CAPTURING || voice_ww_ring_fill(&pre)) return 45;
        printf("gap ok\n");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "since")) {
        static voice_ww_chunk_t slots[4];
        voice_ww_history_t h;
        const int16_t *out[8];
        voice_ww_history_init(&h, slots, 4);
        bool c;
        if (voice_ww_history_since(&h, 0, out, 8, &c) != 0 || !c) return 20;     /* empty, nothing owed */
        int16_t pcm[CHUNK] = {0};
        for (int i = 0; i < 6; i++) voice_ww_history_push(&h, pcm);         /* holds 2..5 */
        if (voice_ww_history_since(&h, 6, out, 8, &c) != 0 || !c) return 21;     /* nothing newer */
        if (voice_ww_history_since(&h, 100, out, 8, &c) != 0 || c) return 22;    /* the future */
        if (voice_ww_history_since(&h, 0, out, 8, &c) != 4 || c) return 23;      /* 0 and 1 are gone */
        if (voice_ww_history_since(&h, 2, out, 8, &c) != 4 || !c) return 26;     /* exactly what's held */
        if (voice_ww_history_since(&h, 4, out, 8, NULL) != 2) return 24;
        if (voice_ww_history_since(&h, 2, out, 3, &c) != 3 || c) return 25;      /* more than max */
        printf("since ok\n");
        return 0;
    }
    /* The queue holds at most TAP: the chunk being seeded plus TAP - 1 behind it. */
    const int lags[] = { 0, 1, 5, 12, 20, TAP - 1 };
    for (size_t li = 0; li < sizeof(lags) / sizeof(lags[0]); li++) {
        int lag = lags[li];
        int r = run(0, lag);
        if (r) return r;
        r = run(4294967200L, lag);   /* numbers wrap mid-turn */
        if (!r) r = run(4294967174L, lag);   /* the wrap lands inside the backlog */
        if (r) return 100 + r;
    }
    return 0;
}
"""


class WakeWordHandoff(unittest.TestCase):
    """The seed-plus-backlog hand-off keeps a hands-free note continuous
    however far the wake task trails the voice task (up to a full tap),
    and the pre-roll before the speech start stays within 1 s."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        harness = Path(cls.tmp.name) / 'handoff.c'
        harness.write_text(HANDOFF_HARNESS)
        cls.binary = Path(cls.tmp.name) / 'handoff'
        cc = shlex.split(os.environ.get('CC', 'cc'))
        result = subprocess.run(
            [*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', *SANITIZE,
             '-I', str(WW / 'include'), str(harness), str(WW / 'voice_wakeword_core.c'),
             '-o', str(cls.binary)], capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_mode(self, *args):
        ran = subprocess.run([str(self.binary), *args], capture_output=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stdout.decode() + ran.stderr.decode())
        return ran.stdout.decode()

    def test_history_since(self):
        self.assertEqual(self.run_mode('since').strip(), 'since ok')

    def test_overload_never_yields_a_note_with_a_hole(self):
        # The tap drops what doesn't fit while the history keeps numbering:
        # a seed from the old queued items is reported incomplete, and after
        # the gap the pre-roll restarts with nothing from before it.
        self.assertEqual(self.run_mode('overload').strip(), 'overload ok')

    def test_gap_ends_a_waiting_wake_and_empties_the_pre_roll(self):
        self.assertEqual(self.run_mode('gap').strip(), 'gap ok')

    def test_note_is_continuous_at_every_lag(self):
        out = self.run_mode()
        self.assertIn('lag 24 backlog 26 seed 50', out)   # a full tap behind: nothing lost
        self.assertIn('lag 0 backlog 2 seed 50', out)


if __name__ == '__main__':
    unittest.main()
