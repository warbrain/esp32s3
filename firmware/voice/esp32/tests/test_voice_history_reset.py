"""Exercise the boot-only history wipe with an in-memory files partition."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class VoiceHistoryReset(unittest.TestCase):
    def test_failed_slot_can_be_retried_and_only_owned_files_are_removed(self):
        source = (ROOT / "components/voice/local_voice/voice_history.c").read_text(encoding="utf-8")
        constants = source[source.index("enum { HISTORY_COUNT") : source.index("#define HISTORY_MAGIC")]
        erase = source[source.index("static void record_path") : source.index("static history_entry_t *load_record")]
        program = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static atomic_int s_lifecycle;
static atomic_bool s_blocked;
static bool mounted;
static unsigned mount_calls;
static bool files[9] = {true, true, true, true, true, true, true, true, true};
static int failed_slot = -1;

static bool voice_avatar_files_mount(void) {
    ++mount_calls;
    return mounted;
}

static int remove_file(const char *path) {
    const char *name = strrchr(path, '/');
    assert(name && strncmp(path, "/files/.voice-history/", 22) == 0);
    ++name;
    const bool pending = strcmp(name, "pending") == 0;
    const int slot = pending ? 8 : name[0] - '0';
    assert(pending || (slot >= 0 && slot < 8 && name[1] == '\0'));
    if (slot == failed_slot) { errno = EIO; return -1; }
    if (!files[slot]) { errno = ENOENT; return -1; }
    files[slot] = false;
    return 0;
}

#define unlink remove_file
#define ESP_LOGW(...) ((void)0)
''' + constants + erase + r'''
int main(void) {
    voice_history_set_blocked(true);
    assert(!voice_history_erase_at_boot());
    for (int i = 0; i < 9; ++i) assert(files[i]);

    mounted = true;
    failed_slot = 3;
    assert(!voice_history_erase_at_boot());
    for (int i = 0; i < 9; ++i) assert(files[i] == (i == failed_slot));

    failed_slot = -1;
    assert(voice_history_erase_at_boot());
    assert(voice_history_erase_at_boot());
    for (int i = 0; i < 9; ++i) assert(!files[i]);

    const unsigned calls_before_start = mount_calls;
    atomic_store(&s_lifecycle, HISTORY_STARTED);
    assert(!voice_history_erase_at_boot());
    assert(mount_calls == calls_before_start);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temporary:
            stage = Path(temporary)
            harness = stage / "voice_history_reset.c"
            executable = stage / ("voice_history_reset.exe" if os.name == "nt" else "voice_history_reset")
            harness.write_text(program, encoding="utf-8")
            compiler = shlex.split(os.environ.get("CC", "cc"))
            subprocess.run(compiler + ["-std=c11", "-Wall", "-Wextra", "-Werror", str(harness),
                                       "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True)
