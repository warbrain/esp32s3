#pragma once

#include <stdbool.h>
#include <stdint.h>

enum {
    STEREO_WIENER_48K_RATE = 48000,
    STEREO_WIENER_48K_FRAME_SAMPLES = STEREO_WIENER_48K_RATE / 50,
    STEREO_WIENER_48K_FFT_SIZE = 256,
    STEREO_WIENER_48K_BINS = STEREO_WIENER_48K_FFT_SIZE / 2 + 1,
    STEREO_WIENER_48K_TAPS = 8,
};

typedef struct {
    float real;
    float imag;
} stereo_wiener_48k_complex_t;

typedef struct {
    float left_power;
    float right_power;
    stereo_wiener_48k_complex_t cross;
} stereo_wiener_48k_bin_t;

typedef struct {
    float window[STEREO_WIENER_48K_FFT_SIZE];
    stereo_wiener_48k_complex_t twiddle[STEREO_WIENER_48K_FFT_SIZE / 2];
    stereo_wiener_48k_complex_t spectrum[STEREO_WIENER_48K_FFT_SIZE];
    stereo_wiener_48k_bin_t bins[STEREO_WIENER_48K_BINS];
    float taps[STEREO_WIENER_48K_TAPS];
    float target[STEREO_WIENER_48K_TAPS];
    float history[2 * STEREO_WIENER_48K_TAPS][2];
    float previous_background_power;
    float transition_power;
    unsigned history_pos;
    unsigned frames_until_estimate;
    unsigned observations;
    uint8_t transition_frames;
    bool have_history;
} stereo_wiener_48k_t;

typedef enum {
    STEREO_WIENER_ESTIMATE_IDLE,
    STEREO_WIENER_ESTIMATE_UPDATED,
    STEREO_WIENER_ESTIMATE_DEFERRED,
} stereo_wiener_estimate_t;

typedef enum {
    STEREO_WIENER_BACKGROUND_ACCEPTED,
    STEREO_WIENER_BACKGROUND_GUARDED,
    STEREO_WIENER_BACKGROUND_TRANSITION,
    STEREO_WIENER_BACKGROUND_RESET,
} stereo_wiener_background_t;

typedef enum {
    STEREO_WIENER_GUARD_NONE,
    STEREO_WIENER_GUARD_LOW_LEVEL,
    STEREO_WIENER_GUARD_HIGH_LEVEL,
    STEREO_WIENER_GUARD_IMBALANCE,
    STEREO_WIENER_GUARD_CREST,
    STEREO_WIENER_GUARD_GROUP_ENERGY,
    STEREO_WIENER_GUARD_COHERENCE,
    STEREO_WIENER_GUARD_CLIPPED,
    STEREO_WIENER_GUARD_COUNT,
} stereo_wiener_guard_t;

typedef struct {
    bool applied;
    stereo_wiener_estimate_t estimate;
    stereo_wiener_background_t background;
    stereo_wiener_guard_t guard;  // First protection condition for the noise estimate.
} stereo_wiener_48k_result_t;

void stereo_wiener_48k_init(stereo_wiener_48k_t *filter);
void stereo_wiener_48k_reset(stereo_wiener_48k_t *filter);
void stereo_wiener_48k_reset_history(stereo_wiener_48k_t *filter);

/* One 20 ms block of signed little-endian PCM24 stereo in place.
 * Only eligible noise may update the model. A deferred estimate stays due.
 * Unconfirmed and foreground frames can use an existing model conservatively.
 * The capture task owns model invalidation for stale or changed inputs. */
stereo_wiener_48k_result_t stereo_wiener_48k_process(stereo_wiener_48k_t *filter,
                                                   uint8_t *packed_pcm24, bool learn_noise, bool defer_estimate);
