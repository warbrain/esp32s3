"""Check diagnostic microphone levels directly on interleaved PCM24."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


LOCAL_VOICE = Path(__file__).resolve().parents[1] / "components/voice/local_voice"


class BoardAudioInputLevelsTest(unittest.TestCase):
    def test_signed_rails_and_multiblock_accumulation(self):
        configured = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang")
        if not configured:
            self.skipTest("C compiler unavailable")
        compiler = [configured] if Path(configured).is_file() else shlex.split(configured)

        program = r'''
#include <assert.h>
#include "board_audio_rate.h"

int main(void)
{
    static const uint8_t samples[] = {
        0xff, 0xff, 0x7f, 0xfe, 0xff, 0x7f, /* full positive, one count below */
        0x01, 0x00, 0x80, 0x00, 0x00, 0x80, /* one count above full negative, full negative */
        0x00, 0x00, 0x00, 0xff, 0xff, 0xff, /* zero, minus one */
        0x00, 0x00, 0x80, 0xff, 0xff, 0x7f, /* full negative, full positive */
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, /* plus one, zero */
    };
    const uint64_t positive_sq = UINT64_C(8388607) * 8388607;
    const uint64_t negative_sq = UINT64_C(8388608) * 8388608;
    const uint64_t below_positive_sq = UINT64_C(8388606) * 8388606;
    board_audio_input_levels_t levels = {0};

    board_audio_measure_pcm24(samples, 2, &levels);
    assert(levels.energy[0] == 2 * positive_sq);
    assert(levels.energy[1] == below_positive_sq + negative_sq);
    assert(levels.peak[0] == 8388607 && levels.peak[1] == 8388608);
    assert(levels.rail[0] == 1 && levels.rail[1] == 1);

    board_audio_measure_pcm24(samples + 2 * BOARD_AUDIO_RATE_CHANNELS * BOARD_AUDIO_PCM24_BYTES, 3, &levels);
    board_audio_measure_pcm24(NULL, 0, &levels);
    assert(levels.energy[0] == 2 * positive_sq + negative_sq + 1);
    assert(levels.energy[1] == below_positive_sq + negative_sq + positive_sq + 1);
    assert(levels.peak[0] == 8388608 && levels.peak[1] == 8388608);
    assert(levels.rail[0] == 2 && levels.rail[1] == 2);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as temporary:
            source = Path(temporary) / "input_levels.c"
            source.write_text(program, encoding="utf-8")
            binary = source.with_suffix(".exe" if os.name == "nt" else ".bin")
            subprocess.run(compiler + [
                "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-DVOICE_VOICE_FRAME_PROFILE=1",
                "-I", str(LOCAL_VOICE), str(source), str(LOCAL_VOICE / "board_audio_rate.c"), "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
