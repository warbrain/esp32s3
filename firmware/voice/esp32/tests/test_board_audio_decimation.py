"""Exercise the Opus input conversion without audio hardware."""

import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest


LOCAL_VOICE = Path(__file__).resolve().parents[1] / "components/voice/local_voice"


class BoardAudioDecimationTest(unittest.TestCase):
    def test_stereo_fir(self):
        configured = os.environ.get("CC") or shutil.which("cc") or shutil.which("clang")
        if not configured:
            self.skipTest("C compiler unavailable")
        compiler = [configured] if Path(configured).is_file() else shlex.split(configured)
        implementation = LOCAL_VOICE / "board_audio_rate.c"
        coefficients = re.search(r"\blow_pass\s*\[[^\]]+\]\s*=\s*\{([^}]+)\}", implementation.read_text(encoding="utf-8"))
        self.assertIsNotNone(coefficients, "could not locate the FIR coefficients")

        program = r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "board_audio_rate.h"

enum { FRAME_BYTES = BOARD_AUDIO_RATE_CHANNELS * BOARD_AUDIO_PCM24_BYTES,
       VOICE_FRAMES = 640, INPUT_FRAMES = VOICE_FRAMES * BOARD_AUDIO_RATE_RATIO };
static _Alignas(16) uint8_t input_storage[1 + INPUT_FRAMES * FRAME_BYTES];
static uint8_t *const input = input_storage + 1;
static int16_t output[VOICE_FRAMES * BOARD_AUDIO_RATE_CHANNELS];
static int16_t split_output[VOICE_FRAMES * BOARD_AUDIO_RATE_CHANNELS];
static const int16_t reference_taps[] = { @COEFFICIENTS@ };
_Static_assert(sizeof(reference_taps) / sizeof(reference_taps[0]) == BOARD_AUDIO_RATE_TAPS,
               "the reference uses the complete FIR");

#ifdef CONFIG_IDF_TARGET_ESP32S3
static size_t accumulator_calls;

/* Exercise the target dispatch, leaving PIE instruction semantics to target tests. */
int32_t board_audio_fir_accumulate_s3(const int16_t *history, const int16_t *coefficients, unsigned blocks)
{
    assert((uintptr_t)coefficients % 16 == 0);
    assert(blocks == 9);
    ++accumulator_calls;
    int64_t sum = 0;
    for (size_t tap = 0; tap < 8 * blocks; ++tap)
        sum += (int64_t)history[tap] * coefficients[tap];
    assert(sum >= INT32_MIN && sum <= INT32_MAX);
    return (int32_t)sum;
}
#endif

static void downsample(board_audio_stereo_decimator_t *state, const uint8_t *samples,
                       int16_t *result, size_t frames)
{
#ifdef CONFIG_IDF_TARGET_ESP32S3
    const size_t before = accumulator_calls;
#endif
    board_audio_downsample_stereo(state, samples, result, frames);
#ifdef CONFIG_IDF_TARGET_ESP32S3
    assert(accumulator_calls - before == frames * BOARD_AUDIO_RATE_CHANNELS);
#endif
}

static void pack_pcm24(uint8_t *sample, int32_t value)
{
    const uint32_t bits = (uint32_t)value;
    sample[0] = (uint8_t)bits;
    sample[1] = (uint8_t)(bits >> 8);
    sample[2] = (uint8_t)(bits >> 16);
}

static int16_t reference_quantize(int64_t value, int32_t divisor)
{
    const int64_t rounded = (value + (value < 0 ? -(divisor / 2) : divisor / 2)) / divisor;
    if (rounded < INT16_MIN) return INT16_MIN;
    if (rounded > INT16_MAX) return INT16_MAX;
    return (int16_t)rounded;
}

static void verify_scalar_tail(void)
{
    for (size_t phase = 0; phase < BOARD_AUDIO_RATE_RATIO; ++phase) {
        board_audio_stereo_decimator_t state = {0};
        memset(input, 0, BOARD_AUDIO_RATE_RATIO * FRAME_BYTES);
        pack_pcm24(input + phase * FRAME_BYTES, 8388607);
        pack_pcm24(input + phase * FRAME_BYTES + BOARD_AUDIO_PCM24_BYTES, -8388608);
        downsample(&state, input, output, 1);

        const int16_t tap = reference_taps[BOARD_AUDIO_RATE_TAPS - BOARD_AUDIO_RATE_RATIO + phase];
        assert(output[0] == reference_quantize(INT16_MAX * tap, 32768));
        assert(output[1] == reference_quantize(INT16_MIN * tap, 32768));
    }
}

static void verify_direct_convolution(void)
{
    static const int32_t edges[] = {-8388608, -129, -128, -127, 0, 127, 128, 129, 8388479, 8388480, 8388607};
    static int16_t quantized[INPUT_FRAMES][BOARD_AUDIO_RATE_CHANNELS];
    uint32_t seed = UINT32_C(0x4a33da17);
    for (size_t frame = 0; frame < INPUT_FRAMES; ++frame) {
        for (size_t channel = 0; channel < BOARD_AUDIO_RATE_CHANNELS; ++channel) {
            seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
            int32_t sample = (int32_t)(seed >> 8) - 8388608;
            const size_t edge_count = sizeof(edges) / sizeof(edges[0]);
            if (frame < edge_count)
                sample = edges[(frame + channel * 3) % edge_count];
            else if (frame >= 100 && frame < 200)
                sample = channel == 0 ? -8388608 : 8388607;
            pack_pcm24(input + frame * FRAME_BYTES + channel * BOARD_AUDIO_PCM24_BYTES, sample);
            quantized[frame][channel] = reference_quantize(sample, 256);
        }
    }

    board_audio_stereo_decimator_t state = {0};
    downsample(&state, input, output, VOICE_FRAMES);
    for (size_t frame = 0; frame < VOICE_FRAMES; ++frame) {
        const size_t newest = (frame + 1) * BOARD_AUDIO_RATE_RATIO - 1;
        for (size_t channel = 0; channel < BOARD_AUDIO_RATE_CHANNELS; ++channel) {
            int64_t sum = 0;
            for (size_t tap = 0; tap < BOARD_AUDIO_RATE_TAPS && tap <= newest; ++tap)
                sum += (int64_t)reference_taps[tap] * quantized[newest - tap][channel];
            assert(output[frame * BOARD_AUDIO_RATE_CHANNELS + channel] == reference_quantize(sum, 32768));
        }
    }

    /* 75 taps and a 3:1 stride yield 25 possible phases at a call boundary. */
    for (size_t prefix = 0; prefix < BOARD_AUDIO_RATE_PHASE_TAPS; ++prefix) {
        state = (board_audio_stereo_decimator_t){0};
        downsample(&state, input, split_output, prefix);
        downsample(&state, input + prefix * BOARD_AUDIO_RATE_RATIO * FRAME_BYTES,
                   split_output + prefix * BOARD_AUDIO_RATE_CHANNELS, VOICE_FRAMES - prefix);
        assert(memcmp(output, split_output, sizeof(output)) == 0);
    }
}

int main(void)
{
    static const int16_t tone_3khz[] = {0, 3827, 7071, 9239, 10000, 9239, 7071, 3827,
                                          0, -3827, -7071, -9239, -10000, -9239, -7071, -3827};
    static const int16_t tone_12khz[] = {0, 20000, 0, -20000};
    board_audio_stereo_decimator_t state = {0};
    for (size_t i = 0; i < INPUT_FRAMES; ++i) {
        pack_pcm24(input + i * FRAME_BYTES, 256 * tone_3khz[i % 16]);
        pack_pcm24(input + i * FRAME_BYTES + BOARD_AUDIO_PCM24_BYTES, 256 * tone_12khz[i % 4]);
    }

    downsample(&state, input, output, VOICE_FRAMES);
    int peak_pass = 0;
    for (size_t i = BOARD_AUDIO_RATE_PHASE_TAPS; i < VOICE_FRAMES; ++i) {
        const int left = abs(output[i * BOARD_AUDIO_RATE_CHANNELS]);
        if (left > peak_pass) peak_pass = left;
        assert(abs(output[i * BOARD_AUDIO_RATE_CHANNELS + 1]) < 80);
    }
    assert(peak_pass >= 9800 && peak_pass <= 10200);

    state = (board_audio_stereo_decimator_t){0};
    const size_t boundary = 319;
    downsample(&state, input, split_output, boundary);
    downsample(&state, input + boundary * BOARD_AUDIO_RATE_RATIO * FRAME_BYTES,
               split_output + boundary * BOARD_AUDIO_RATE_CHANNELS, VOICE_FRAMES - boundary);
    assert(memcmp(output, split_output, sizeof(output)) == 0);

    for (size_t i = 0; i < INPUT_FRAMES; ++i) {
        pack_pcm24(input + i * FRAME_BYTES, 256 * INT16_MIN);
        pack_pcm24(input + i * FRAME_BYTES + BOARD_AUDIO_PCM24_BYTES, 0);
    }
    state = (board_audio_stereo_decimator_t){0};
    downsample(&state, input, output, VOICE_FRAMES);
    for (size_t i = 0; i < VOICE_FRAMES; ++i) {
        assert(output[i * BOARD_AUDIO_RATE_CHANNELS + 1] == 0);
        if (i >= BOARD_AUDIO_RATE_PHASE_TAPS) {
            assert(output[i * BOARD_AUDIO_RATE_CHANNELS] == INT16_MIN);
        }
    }
    verify_scalar_tail();
    verify_direct_convolution();
    return 0;
}
'''.replace("@COEFFICIENTS@", coefficients.group(1))
        with tempfile.TemporaryDirectory() as temporary:
            source = Path(temporary) / "decimation.c"
            source.write_text(program, encoding="utf-8")
            binary = source.with_suffix(".exe" if os.name == "nt" else ".bin")
            for target, defines in (("scalar", []), ("esp32s3_dispatch", ["-DCONFIG_IDF_TARGET_ESP32S3=1"])):
                with self.subTest(target=target):
                    subprocess.run(compiler + [
                        "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *defines,
                        "-I", str(LOCAL_VOICE), str(source), str(implementation), "-o", str(binary),
                    ], check=True)
                    subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
