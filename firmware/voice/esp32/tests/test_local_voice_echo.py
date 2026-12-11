"""Host checks for speaker DMA cancellation, reference alignment and barge-in."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_link_ota import function_source


ROOT = Path(__file__).resolve().parents[1]
LOCAL_VOICE = ROOT / "components/voice/local_voice"


class LocalVoiceEcho(unittest.TestCase):
    def test_alignment_wrap_discontinuities_and_echo_qualification(self):
        program = r'''
#include <assert.h>
#include "board_audio_echo.h"
#include "board_audio_tx_dma.h"
#include "voice_barge_policy.h"

static void push(board_audio_echo_history_t *history, unsigned block, uint32_t ended_us) {
    board_audio_echo_block_t *entry = &history->blocks[history->next];
    entry->ended_us = ended_us;
    for (unsigned i = 0; i < BOARD_ECHO_BLOCK_SAMPLES; ++i) {
        entry->samples[i] = (int16_t)(block * BOARD_ECHO_BLOCK_SAMPLES + i);
    }
    history->next = (history->next + 1) % BOARD_ECHO_BLOCK_COUNT;
    if (history->count < BOARD_ECHO_BLOCK_COUNT) ++history->count;
}

static void expect_window(const board_audio_echo_history_t *history, uint32_t ended_us, unsigned first_sample) {
    int16_t output[BOARD_ECHO_FRAME_SAMPLES];
    assert(board_audio_echo_at(history, ended_us, output));
    for (unsigned i = 0; i < BOARD_ECHO_FRAME_SAMPLES; ++i) {
        assert(output[i] == (int16_t)(first_sample + i));
    }
}

static bool observe(voice_barge_policy_t *policy, bool voiced, unsigned reference,
                    unsigned microphone, unsigned residual) {
    const uint64_t unit = 1000000;
    return voice_barge_policy_push(policy, voiced, reference * unit, microphone * unit, residual * unit);
}

static voice_barge_policy_t calibrated_policy(void) {
    voice_barge_policy_t policy = {0};
    for (int i = 0; i < 3; ++i) {
        assert(!observe(&policy, false, 100, 100, 4));
    }
    return policy;
}

static void check_barge_policy(void) {
    voice_barge_policy_t policy = {0};
    for (int i = 0; i < 2; ++i) {
        assert(!observe(&policy, false, 100, 100, 4));
    }
    for (int i = 0; i < 4; ++i) {
        assert(!observe(&policy, true, 100, 135, 20));
    }

    policy = calibrated_policy();
    for (int i = 0; i < 20; ++i) {
        // Speaker-only echo follows the playback reference at different levels.
        assert(!observe(&policy, false, 200, 200, 8));
        assert(!observe(&policy, true, 200, 205, 40));
        assert(!observe(&policy, false, 50, 50, 2));
        // Reject an increase on only one side of AEC.
        assert(!observe(&policy, true, 100, 135, 14));
        assert(!observe(&policy, true, 100, 110, 28));
    }
    for (int i = 0; i < 4; ++i) {
        // At a quiet reference level, even a fourfold residual increase needs a power floor.
        assert(!observe(&policy, true, 25, 40, 8));
    }

    policy = calibrated_policy();
    assert(!observe(&policy, true, 100, 135, 20));
    assert(!observe(&policy, true, 100, 135, 20));
    assert(!observe(&policy, true, 100, 110, 20));
    // Three qualified blocks in four detect speech below the previous raw-power ratio.
    assert(observe(&policy, true, 100, 135, 20));

    policy = calibrated_policy();
    assert(!observe(&policy, true, 100, 135, 20));
    assert(!observe(&policy, true, 100, 135, 20));
    assert(!observe(&policy, true, 0, 135, 20));
    assert(!observe(&policy, true, 100, 135, 20));
    assert(!observe(&policy, true, 100, 135, 20));
    assert(observe(&policy, true, 100, 135, 20));
    // Prior candidates cannot trigger again in a block without excess power.
    assert(!observe(&policy, true, 100, 110, 20));

    for (int i = 0; i < 20; ++i) {
        assert(!observe(&policy, true, 0, 135, 20));
    }
    for (int i = 0; i < 4; ++i) {
        assert(!observe(&policy, true, 100, 135, 20));
    }
}

static void check_playback_flush(void) {
    uint8_t blocks[BOARD_TX_DMA_DESC_COUNT][BOARD_TX_DMA_BLOCK_BYTES];
    for (unsigned i = 0; i < BOARD_TX_DMA_DESC_COUNT; ++i) {
        for (unsigned j = 0; j < BOARD_TX_DMA_BLOCK_BYTES; j += 6) {
            memcpy(blocks[i] + j, (const uint8_t[]){0x00, 0x30, 0x00, 0x00, 0xd0, 0xff}, 6);
        }
    }

    board_audio_tx_dma_t tx = {0};
    const uint32_t base = UINT32_MAX - 21000u;
    for (unsigned i = 0; i < BOARD_TX_DMA_DESC_COUNT - 1; ++i) {
        board_audio_tx_dma_sent(&tx, blocks[i], sizeof blocks[i], base + i * BOARD_TX_DMA_BLOCK_US);
    }
    assert(!board_audio_tx_dma_flush(&tx, tx.ended_us));
    board_audio_tx_dma_sent(&tx, blocks[5], sizeof blocks[5], base + 5 * BOARD_TX_DMA_BLOCK_US);
    assert(!board_audio_tx_dma_flush(&tx, tx.ended_us + BOARD_TX_DMA_BLOCK_US));
    assert(!board_audio_tx_dma_flush(&tx, tx.ended_us - 1));

    // A missed completion invalidates the order, even with six known addresses.
    board_audio_tx_dma_sent(&tx, blocks[1], sizeof blocks[1], base + 7 * BOARD_TX_DMA_BLOCK_US);
    assert(!board_audio_tx_dma_flush(&tx, tx.ended_us));
    for (unsigned i = 2; i <= 6; ++i) {
        const unsigned slot = i % BOARD_TX_DMA_DESC_COUNT;
        board_audio_tx_dma_sent(&tx, blocks[slot], sizeof blocks[slot], base + (i + 6) * BOARD_TX_DMA_BLOCK_US);
    }
    board_audio_tx_dma_sent(&tx, blocks[0], sizeof blocks[0], tx.ended_us + BOARD_TX_DMA_BLOCK_US);
    assert(!board_audio_tx_dma_flush(&tx, tx.ended_us));
    board_audio_tx_dma_sent(&tx, blocks[2], sizeof blocks[2], tx.ended_us + BOARD_TX_DMA_BLOCK_US - 1);
    assert(!board_audio_tx_dma_flush(&tx, tx.ended_us));

    tx = (board_audio_tx_dma_t){0};
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned slot = i % BOARD_TX_DMA_DESC_COUNT;
        board_audio_tx_dma_sent(&tx, blocks[slot], sizeof blocks[slot], base + i * BOARD_TX_DMA_BLOCK_US);
    }
    assert(board_audio_tx_dma_flush(&tx, tx.ended_us + 2000));
    // The last completion was block 1. Preserve blocks 2 and 3 on the wire.
    assert(blocks[2][1] == 0x30 && blocks[3][1] == 0x30);
    assert(blocks[4][1] == 0x2f && blocks[4][4] == 0xd1 && blocks[4][5] == 0xff);
    for (unsigned j = BOARD_TX_DMA_FADE_BYTES - 6; j < BOARD_TX_DMA_BLOCK_BYTES; ++j) assert(blocks[4][j] == 0);
    for (unsigned j = 0; j < BOARD_TX_DMA_BLOCK_BYTES; ++j) {
        assert(blocks[0][j] == 0 && blocks[1][j] == 0 && blocks[5][j] == 0);
    }
    board_audio_tx_dma_sent(&tx, NULL, 0, tx.ended_us + BOARD_TX_DMA_BLOCK_US);
    assert(!board_audio_tx_dma_flush(&tx, tx.ended_us));
}

static void push_tail_block(board_audio_echo_history_t *history, uint32_t ended_us, bool nonzero) {
    const unsigned slot = history->next;
    push(history, 0, ended_us);
    memset(history->blocks[slot].samples, 0, sizeof history->blocks[slot].samples);
    history->blocks[slot].samples[BOARD_ECHO_BLOCK_SAMPLES - 1] = nonzero;
}

static void check_playback_tail(void) {
    board_audio_echo_history_t history = {0};
    const uint32_t stop_us = UINT32_MAX - 5600;
    uint32_t bound_us = UINT32_MAX;
    assert(!board_audio_echo_tail(&history, stop_us, stop_us, &bound_us));
    push_tail_block(&history, stop_us - 2500, true);
    push_tail_block(&history, stop_us + 2500, true);
    push_tail_block(&history, stop_us + 7500, true);
    assert(!board_audio_echo_tail(&history, stop_us, stop_us + 8500, &bound_us));
    push_tail_block(&history, stop_us + 12500, false);
    push_tail_block(&history, stop_us + 17500, false);
    assert(board_audio_echo_tail(&history, stop_us, stop_us + 18000, &bound_us));
    assert(bound_us == 7500);
    assert(board_audio_echo_tail(&history, stop_us + 8000, stop_us + 18000, &bound_us));
    assert(bound_us == 0);
    assert(!board_audio_echo_tail(&history, stop_us, stop_us + 27500, &bound_us));
    assert(!board_audio_echo_tail(&history, stop_us - 3000, stop_us + 18000, &bound_us));
    push_tail_block(&history, stop_us + 27500, false);
    assert(!board_audio_echo_tail(&history, stop_us, stop_us + 28500, &bound_us));
}

int main(void) {
    board_audio_echo_history_t history = {0};
    int16_t output[BOARD_ECHO_FRAME_SAMPLES];
    assert(!board_audio_echo_at(&history, 5000, output));
    const uint32_t base = UINT32_MAX - 62100u;
    for (unsigned i = 0; i < 27; ++i) push(&history, i, base + (i + 1) * 5000);
    expect_window(&history, base + 135000, 1840);
    expect_window(&history, base + 132500, 1800);
    expect_window(&history, base + 132000, 1792);
    assert(!board_audio_echo_at(&history, base + 135001, output));
    assert(!board_audio_echo_at(&history, base + 70000, output));
    push(&history, 28, base + 145000);
    assert(!board_audio_echo_at(&history, base + 145000, output));

    check_barge_policy();
    check_playback_flush();
    check_playback_tail();

    voice_barge_resources_t resources = {0};
    assert(voice_barge_resources_allow_attempt(&resources, 1));
    const uint32_t attempted = UINT32_MAX - 200;
    voice_barge_resources_note_attempt(&resources, attempted, false);
    resources.last_active_ms = attempted + 300u;
    assert(!voice_barge_resources_allow_attempt(&resources, attempted + 600u));
    assert(!voice_barge_resources_quiet(&resources, attempted + 1049u));
    assert(voice_barge_resources_quiet(&resources, attempted + 1050u));
    assert(!voice_barge_resources_allow_attempt(&resources, attempted + 4999u));
    assert(voice_barge_resources_allow_attempt(&resources, attempted + 5000u));
    voice_barge_resources_note_attempt(&resources, attempted + 5000u, true);
    resources.last_active_ms = attempted + 8000u;
    assert(!voice_barge_resources_allow_attempt(&resources, attempted + 8000u));
    assert(voice_barge_resources_quiet(&resources, attempted + 8750u));
    assert(voice_barge_resources_allow_attempt(&resources, attempted + 8750u));
    return 0;
}
'''
        self.run_harness(program)

    def test_native_playback_formats_signed_samples_and_resets_legacy_tail(self):
        code = (LOCAL_VOICE / "board_audio.c").read_text(encoding="utf-8")
        writers = "\n".join(function_source(code, signature) for signature in (
            "int board_audio_write(", "int board_audio_write_48k(",
        ))
        program = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "board_audio_rate.h"

enum {
    BOARD_AUDIO_FRAME_SAMPLES = 320, BOARD_AUDIO_CAPTURE_SAMPLES = 960,
    BOARD_AUDIO_CAPTURE_CHANNELS = 2, BOARD_AUDIO_CAPTURE_SAMPLE_BYTES = 3,
    BOARD_AUDIO_CAPTURE_BYTES = BOARD_AUDIO_CAPTURE_SAMPLES * 6,
    ESP_CODEC_DEV_OK = 0,
};
static uint8_t tx_buffer[BOARD_AUDIO_CAPTURE_BYTES];
static struct {
    uint8_t *tx_pcm24;
    board_audio_interpolator_t interpolator;
    bool playback_history;
    struct { int device; } speaker;
} s_audio = {.tx_pcm24 = tx_buffer, .speaker = {7}};
static unsigned submitted;

static int esp_codec_dev_write(int device, void *data, size_t bytes)
{
    assert(device == 7 && data == tx_buffer && bytes == sizeof(tx_buffer));
    ++submitted;
    return ESP_CODEC_DEV_OK;
}
''' + writers + r'''

int main(void)
{
    int16_t legacy[BOARD_AUDIO_FRAME_SAMPLES] = {0};
    legacy[BOARD_AUDIO_FRAME_SAMPLES - 1] = 12000;
    assert(board_audio_write(legacy) == ESP_CODEC_DEV_OK);
    assert(s_audio.playback_history);

    int16_t voice[BOARD_AUDIO_CAPTURE_SAMPLES];
    const int16_t pattern[] = {INT16_MIN, INT16_MAX, -1, 0, 1, 0x1234, -12345};
    for (size_t i = 0; i < BOARD_AUDIO_CAPTURE_SAMPLES; ++i)
        voice[i] = pattern[i % (sizeof(pattern) / sizeof(pattern[0]))];
    assert(board_audio_write_48k(voice) == ESP_CODEC_DEV_OK);
    assert(!s_audio.playback_history && s_audio.interpolator.next == 0);
    for (size_t i = 0; i < BOARD_AUDIO_CAPTURE_SAMPLES; ++i) {
        const uint16_t sample = (uint16_t)voice[i];
        const uint8_t *pcm = tx_buffer + i * 6;
        assert(pcm[0] == 0 && pcm[1] == (uint8_t)sample && pcm[2] == (uint8_t)(sample >> 8));
        assert(memcmp(pcm, pcm + 3, 3) == 0);
    }

    assert(board_audio_write(NULL) == ESP_CODEC_DEV_OK);
    for (size_t i = 0; i < sizeof(tx_buffer); ++i) assert(tx_buffer[i] == 0);
    uint8_t expected[BOARD_AUDIO_CAPTURE_BYTES];
    board_audio_interpolator_t fresh = {0};
    board_audio_upsample(&fresh, legacy, expected, BOARD_AUDIO_FRAME_SAMPLES);
    assert(board_audio_write(legacy) == ESP_CODEC_DEV_OK);
    assert(memcmp(tx_buffer, expected, sizeof(tx_buffer)) == 0 && submitted == 4);
    return 0;
}
'''
        self.run_harness(program)

    def test_playback_decoder_resets_selected_rate_after_format_switch(self):
        code = (LOCAL_VOICE / "local_voice.c").read_text(encoding="utf-8")
        select_decoder = function_source(code, "static OpusDecoder *playback_select_decoder(")
        program = r'''
#include <assert.h>
#include <stdbool.h>

enum { OPUS_RESET_STATE = 4028 };
typedef struct { unsigned resets; } OpusDecoder;
static OpusDecoder legacy, full;
static OpusDecoder *s_dec = &legacy;
static OpusDecoder *s_dec_48k = &full;

static int opus_decoder_ctl(OpusDecoder *decoder, int command)
{
    assert(command == OPUS_RESET_STATE);
    ++decoder->resets;
    return 0;
}
''' + select_decoder + r'''

int main(void)
{
    assert(playback_select_decoder(false, 1) == &legacy);
    assert(playback_select_decoder(false, 2) == &legacy);
    assert(legacy.resets == 0);
    assert(playback_select_decoder(true, 2) == &full);
    assert(playback_select_decoder(true, 2) == &full && full.resets == 1);
    assert(playback_select_decoder(true, 3) == &full && full.resets == 2);
    assert(playback_select_decoder(false, 3) == &legacy && legacy.resets == 1);
    assert(playback_select_decoder(true, 3) == &full && full.resets == 3);
    assert(playback_select_decoder(false, 3) == &legacy && legacy.resets == 2);
    return 0;
}
'''
        self.run_harness(program)

    def run_harness(self, program):
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "local_voice_echo.c"
            source.write_text(program, encoding="utf-8")
            binary = source.with_suffix(".exe" if os.name == "nt" else ".bin")
            configured = os.environ.get("CC", "cc")
            cc = [configured] if Path(configured).is_file() else shlex.split(configured)
            subprocess.run(cc + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                                 "-I", str(LOCAL_VOICE),
                                 str(source), str(LOCAL_VOICE / "board_audio_rate.c"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
