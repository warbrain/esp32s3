"""Exercise owner reset and restart shutdown with fake storage and scheduling."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

from test_link_ota import function_source


TESTS = Path(__file__).resolve().parent
MUSE = TESTS.parent / "components/voice"
SDK_HEADERS = (
    "esp_err.h", "esp_heap_caps.h", "esp_log.h", "esp_timer.h", "nvs.h", "sdkconfig.h",
    "freertos/FreeRTOS.h", "freertos/idf_additions.h", "freertos/queue.h",
)


class VoiceOwnerTest(unittest.TestCase):
    def setUp(self):
        configured = os.environ.get("CC")
        if configured:
            self.compiler = [configured] if Path(configured).is_file() else shlex.split(configured)
        else:
            self.compiler = [shutil.which("cc") or shutil.which("clang")]
            if not self.compiler[0]:
                self.skipTest("C compiler unavailable")

    def test_reset_transaction(self):
        with tempfile.TemporaryDirectory() as temporary:
            stage = Path(temporary)
            for name in SDK_HEADERS:
                header = stage / name
                header.parent.mkdir(parents=True, exist_ok=True)
                header.touch()
            executable = stage / ("voice_owner_test.exe" if os.name == "nt" else "voice_owner_test")
            subprocess.run(self.compiler + [
                "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(stage), "-I", str(MUSE),
                "-I", str(MUSE / "local_voice"), str(TESTS / "voice_owner_harness.c"),
                "-o", str(executable),
            ], check=True)
            for scenario in ("normal", "replace", "factory", "failures", "request_failure",
                             "read_failure", "restart_timeout", "ota_busy"):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(executable), scenario], check=True)

    def test_shutdown_shares_one_timeout_with_capture_lock(self):
        engine = (MUSE / "local_voice/local_voice.c").read_text(encoding="utf-8")
        voice = (MUSE / "voice_session_local.c").read_text(encoding="utf-8")
        prelude = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define pdMS_TO_TICKS(ms) (ms)
#define pdTRUE true
enum { LOCAL_VOICE_LISTENING_OFF, CAPTURE_RELEASED };
static atomic_bool s_capture_stopping;
static bool lock_busy, s_talking = true;
static int mutex, *s_capture_lock = &mutex, waits, finishes;
static int64_t now_us;
static int64_t esp_timer_get_time(void) { return now_us; }
static void vTaskDelay(int ticks) { ++waits; now_us += ticks * 1000; }
static bool local_voice_processing(void) { return true; }
static bool xSemaphoreTake(int *lock, int ticks) {
    assert(lock == &mutex && atomic_load(&s_capture_stopping));
    if (lock_busy) now_us += ticks * 1000;
    return !lock_busy;
}
static void xSemaphoreGive(int *lock) { assert(lock == &mutex); }
static void set_listening_locked(int mode) { assert(mode == LOCAL_VOICE_LISTENING_OFF); }
static void finish_capture_locked(int reason) { assert(reason == CAPTURE_RELEASED); ++finishes; }
"""
        scenarios = r"""
int main(void) {
    lock_busy = true;
    voice_session_shutdown(60);
    assert(local_voice_capture_stopping() && now_us == 60000 && waits == 0 && finishes == 0);

    local_voice_cancel_capture_stop();
    assert(!local_voice_capture_stopping());
    lock_busy = false;
    voice_session_shutdown(60);
    assert(local_voice_capture_stopping() && now_us == 120000 && waits == 3 && finishes == 1);
    return 0;
}
"""
        functions = (
            "void local_voice_stop_capture(int wait_ms)",
            "bool local_voice_capture_stopping(void)",
            "void local_voice_cancel_capture_stop(void)",
        )
        with tempfile.TemporaryDirectory() as temporary:
            stage = Path(temporary)
            source = stage / "shutdown_test.c"
            source.write_text("\n".join((
                prelude, *(function_source(engine, signature) for signature in functions),
                function_source(voice, "void voice_session_shutdown(int wait_ms)"), scenarios,
            )), encoding="utf-8")
            executable = stage / ("shutdown_test.exe" if os.name == "nt" else "shutdown_test")
            subprocess.run(self.compiler + [
                "-std=c11", "-Wall", "-Wextra", "-Werror", str(source), "-o", str(executable),
            ], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    unittest.main()
