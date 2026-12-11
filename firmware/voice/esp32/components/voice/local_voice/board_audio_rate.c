#include "board_audio_rate.h"

#include <stdbool.h>

#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

#if defined(VOICE_VOICE_FRAME_PROFILE) && defined(CONFIG_IDF_TARGET_ESP32S3)
#include <string.h>

#include "board_audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#endif

enum {
    PCM24_FRAME_BYTES = BOARD_AUDIO_RATE_CHANNELS * BOARD_AUDIO_PCM24_BYTES,
    PCM24_MIN = -8388608,
    PCM24_MAX = 8388607,
    PCM24_SHIFT = 8,
    FIR_SHIFT = 15,
};

/* Symmetric 7 kHz low-pass at 48 kHz, Kaiser window (beta = 4.7).
 * The Q15 coefficients sum to 32768 and suppress frequencies at and
 * above 8 kHz by at least 49 dB. Both conversion directions use this FIR. */
_Alignas(16) static const int16_t low_pass[BOARD_AUDIO_RATE_TAPS] = {
      8,   18,    15,    -8,   -35,   -40,    -7,    47,   78,   46,
    -41, -120,  -114,     0,   148,   205,    92,  -136, -303, -243,
     50,  376,   450,   142,  -375,  -694,  -478,   231,  944, 1023,
    180, -1163, -1989, -1272, 1312,  5004,  8259,  9548, 8259, 5004,
   1312, -1272, -1989, -1163,  180,  1023,   944,   231, -478, -694,
   -375,  142,   450,   376,    50,  -243,  -303,  -136,   92,  205,
    148,    0,  -114,  -120,   -41,    46,    78,    47,   -7,  -40,
    -35,   -8,    15,    18,     8,
};

#ifdef CONFIG_IDF_TARGET_ESP32S3
enum {
    STEREO_FIR_BLOCKS = BOARD_AUDIO_RATE_TAPS / BOARD_AUDIO_STEREO_FIR_LANES,
    STEREO_FIR_VECTOR_TAPS = STEREO_FIR_BLOCKS * BOARD_AUDIO_STEREO_FIR_LANES,
};
_Static_assert(BOARD_AUDIO_STEREO_HISTORY_SAMPLES >=
               ((BOARD_AUDIO_RATE_TAPS - 1) / BOARD_AUDIO_STEREO_FIR_LANES + STEREO_FIR_BLOCKS + 1)
                   * BOARD_AUDIO_STEREO_FIR_LANES,
               "The last aligned SIMD history load must stay in its channel");

int32_t board_audio_fir_accumulate_s3(const int16_t *history, const int16_t *coefficients, unsigned blocks);
#endif

static int32_t unpack_pcm24(const uint8_t *pcm)
{
    const uint32_t bits = (uint32_t)pcm[0] | (uint32_t)pcm[1] << 8 | (uint32_t)pcm[2] << 16;
    return (int32_t)(bits ^ 0x800000u) - 0x800000;
}

static void pack_pcm24(uint8_t *pcm, int32_t sample)
{
    const uint32_t bits = (uint32_t)sample;
    pcm[0] = (uint8_t)bits;
    pcm[1] = (uint8_t)(bits >> 8);
    pcm[2] = (uint8_t)(bits >> 16);
}

void board_audio_fade_to_silence(uint8_t *packed_pcm24)
{
    for (int remaining = BOARD_AUDIO_PLAYBACK_FADE_FRAMES; remaining > 0; --remaining) {
        for (unsigned channel = 0; channel < BOARD_AUDIO_RATE_CHANNELS; ++channel) {
            const int32_t sample = unpack_pcm24(packed_pcm24);
            const int32_t faded = sample * (remaining - 1) / BOARD_AUDIO_PLAYBACK_FADE_FRAMES;
            pack_pcm24(packed_pcm24, faded);
            packed_pcm24 += BOARD_AUDIO_PCM24_BYTES;
        }
    }
}

static inline int32_t round_shift(int64_t value, unsigned shift)
{
    const uint64_t half = UINT64_C(1) << (shift - 1);
    if (value < 0) {
        return -(int32_t)((0 - (uint64_t)value + half) >> shift);
    }
    return (int32_t)(((uint64_t)value + half) >> shift);
}

static int32_t clip_sample(int32_t sample, int32_t minimum, int32_t maximum)
{
    if (sample > maximum) {
        return maximum;
    }
    if (sample < minimum) {
        return minimum;
    }
    return sample;
}

static inline int16_t unpack_pcm16(const uint8_t *packed_pcm24)
{
    const int32_t sample = round_shift(unpack_pcm24(packed_pcm24), PCM24_SHIFT);
    return (int16_t)clip_sample(sample, INT16_MIN, INT16_MAX);
}

void board_audio_unpack_capture(const uint8_t *packed_pcm24, int16_t *stereo_pcm16,
                                size_t hardware_frames)
{
    const size_t samples = hardware_frames * BOARD_AUDIO_RATE_CHANNELS;
    for (size_t i = 0; i < samples; ++i) {
        *stereo_pcm16++ = unpack_pcm16(packed_pcm24);
        packed_pcm24 += BOARD_AUDIO_PCM24_BYTES;
    }
}

#ifdef VOICE_VOICE_FRAME_PROFILE
void board_audio_measure_pcm24(const uint8_t *packed_pcm24, size_t hardware_frames,
                               board_audio_input_levels_t *levels)
{
    for (size_t frame = 0; frame < hardware_frames; ++frame) {
        for (unsigned channel = 0; channel < BOARD_AUDIO_RATE_CHANNELS; ++channel) {
            const int32_t sample = unpack_pcm24(packed_pcm24);
            const uint32_t magnitude = (uint32_t)(sample < 0 ? -sample : sample);
            levels->energy[channel] += (uint64_t)magnitude * magnitude;
            if (magnitude > levels->peak[channel]) levels->peak[channel] = magnitude;
            if (sample == PCM24_MIN || sample == PCM24_MAX) ++levels->rail[channel];
            packed_pcm24 += BOARD_AUDIO_PCM24_BYTES;
        }
    }
}
#endif

void board_audio_downsample_mono(board_audio_decimator_t *state, const uint8_t *packed_pcm24,
                                 int16_t *mono_pcm16, size_t voice_frames)
{
    size_t next = state->next;
    for (size_t frame = 0; frame < voice_frames; ++frame) {
        for (size_t phase = 0; phase < BOARD_AUDIO_RATE_RATIO; ++phase) {
            const int32_t sample = unpack_pcm24(packed_pcm24)
                + unpack_pcm24(packed_pcm24 + BOARD_AUDIO_PCM24_BYTES);
            state->history[next] = sample;
            state->history[next + BOARD_AUDIO_RATE_TAPS] = sample;
            packed_pcm24 += PCM24_FRAME_BYTES;
            if (++next == BOARD_AUDIO_RATE_TAPS) {
                next = 0;
            }
        }
        /* Mirroring the ring keeps the window contiguous. Pairing symmetric
         * taps halves the number of 64-bit products. */
        const int32_t *history = state->history + next;
        const size_t center = BOARD_AUDIO_RATE_TAPS / 2;
        int64_t sum = (int64_t)low_pass[center] * history[center];
        for (size_t tap = 0; tap < center; ++tap) {
            const int32_t pair = history[tap] + history[BOARD_AUDIO_RATE_TAPS - 1 - tap];
            sum += (int64_t)low_pass[tap] * pair;
        }
        /* The extra bit divides the stereo sum by two at final quantization. */
        const int32_t sample = round_shift(sum, FIR_SHIFT + PCM24_SHIFT + 1);
        *mono_pcm16++ = (int16_t)clip_sample(sample, INT16_MIN, INT16_MAX);
    }
    state->next = next;
}

/* Specialize the shared input/output loop at compile time for each FIR. */
static inline __attribute__((always_inline))
void downsample_stereo(board_audio_stereo_decimator_t *state, const uint8_t *packed_pcm24,
                        int16_t *stereo_pcm16, size_t voice_frames, bool use_simd)
{
#ifndef CONFIG_IDF_TARGET_ESP32S3
    (void)use_simd;
#endif
    int16_t *const left = state->history[0];
    int16_t *const right = state->history[1];
    size_t next = state->next;
    for (size_t frame = 0; frame < voice_frames; ++frame) {
        for (size_t phase = 0; phase < BOARD_AUDIO_RATE_RATIO; ++phase) {
            left[next] = left[next + BOARD_AUDIO_RATE_TAPS] = unpack_pcm16(packed_pcm24);
            right[next] = right[next + BOARD_AUDIO_RATE_TAPS] = unpack_pcm16(packed_pcm24 + BOARD_AUDIO_PCM24_BYTES);
            packed_pcm24 += PCM24_FRAME_BYTES;
            if (++next == BOARD_AUDIO_RATE_TAPS) {
                next = 0;
            }
        }

        const int16_t *const left_window = left + next;
        const int16_t *const right_window = right + next;
        /* The sum of absolute Q15 coefficients is 60840. Each PCM16
         * accumulator fits in 32 bits, including full-scale inputs. */
        int32_t left_sum;
        int32_t right_sum;
#ifdef CONFIG_IDF_TARGET_ESP32S3
        if (use_simd) {
            left_sum = board_audio_fir_accumulate_s3(left_window, low_pass, STEREO_FIR_BLOCKS);
            right_sum = board_audio_fir_accumulate_s3(right_window, low_pass, STEREO_FIR_BLOCKS);
            for (size_t tap = STEREO_FIR_VECTOR_TAPS; tap < BOARD_AUDIO_RATE_TAPS; ++tap) {
                left_sum += low_pass[tap] * left_window[tap];
                right_sum += low_pass[tap] * right_window[tap];
            }
        } else
#endif
        {
            const size_t center = BOARD_AUDIO_RATE_TAPS / 2;
            left_sum = low_pass[center] * left_window[center];
            right_sum = low_pass[center] * right_window[center];
            for (size_t tap = 0; tap < center; ++tap) {
                const size_t mirror = BOARD_AUDIO_RATE_TAPS - 1 - tap;
                const int32_t coefficient = low_pass[tap];
                left_sum += coefficient * (left_window[tap] + left_window[mirror]);
                right_sum += coefficient * (right_window[tap] + right_window[mirror]);
            }
        }
        *stereo_pcm16++ = (int16_t)clip_sample(round_shift(left_sum, FIR_SHIFT), INT16_MIN, INT16_MAX);
        *stereo_pcm16++ = (int16_t)clip_sample(round_shift(right_sum, FIR_SHIFT), INT16_MIN, INT16_MAX);
    }
    state->next = next;
}

void board_audio_downsample_stereo(board_audio_stereo_decimator_t *state, const uint8_t *packed_pcm24,
                                   int16_t *stereo_pcm16, size_t voice_frames)
{
    downsample_stereo(state, packed_pcm24, stereo_pcm16, voice_frames, true);
}

#if defined(VOICE_VOICE_FRAME_PROFILE) && defined(CONFIG_IDF_TARGET_ESP32S3)
enum {
    FIR_PROFILE_PAIRS = 6,
    FIR_PROFILE_FRAMES = 4,
    FIR_PROFILE_OUTPUT_VALUES = BOARD_AUDIO_FRAME_SAMPLES * BOARD_AUDIO_RATE_CHANNELS,
};

typedef struct {
    uint8_t input[FIR_PROFILE_FRAMES][BOARD_AUDIO_CAPTURE_BYTES];
    int16_t output[FIR_PROFILE_FRAMES][FIR_PROFILE_OUTPUT_VALUES];
    int16_t first_output[FIR_PROFILE_FRAMES][FIR_PROFILE_OUTPUT_VALUES];
} fir_profile_workload_t;

static void downsample_stereo_scalar(board_audio_stereo_decimator_t *state, const uint8_t *input,
                                     int16_t *output, size_t frames)
{
    downsample_stereo(state, input, output, frames, false);
}

static int64_t measure_fir_batch(board_audio_stereo_decimator_t *state, fir_profile_workload_t *workload,
                                 bool use_simd)
{
    void (*const convert)(board_audio_stereo_decimator_t *, const uint8_t *, int16_t *, size_t) =
        use_simd ? board_audio_downsample_stereo : downsample_stereo_scalar;
    memset(state, 0, sizeof(*state));
    const int64_t start = esp_timer_get_time();
    for (size_t i = 0; i < FIR_PROFILE_FRAMES; ++i) {
        convert(state, workload->input[i], workload->output[i], BOARD_AUDIO_FRAME_SAMPLES);
    }
    return esp_timer_get_time() - start;
}

static unsigned fir_dot_mismatches(board_audio_stereo_decimator_t *state)
{
    static const int16_t samples[] = {INT16_MIN, 813, -27431, INT16_MAX, 24017, 0, -5};
    int16_t *const row = state->history[0];
    for (size_t i = 0; i < BOARD_AUDIO_STEREO_HISTORY_SAMPLES; ++i) {
        row[i] = samples[i % (sizeof(samples) / sizeof(samples[0]))];
    }

    unsigned mismatches = board_audio_fir_accumulate_s3(NULL, NULL, 0) != 0;
    /* All eight offsets at the end of a row exercise the aligned-load bound. */
    for (size_t next = BOARD_AUDIO_RATE_TAPS - BOARD_AUDIO_STEREO_FIR_LANES; next < BOARD_AUDIO_RATE_TAPS; ++next) {
        for (unsigned blocks = 1; blocks <= STEREO_FIR_BLOCKS; ++blocks) {
            int32_t expected = 0;
            for (size_t tap = 0; tap < blocks * BOARD_AUDIO_STEREO_FIR_LANES; ++tap) {
                expected += low_pass[tap] * row[next + tap];
            }
            mismatches += board_audio_fir_accumulate_s3(row + next, low_pass, blocks) != expected;
        }
    }
    return mismatches;
}

static void sort_fir_times(int64_t times[FIR_PROFILE_PAIRS])
{
    for (size_t i = 1; i < FIR_PROFILE_PAIRS; ++i) {
        const int64_t value = times[i];
        size_t j = i;
        while (j > 0 && times[j - 1] > value) {
            times[j] = times[j - 1];
            --j;
        }
        times[j] = value;
    }
}

void board_audio_profile_fir(void)
{
    /* Match the live converter's placements: PCM in PSRAM and history in internal RAM.
     * Both variants reuse these exact addresses and start each batch from zero history. */
    fir_profile_workload_t *workload =
        heap_caps_aligned_alloc(32, sizeof(*workload), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    board_audio_stereo_decimator_t *state = heap_caps_aligned_alloc(
        _Alignof(board_audio_stereo_decimator_t), sizeof(*state), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (workload == NULL || state == NULL) {
        heap_caps_free(state);
        heap_caps_free(workload);
        ESP_LOGW("bridge", "fir_ab: result=alloc_failed");
        return;
    }

    uint32_t seed = UINT32_C(0x4a33da17);
    for (size_t i = 0; i < FIR_PROFILE_FRAMES; ++i) {
        for (size_t j = 0; j < BOARD_AUDIO_CAPTURE_BYTES; j += BOARD_AUDIO_PCM24_BYTES) {
            seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
            pack_pcm24(workload->input[i] + j, (int32_t)(seed >> 8) - 8388608);
        }
    }

    const unsigned dot_mismatches = fir_dot_mismatches(state);
    /* Warm both implementations, then alternate which is timed first. The elapsed
     * samples cover the whole converter and retain interrupt and scheduling effects. */
    (void)measure_fir_batch(state, workload, false);
    (void)measure_fir_batch(state, workload, true);
    int64_t times[2][FIR_PROFILE_PAIRS];
    unsigned mismatched_pairs = 0;
    for (size_t pair = 0; pair < FIR_PROFILE_PAIRS; ++pair) {
        const bool simd_first = pair % 2 != 0;
        times[simd_first][pair] = measure_fir_batch(state, workload, simd_first);
        memcpy(workload->first_output, workload->output, sizeof(workload->output));
        times[!simd_first][pair] = measure_fir_batch(state, workload, !simd_first);
        mismatched_pairs += memcmp(workload->output, workload->first_output, sizeof(workload->output)) != 0;
    }
    heap_caps_free(state);
    heap_caps_free(workload);

    int64_t *const scalar = times[0];
    int64_t *const simd = times[1];
    sort_fir_times(scalar);
    sort_fir_times(simd);
    ESP_LOG_LEVEL(mismatched_pairs || dot_mismatches ? ESP_LOG_ERROR : ESP_LOG_INFO, "bridge",
                  "fir_ab: frames_per_batch=%u pairs=%u scalar_min_us=%lld scalar_p50_us=%lld scalar_max_us=%lld "
                  "simd_min_us=%lld simd_p50_us=%lld simd_max_us=%lld mismatched_pairs=%u dot_mismatches=%u",
                  (unsigned)FIR_PROFILE_FRAMES, (unsigned)FIR_PROFILE_PAIRS,
                  (long long)scalar[0], (long long)scalar[(FIR_PROFILE_PAIRS - 1) / 2],
                  (long long)scalar[FIR_PROFILE_PAIRS - 1],
                  (long long)simd[0], (long long)simd[(FIR_PROFILE_PAIRS - 1) / 2],
                  (long long)simd[FIR_PROFILE_PAIRS - 1], mismatched_pairs, dot_mismatches);
}
#endif

void board_audio_upsample(board_audio_interpolator_t *state, const int16_t *mono_pcm16,
                          uint8_t *packed_pcm24, size_t voice_frames)
{
    size_t next = state->next;
    for (size_t frame = 0; frame < voice_frames; ++frame) {
        const int16_t input = *mono_pcm16++;
        state->history[next] = input;
        state->history[next + BOARD_AUDIO_RATE_PHASE_TAPS] = input;
        const int16_t *history = state->history + next + 1;

        /* Each output uses only the phase of the FIR that overlaps real
         * input samples. The x3 gain compensates for zero insertion.
         * Each phase's absolute coefficients sum to at most 20607, so
         * 3 * sum fits a signed 32-bit integer for any PCM16 input. */
        for (size_t phase = 0; phase < BOARD_AUDIO_RATE_RATIO; ++phase) {
            int32_t sum = 0;
            for (size_t tap = 0; tap < BOARD_AUDIO_RATE_PHASE_TAPS; ++tap) {
                const int32_t delayed = history[BOARD_AUDIO_RATE_PHASE_TAPS - 1 - tap];
                sum += (int32_t)low_pass[phase + tap * BOARD_AUDIO_RATE_RATIO] * delayed;
            }
            const int32_t sample = round_shift(3 * sum, FIR_SHIFT - PCM24_SHIFT);
            const int32_t clipped = clip_sample(sample, PCM24_MIN, PCM24_MAX);
            pack_pcm24(packed_pcm24, clipped);
            pack_pcm24(packed_pcm24 + BOARD_AUDIO_PCM24_BYTES, clipped);
            packed_pcm24 += PCM24_FRAME_BYTES;
        }
        if (++next == BOARD_AUDIO_RATE_PHASE_TAPS) {
            next = 0;
        }
    }
    state->next = next;
}
