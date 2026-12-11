#ifndef BOARD_AUDIO_RATE_H
#define BOARD_AUDIO_RATE_H

#include <stddef.h>
#include <stdint.h>

enum {
    BOARD_AUDIO_RATE_RATIO = 3,
    BOARD_AUDIO_RATE_CHANNELS = 2,
    BOARD_AUDIO_PCM24_BYTES = 3,
    BOARD_AUDIO_RATE_TAPS = 75,
    BOARD_AUDIO_RATE_PHASE_TAPS = BOARD_AUDIO_RATE_TAPS / BOARD_AUDIO_RATE_RATIO,
    BOARD_AUDIO_STEREO_FIR_LANES = 8,
    BOARD_AUDIO_STEREO_HISTORY_SAMPLES =
        (2 * BOARD_AUDIO_RATE_TAPS + BOARD_AUDIO_STEREO_FIR_LANES - 1) /
        BOARD_AUDIO_STEREO_FIR_LANES * BOARD_AUDIO_STEREO_FIR_LANES,
    BOARD_AUDIO_PLAYBACK_FADE_FRAMES = 48, /* 1 ms at 48 kHz */
};

typedef struct {
    int32_t history[2 * BOARD_AUDIO_RATE_TAPS];
    size_t next;
} board_audio_decimator_t;

typedef struct {
    // Each mirrored history row includes space for its final full SIMD load.
    _Alignas(16) int16_t history[BOARD_AUDIO_RATE_CHANNELS][BOARD_AUDIO_STEREO_HISTORY_SAMPLES];
    size_t next;
} board_audio_stereo_decimator_t;

typedef struct {
    int16_t history[2 * BOARD_AUDIO_RATE_PHASE_TAPS];
    size_t next;
} board_audio_interpolator_t;

/* Quantize packed little-endian PCM24 to interleaved PCM16, both stereo at 48 kHz. */
void board_audio_unpack_capture(const uint8_t *packed_pcm24, int16_t *stereo_pcm16,
                                size_t hardware_frames);

#ifdef VOICE_VOICE_FRAME_PROFILE
typedef struct {
    uint64_t energy[BOARD_AUDIO_RATE_CHANNELS];
    uint32_t peak[BOARD_AUDIO_RATE_CHANNELS];
    uint32_t rail[BOARD_AUDIO_RATE_CHANNELS];
} board_audio_input_levels_t;

/* Accumulate raw PCM24 levels by channel. Start each window with zeroes and
 * keep it below 262144 samples per channel to fit full-scale energy. */
void board_audio_measure_pcm24(const uint8_t *packed_pcm24, size_t hardware_frames,
                               board_audio_input_levels_t *levels);
#endif

/* Zero-initialize the state before each continuous stream. Each 16 kHz mono
 * voice sample corresponds to three 48 kHz stereo frames of packed PCM24. */
void board_audio_downsample_mono(board_audio_decimator_t *state, const uint8_t *packed_pcm24,
                                 int16_t *mono_pcm16, size_t voice_frames);
/* Zero-initialize before a continuous stream. Convert three 48 kHz packed
 * stereo PCM24 frames per interleaved 16 kHz stereo PCM16 frame. */
void board_audio_downsample_stereo(board_audio_stereo_decimator_t *state, const uint8_t *packed_pcm24,
                                   int16_t *stereo_pcm16, size_t voice_frames);
#if defined(VOICE_VOICE_FRAME_PROFILE) && defined(CONFIG_IDF_TARGET_ESP32S3)
/* Benchmark the scalar and SIMD stereo converters before starting audio workers. */
void board_audio_profile_fir(void);
#endif
void board_audio_upsample(board_audio_interpolator_t *state, const int16_t *mono_pcm16,
                          uint8_t *packed_pcm24, size_t voice_frames);

/* Fade existing 48 kHz stereo samples to zero before clearing queued audio. */
void board_audio_fade_to_silence(uint8_t *packed_pcm24);

#endif
