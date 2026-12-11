"""Exercise the input power state when the board cannot pause its display."""

import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest


MUSE = Path(__file__).resolve().parents[1] / "components" / "voice"


def definition(source: str, signature: str) -> str:
    match = re.search(re.escape(signature) + r"\s*\{.*?^\}", source, re.MULTILINE | re.DOTALL)
    if match is None:
        raise AssertionError(f"Missing definition: {signature}")
    return match[0]


class DisplayPauseTest(unittest.TestCase):
    def test_failed_pause_keeps_cpu_and_wifi_active_until_next_sleep(self):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler unavailable")

        board = (MUSE / "boards/board_waveshare_s3_175c.c").read_text(encoding="utf-8")
        self.assertIn(".display_is_paused = display_is_paused,", board)
        source = (MUSE / "voice_device_input.c").read_text(encoding="utf-8")
        power_functions = "\n".join(definition(source, name) for name in (
            "static bool update_power(void)",
            "static bool update_wifi_nap(TickType_t now, bool paused)",
        ))
        program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) (ms)
#define WIFI_NAP_MS 100
#define ESP_LOGI(...) ((void)0)

static bool asleep = true, can_pause, board_paused, usb_host;
static bool s_nap_now, s_cpu_low, wifi_napping;
static unsigned pause_requests;

static bool voice_state_on_battery(void) { return true; }
static bool voice_state_asleep(void) { return asleep; }
static bool voice_ui_dark(void) { return asleep; }
static bool voice_session_resting(void) { return true; }
static bool voice_console_host(void) { return usb_host; }
static void set_cpu_low(bool low) { assert(!low || board_paused); }
static bool voice_session_notes_waiting(void) { return false; }
static void voice_state_set_as_if_battery(bool on) { assert(!on); }
static void voice_wifi_nap(bool nap) { wifi_napping = nap; }

static void display_pause(bool pause) {
    if (pause) {
        ++pause_requests;
        board_paused = can_pause;
    } else {
        board_paused = false;
    }
}

static bool display_is_paused(void) { return board_paused; }
static struct {
    void (*display_pause)(bool);
    bool (*display_is_paused)(void);
} board = {display_pause, display_is_paused};
#define voice_device_board (&board)
''' + power_functions + r'''

int main(void) {
    assert(!update_wifi_nap(0, update_power()));
    assert(pause_requests == 1 && !s_cpu_low && !wifi_napping);
    s_nap_now = true;
    assert(!update_wifi_nap(200, update_power()));
    assert(pause_requests == 1 && !s_cpu_low && !wifi_napping);

    asleep = false;
    assert(!update_wifi_nap(300, update_power()));
    assert(!s_nap_now);
    asleep = true;
    can_pause = true;
    assert(update_power());
    assert(pause_requests == 2 && s_cpu_low);
    assert(update_wifi_nap(500, update_power()) && wifi_napping);

    usb_host = true;
    assert(!update_wifi_nap(501, update_power()));
    assert(!s_cpu_low && board_paused && !wifi_napping);
    asleep = false;
    assert(!update_power() && !board_paused);

    board.display_is_paused = 0;
    usb_host = false;
    asleep = true;
    assert(update_power() && s_cpu_low && pause_requests == 3);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as name:
            test = Path(name) / "display_pause.c"
            binary = Path(name) / ("display_pause.exe" if os.name == "nt" else "display_pause")
            test.write_text(program, encoding="utf-8")
            subprocess.run(
                cc + ["-std=c11", "-Wall", "-Wextra", "-Werror", str(test), "-o", str(binary)],
                check=True,
            )
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
