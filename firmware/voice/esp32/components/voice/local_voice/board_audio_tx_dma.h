#pragma once

#include <stdbool.h>
#include <string.h>

#include "board_audio_echo.h"

enum {
    BOARD_TX_DMA_DESC_COUNT = 6,
    BOARD_TX_DMA_BLOCK_US = BOARD_ECHO_BLOCK_MS * 1000,
    BOARD_TX_DMA_BLOCK_BYTES = BOARD_ECHO_DMA_FRAMES * BOARD_AUDIO_RATE_CHANNELS * BOARD_AUDIO_PCM24_BYTES,
    BOARD_TX_DMA_FADE_BYTES = BOARD_AUDIO_PLAYBACK_FADE_FRAMES * BOARD_AUDIO_RATE_CHANNELS * BOARD_AUDIO_PCM24_BYTES,
};

typedef struct {
    uint8_t *blocks[BOARD_TX_DMA_DESC_COUNT];
    uint32_t ended_us;
    unsigned next;
    unsigned count;
} board_audio_tx_dma_t;

/* These pointers are learned from the actual cyclic TX completion order. */
static inline void board_audio_tx_dma_sent(board_audio_tx_dma_t *tx, void *buffer,
                                           size_t bytes, uint32_t ended_us)
{
    const uint32_t interval = ended_us - tx->ended_us;
    if (!buffer || bytes != BOARD_TX_DMA_BLOCK_BYTES) {
        tx->count = 0;
        return;
    }
    if (interval < BOARD_TX_DMA_BLOCK_US - 500 || interval > BOARD_TX_DMA_BLOCK_US + 500) tx->count = 0;
    tx->blocks[tx->next] = buffer;
    tx->ended_us = ended_us;
    tx->next = (tx->next + 1) % BOARD_TX_DMA_DESC_COUNT;
    if (tx->count < BOARD_TX_DMA_DESC_COUNT) ++tx->count;
}

/* The flush shares a lock with the completion callback. Leave the
 * playing and next descriptors intact to allow for IRQ latency and DMA
 * prefetch. If the ring cannot be identified, allow it to drain normally. */
static inline bool board_audio_tx_dma_flush(const board_audio_tx_dma_t *tx, uint32_t now_us)
{
    if (tx->count != BOARD_TX_DMA_DESC_COUNT || now_us - tx->ended_us >= BOARD_TX_DMA_BLOCK_US) return false;
    for (unsigned i = 0; i < BOARD_TX_DMA_DESC_COUNT; ++i) {
        for (unsigned j = 0; j < i; ++j) {
            if (tx->blocks[i] == tx->blocks[j]) return false;
        }
    }
    for (unsigned i = 2; i < BOARD_TX_DMA_DESC_COUNT; ++i) {
        uint8_t *block = tx->blocks[(tx->next + i) % BOARD_TX_DMA_DESC_COUNT];
        if (i == 2) {
            board_audio_fade_to_silence(block);
            memset(block + BOARD_TX_DMA_FADE_BYTES, 0, BOARD_TX_DMA_BLOCK_BYTES - BOARD_TX_DMA_FADE_BYTES);
        } else {
            memset(block, 0, BOARD_TX_DMA_BLOCK_BYTES);
        }
    }
    return true;
}
