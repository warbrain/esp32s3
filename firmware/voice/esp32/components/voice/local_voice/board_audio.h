#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_codec_dev.h"
#include "esp_err.h"
#include "sdkconfig.h"

enum {
    BOARD_AUDIO_VOICE_RATE = 16000,
    BOARD_AUDIO_CAPTURE_RATE = 48000,
    BOARD_AUDIO_CAPTURE_CHANNELS = 2,
    BOARD_AUDIO_CAPTURE_SAMPLE_BYTES = 3,
    BOARD_AUDIO_FRAME_MS = 20,
    BOARD_AUDIO_FRAME_SAMPLES = BOARD_AUDIO_VOICE_RATE * BOARD_AUDIO_FRAME_MS / 1000,
    BOARD_AUDIO_CAPTURE_SAMPLES = BOARD_AUDIO_CAPTURE_RATE * BOARD_AUDIO_FRAME_MS / 1000,
    BOARD_AUDIO_CAPTURE_VALUES = BOARD_AUDIO_CAPTURE_SAMPLES * BOARD_AUDIO_CAPTURE_CHANNELS,
    BOARD_AUDIO_CAPTURE_BYTES = BOARD_AUDIO_CAPTURE_VALUES * BOARD_AUDIO_CAPTURE_SAMPLE_BYTES,
};

/* Open the 48 kHz/24-bit stereo hardware. The returned codec handles are
 * owned by the board and remain valid until close. */
esp_err_t board_audio_open(esp_codec_dev_handle_t *speaker, esp_codec_dev_handle_t *microphone);
/* Stop all codec users before closing the board audio path. */
void board_audio_close(void);

/* Read one packed little-endian PCM24 stereo block at 48 kHz. The optional VAD
 * copy is PCM16 mono at 16 kHz. The capture epoch changes after a discontinuity.
 * A single task owns each direction. Returns ESP_CODEC_DEV_* status codes. */
int board_audio_read(uint8_t pcm24[BOARD_AUDIO_CAPTURE_BYTES], int16_t *vad_mono, uint32_t *capture_epoch);
#ifdef VOICE_VOICE_FRAME_PROFILE
typedef struct {
    uint64_t read_end_us;
    uint32_t read_us;
    int32_t decimate_us;
} board_audio_read_timing_t;

int board_audio_read_profiled(uint8_t pcm24[BOARD_AUDIO_CAPTURE_BYTES], int16_t *vad_mono,
                              uint32_t *capture_epoch, board_audio_read_timing_t *timing);
#endif
/* Pass NULL to send a timed block of silence. Other blocks are 16 kHz mono. */
int board_audio_write(const int16_t pcm[BOARD_AUDIO_FRAME_SAMPLES]);
/* Write 20 ms of 48 kHz mono directly into both 24-bit I2S slots. */
int board_audio_write_48k(const int16_t pcm[BOARD_AUDIO_CAPTURE_SAMPLES]);
/* Speaker task only. Cancel queued TX samples, leaving RX and I2S clocks running.
 * Returns false when the DMA position was uncertain and TX must drain normally. */
bool board_audio_flush_playback(void);

/* Start or pause RX from the microphone task. TX keeps the shared I2S clocks.
 * Returns ESP_CODEC_DEV_* status codes. */
int board_audio_set_capture_active(bool active);
uint32_t board_audio_rx_overflows(void);

#if CONFIG_VOICE_LOCAL_VOICE_ECHO_REFERENCE
/* Microphone task, after a successful read. */
bool board_audio_capture_ended_at(uint32_t *ended_us);
/* A DMA overflow broke timestamp alignment. Only restart RX while idle. */
bool board_audio_rx_needs_resync(void);
/* The matched reference may only be available after the next TX descriptor
 * completes. A missing reference must not be treated as echo-free audio. */
bool board_audio_echo_reference(uint32_t capture_ended_us, int16_t output[BOARD_AUDIO_FRAME_SAMPLES]);
/* Speaker task: use the emitted reference to measure the digital stop tail. */
bool board_audio_playback_tail(uint32_t stopped_us, uint32_t *tail_us);
#endif
