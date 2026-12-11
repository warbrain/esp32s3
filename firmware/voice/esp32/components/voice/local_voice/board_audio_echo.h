#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "board_audio_rate.h"

/* Each reference block mirrors one completed 5 ms DMA descriptor. */
enum {
    BOARD_ECHO_DMA_FRAMES = 240,
    BOARD_ECHO_BLOCK_MS = 5,
    BOARD_ECHO_BLOCK_SAMPLES = BOARD_ECHO_DMA_FRAMES / BOARD_AUDIO_RATE_RATIO,
    BOARD_ECHO_BLOCK_COUNT = 16,
    BOARD_ECHO_FRAME_SAMPLES = 4 * BOARD_ECHO_BLOCK_SAMPLES,
};

typedef struct {
    uint32_t ended_us;
    int16_t samples[BOARD_ECHO_BLOCK_SAMPLES];
} board_audio_echo_block_t;

typedef struct {
    unsigned next;
    unsigned count;
    board_audio_echo_block_t blocks[BOARD_ECHO_BLOCK_COUNT];
} board_audio_echo_history_t;

/* Copy a window ending at target_us from the emitted PCM, independently of
 * the relative phase of the RX and TX DMA descriptors. A gap or stale window
 * has no usable reference. Absolute timestamps wrap naturally. */
static inline bool board_audio_echo_at(const board_audio_echo_history_t *ref, uint32_t target_us,
                                      int16_t output[BOARD_ECHO_FRAME_SAMPLES])
{
    const int32_t block_us = BOARD_ECHO_BLOCK_MS * 1000;
    for (unsigned age = 0; age < ref->count; ++age) {
        unsigned slot = (ref->next + BOARD_ECHO_BLOCK_COUNT - 1 - age) % BOARD_ECHO_BLOCK_COUNT;
        const board_audio_echo_block_t *block = &ref->blocks[slot];
        const int32_t delta = (int32_t)(block->ended_us - target_us);
        if (delta < 0) return false;
        if (delta >= block_us) continue;

        const int skip = (delta * BOARD_ECHO_BLOCK_SAMPLES + block_us / 2) / block_us;
        unsigned remaining = BOARD_ECHO_FRAME_SAMPLES;
        unsigned end = BOARD_ECHO_BLOCK_SAMPLES - skip;
        while (1) {
            const unsigned take = end < remaining ? end : remaining;
            remaining -= take;
            memcpy(output + remaining, block->samples + end - take, take * sizeof(*output));
            if (remaining == 0) return true;
            if (++age >= ref->count) return false;
            slot = (slot + BOARD_ECHO_BLOCK_COUNT - 1) % BOARD_ECHO_BLOCK_COUNT;
            const board_audio_echo_block_t *previous = &ref->blocks[slot];
            const uint32_t interval = block->ended_us - previous->ended_us;
            if (interval < (uint32_t)(block_us - 500) || interval > (uint32_t)(block_us + 500)) return false;
            block = previous;
            end = BOARD_ECHO_BLOCK_SAMPLES;
        }
    }
    return false;
}

/* Upper bound from start_us to the end of the last nonzero emitted block.
 * Only report a value when recent, continuous history spans the stop and
 * the newest completed block is silent. */
static inline bool board_audio_echo_tail(const board_audio_echo_history_t *ref, uint32_t start_us,
                                         uint32_t now_us, uint32_t *tail_us)
{
    const uint32_t block_us = BOARD_ECHO_BLOCK_MS * 1000;
    if (!ref->count) return false;
    unsigned slot = (ref->next + BOARD_ECHO_BLOCK_COUNT - 1) % BOARD_ECHO_BLOCK_COUNT;
    uint32_t newer_us = ref->blocks[slot].ended_us;
    if (now_us - newer_us >= 2 * block_us || (int32_t)(newer_us - start_us) <= 0) return false;

    uint32_t last_signal = 0;
    for (unsigned age = 0; age < ref->count; ++age) {
        const board_audio_echo_block_t *block = &ref->blocks[slot];
        const uint32_t interval = newer_us - block->ended_us;
        if (age && (interval < block_us - 500 || interval > block_us + 500)) return false;
        const int32_t after_stop = (int32_t)(block->ended_us - start_us);
        if (after_stop <= 0) {
            *tail_us = last_signal;
            return true;
        }
        if (!last_signal) {
            for (unsigned i = 0; i < BOARD_ECHO_BLOCK_SAMPLES; ++i) {
                if (block->samples[i] != 0) {
                    if (age == 0) return false;
                    last_signal = (uint32_t)after_stop;
                    break;
                }
            }
        }
        newer_us = block->ended_us;
        slot = (slot + BOARD_ECHO_BLOCK_COUNT - 1) % BOARD_ECHO_BLOCK_COUNT;
    }
    return false;
}
