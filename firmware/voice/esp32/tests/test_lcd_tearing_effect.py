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

"""Check the panel scan timing and TE signal recovery using the board code."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "components/voice/boards/voice_lcd_bands.c"


def function(source, name):
    match = re.search(r"^static (?:bool|void) (?:IRAM_ATTR )?" + name + r"\([^)]*\)\n\{", source, re.M)
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static int s_rows = 466;
static bool s_te_on = true;
static int s_te_gpio;
static int s_te_lock;
static int64_t now;
static bool rising;
#define IRAM_ATTR
static int gpio_get_level(int pin) { assert(pin == s_te_gpio); return rising; }
static int64_t esp_timer_get_time(void) { return now; }
static void portENTER_CRITICAL(int *lock) { assert(*lock == 0); *lock = 1; }
static void portEXIT_CRITICAL(int *lock) { assert(*lock == 1); *lock = 0; }
#define portENTER_CRITICAL_ISR portENTER_CRITICAL
#define portEXIT_CRITICAL_ISR portEXIT_CRITICAL
%s
static te_timing_t s_te;
%s
int main(int argc, char **argv)
{
    if (argc > 1 && argv[1][0] == 'e') {
        for (int i = 2; i < argc; i++) {
            now = atoll(argv[i] + 1);
            if (argv[i][0] == '?') {
                int64_t fall, period, scan;
                if (te_now(&fall, &period, &scan))
                    printf("%%lld %%lld %%lld\n", (long long)fall, (long long)period, (long long)scan);
                else
                    puts("unsynced");
            } else {
                rising = argv[i][0] == 'r';
                on_te(NULL);
            }
            assert(s_te_lock == 0);
        }
        return 0;
    }
    /* t0 w y1 y2 fall period scan, in microseconds and rows */
    long long a[7];
    for (int i = 0; i < 7; i++) a[i] = atoll(argv[i + 1]);
    printf("%%d\n", te_meets(a[0], a[1], (int)a[2], (int)a[3], a[4], a[5], a[6]));
    return 0;
}
'''

PERIOD, BLANK = 16800, 600   # the CO5300 on the Waveshare 1.75C, as logged
SCAN = PERIOD - BLANK
START = 2**32 - 20000


def pulse(rise):
    return ["r" + str(rise), "f" + str(rise + BLANK)]


def query(now):
    return "?" + str(now)


def synchronized(rise):
    return (rise + BLANK, PERIOD, SCAN)


class TearingEffectTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "te.c"
        source = SOURCE.read_text()
        constants = re.search(r"enum \{ TE_PERIOD_MIN_US[^}]+\};", source).group()
        state = re.search(r"typedef struct \{[^{}]*\} te_timing_t;", source).group()
        functions = "\n".join(function(source, name) for name in ("te_meets", "te_now", "on_te"))
        src.write_text(HARNESS % (constants + "\n" + state, functions))
        cls.exe = Path(cls.tmp.name) / "te"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-o", str(cls.exe), str(src)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def meets(self, t0, w, y1, y2, fall=100000):
        out = subprocess.run([str(self.exe)] + [str(v) for v in (fall + t0, w, y1, y2, fall, PERIOD, SCAN)],
                             check=True, capture_output=True, text=True).stdout
        return out.strip() == "1"

    def edge_timing(self, events):
        out = subprocess.run([str(self.exe), "edges", *events], check=True, capture_output=True, text=True).stdout
        return [None if line == "unsynced" else tuple(map(int, line.split())) for line in out.splitlines()]

    def test_whole_screen_slower_than_the_scan(self):
        # A 26.4 ms write stays behind the scan that just started and ahead of the
        # next one only if it starts within about 6 ms of the scan's start.
        for t in (0, 2000, 5000):
            self.assertFalse(self.meets(t, 26400, 0, 466), t)
        for t in (7000, 10000, 16000):
            self.assertTrue(self.meets(t, 26400, 0, 466), t)

    def test_whole_screen_faster_than_the_scan(self):
        # A 5 ms write overtakes a scan it starts behind, so it has to start late
        # in the scan, below which nothing is left for it to catch.
        self.assertTrue(self.meets(1000, 5000, 0, 466))
        self.assertFalse(self.meets(13000, 5000, 0, 466))

    def test_small_band(self):
        # Rows 100-200 are scanned 3.5-7 ms into the refresh: a 2 ms write meets
        # the scan only around then.
        self.assertFalse(self.meets(0, 2000, 100, 200))
        self.assertTrue(self.meets(4000, 2000, 100, 200))
        self.assertFalse(self.meets(9000, 2000, 100, 200))

    def test_scans_after_the_last_one(self):
        # The next refresh's scan counts too: the same band, one period later.
        self.assertTrue(self.meets(PERIOD + 4000, 2000, 100, 200))

    def test_startup_requires_two_periods_and_a_falling_edge(self):
        events = ["f" + str(START - BLANK), query(START - BLANK)]
        events += pulse(START) + pulse(START + PERIOD) + [query(START + PERIOD + BLANK)]
        third = START + 2 * PERIOD
        events += ["r" + str(third), query(third), "f" + str(third + BLANK), query(third + BLANK)]
        self.assertEqual(self.edge_timing(events), [None, None, None, synchronized(third)])

    def test_long_sleep_falls_back_until_the_panel_resynchronizes(self):
        third = START + 2 * PERIOD
        locked = pulse(START) + pulse(START + PERIOD) + pulse(third)
        for idle in (200000, 10000000, 600000000):
            with self.subTest(idle=idle):
                wake = third + idle
                events = locked + [query(third + BLANK + 4 * PERIOD - 1), query(third + BLANK + 4 * PERIOD)]
                events += pulse(wake) + [query(wake + BLANK)]
                events += pulse(wake + PERIOD) + [query(wake + PERIOD + BLANK)]
                events += pulse(wake + 2 * PERIOD) + [query(wake + 2 * PERIOD + BLANK)]
                self.assertEqual(self.edge_timing(events), [synchronized(third), None, None, None,
                                                           synchronized(wake + 2 * PERIOD)])

    def test_missed_pulse_cannot_double_the_refresh_period(self):
        third = START + 2 * PERIOD
        next_rise = third + 2 * PERIOD
        events = pulse(START) + pulse(START + PERIOD) + pulse(third)
        events += pulse(next_rise) + [query(next_rise + BLANK)]
        events += pulse(next_rise + PERIOD) + [query(next_rise + PERIOD + BLANK)]
        events += pulse(next_rise + 2 * PERIOD) + [query(next_rise + 2 * PERIOD + BLANK)]
        self.assertEqual(self.edge_timing(events), [None, None, synchronized(next_rise + 2 * PERIOD)])

    def test_invalid_blanking_does_not_publish_a_scan(self):
        third = START + 2 * PERIOD
        for blank in (0, PERIOD, PERIOD + BLANK):
            with self.subTest(blank=blank):
                events = pulse(START) + pulse(START + PERIOD)
                events += ["r" + str(third), "f" + str(third + blank), query(third + blank)]
                self.assertEqual(self.edge_timing(events), [None])


if __name__ == "__main__":
    unittest.main()
