"""Check the packed stereo capture filter against fixed PCM fixtures."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


TESTS = Path(__file__).resolve().parent
LOCAL_VOICE = TESTS.parent / "components" / "voice" / "local_voice"


class StereoWiener48kTest(unittest.TestCase):
    def test_noise_attenuation_and_protected_audio(self):
        configured = os.environ.get("CC")
        if configured:
            compiler = [configured] if Path(configured).is_file() else shlex.split(configured)
        else:
            executable = shutil.which("cc") or shutil.which("clang")
            if not executable:
                self.skipTest("C compiler unavailable")
            compiler = [executable]

        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / ("stereo_wiener_48k.exe" if os.name == "nt" else "stereo_wiener_48k")
            subprocess.run(compiler + [
                "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-I", str(LOCAL_VOICE),
                str(TESTS / "stereo_wiener_48k_harness.c"),
                str(LOCAL_VOICE / "stereo_wiener_48k.c"),
                "-o", str(binary),
            ] + (["-lm"] if os.name != "nt" else []), check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
