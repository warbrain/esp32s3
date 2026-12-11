#include "stereo_wiener_48k.h"

#include <math.h>
#include <string.h>

enum {
    PCM24_BYTES = 3,
    STEREO_FRAME_BYTES = 2 * PCM24_BYTES,
    PCM24_MIN = -8388608,
    PCM24_MAX = 8388607,
    ESTIMATE_STARTUP_INTERVAL = 2,
    ESTIMATE_REFRESH_INTERVAL = 4,
    MIN_BACKGROUND_OBSERVATIONS = 3,
    BACKGROUND_TRANSITION_FRAMES = 3, // Confirm a new level over 60 ms.
    GAIN_STEP_FRAMES = 32,
    CORRELATION_GROUP = 4,
};

_Static_assert(STEREO_WIENER_48K_FRAME_SAMPLES % GAIN_STEP_FRAMES == 0, "Integral gain ramp");
_Static_assert(STEREO_WIENER_48K_FRAME_SAMPLES % CORRELATION_GROUP == 0, "Integral correlation groups");

static inline int32_t unpack_pcm24(const uint8_t *pcm)
{
    const uint32_t bits = (uint32_t)pcm[0] | (uint32_t)pcm[1] << 8 | (uint32_t)pcm[2] << 16;
    return (int32_t)(bits ^ 0x800000u) - 0x800000;
}

static inline void pack_pcm24(uint8_t *pcm, float sample)
{
    int32_t rounded;
    if (sample >= (float)PCM24_MAX) {
        rounded = PCM24_MAX;
    } else if (sample <= (float)PCM24_MIN) {
        rounded = PCM24_MIN;
    } else {
        rounded = (int32_t)(sample + (sample < 0.0f ? -0.5f : 0.5f));
    }
    const uint32_t bits = (uint32_t)rounded;
    pcm[0] = (uint8_t)bits;
    pcm[1] = (uint8_t)(bits >> 8);
    pcm[2] = (uint8_t)(bits >> 16);
}

/* A four-sample average is used only for the speech guard. The FIR always
 * receives the original samples, with identical coefficients on both mics. */
static stereo_wiener_guard_t background_power(const uint8_t *pcm, float *power)
{
    // Signed PCM24 fits exactly in float. Keep sample sums in PCM units and
    // apply the squared 2^-23 normalization to the aggregate thresholds.
    const float power_scale = 0x1p-46f;
    float left_sum = 0.0f, right_sum = 0.0f;
    float left_sq = 0.0f, right_sq = 0.0f;
    float left_group_sq = 0.0f, right_group_sq = 0.0f;
    float left_peak = 0.0f, right_peak = 0.0f;
    float left_prev = 0.0f, right_prev = 0.0f;
    float left_older = 0.0f, right_older = 0.0f;
    float cross[5] = {0};
    const unsigned groups = STEREO_WIENER_48K_FRAME_SAMPLES / CORRELATION_GROUP;
    for (unsigned i = 0; i < groups; ++i) {
        float left_group = 0.0f, right_group = 0.0f;
        for (unsigned j = 0; j < CORRELATION_GROUP; ++j) {
            const float left = (float)unpack_pcm24(pcm);
            const float right = (float)unpack_pcm24(pcm + PCM24_BYTES);
            if (fabsf(left) > left_peak) left_peak = fabsf(left);
            if (fabsf(right) > right_peak) right_peak = fabsf(right);
            left_group += left;
            right_group += right;
            left_sq += left * left;
            right_sq += right * right;
            pcm += STEREO_FRAME_BYTES;
        }
        left_group *= 1.0f / CORRELATION_GROUP;
        right_group *= 1.0f / CORRELATION_GROUP;
        left_sum += left_group;
        right_sum += right_group;
        left_group_sq += left_group * left_group;
        right_group_sq += right_group * right_group;
        cross[0] += left_group * right_group;
        cross[1] += left_prev * right_group;
        cross[2] += left_group * right_prev;
        cross[3] += left_older * right_group;
        cross[4] += left_group * right_older;
        left_older = left_prev;
        right_older = right_prev;
        left_prev = left_group;
        right_prev = right_group;
    }
    const float left_mean = left_sum / groups;
    const float right_mean = right_sum / groups;
    const float left_power = left_sq / STEREO_WIENER_48K_FRAME_SAMPLES - left_mean * left_mean;
    const float right_power = right_sq / STEREO_WIENER_48K_FRAME_SAMPLES - right_mean * right_mean;
    const float stronger = left_power > right_power ? left_power : right_power;
    const float weaker = left_power < right_power ? left_power : right_power;
    if (left_peak >= PCM24_MAX || right_peak >= PCM24_MAX) return STEREO_WIENER_GUARD_CLIPPED;
    if (weaker < 2.0e-9f / power_scale) return STEREO_WIENER_GUARD_LOW_LEVEL;
    if (weaker < 0.125f * stronger) return STEREO_WIENER_GUARD_IMBALANCE;
    if (left_peak * left_peak > 16.0f * left_power || right_peak * right_peak > 16.0f * right_power) {
        return STEREO_WIENER_GUARD_CREST;
    }
    const float left_group_power = left_group_sq / groups - left_mean * left_mean;
    const float right_group_power = right_group_sq / groups - right_mean * right_mean;
    if (left_group_power <= 2.0e-10f / power_scale || right_group_power <= 2.0e-10f / power_scale) {
        return STEREO_WIENER_GUARD_GROUP_ENERGY;
    }
    if (stronger > 1.6e-5f / power_scale) return STEREO_WIENER_GUARD_HIGH_LEVEL;
    const float correlation_power = left_group_power * right_group_power;
    for (unsigned i = 0; i < 5; ++i) {
        const float covariance = cross[i] / groups - left_mean * right_mean;
        // Reject coherent signals around 0, ±4 and ±8 samples at 48 kHz.
        if (covariance * covariance > 0.16f * correlation_power) return STEREO_WIENER_GUARD_COHERENCE;
    }
    *power = (0.5f * power_scale) * (left_power + right_power);
    return STEREO_WIENER_GUARD_NONE;
}

static void transform(stereo_wiener_48k_t *filter, bool inverse)
{
    stereo_wiener_48k_complex_t *data = filter->spectrum;
    for (unsigned i = 1, reversed = 0; i < STEREO_WIENER_48K_FFT_SIZE; ++i) {
        unsigned bit = STEREO_WIENER_48K_FFT_SIZE / 2;
        while (reversed & bit) {
            reversed ^= bit;
            bit >>= 1;
        }
        reversed ^= bit;
        if (i < reversed) {
            const stereo_wiener_48k_complex_t value = data[i];
            data[i] = data[reversed];
            data[reversed] = value;
        }
    }
    for (unsigned span = 2; span <= STEREO_WIENER_48K_FFT_SIZE; span *= 2) {
        const unsigned stride = STEREO_WIENER_48K_FFT_SIZE / span;
        const unsigned half = span / 2;
        for (unsigned start = 0; start < STEREO_WIENER_48K_FFT_SIZE; start += span) {
            for (unsigned k = 0; k < half; ++k) {
                const stereo_wiener_48k_complex_t w = filter->twiddle[k * stride];
                const float wi = inverse ? -w.imag : w.imag;
                const stereo_wiener_48k_complex_t a = data[start + k];
                const stereo_wiener_48k_complex_t b = data[start + k + half];
                const float real = w.real * b.real - wi * b.imag;
                const float imag = w.real * b.imag + wi * b.real;
                data[start + k] = (stereo_wiener_48k_complex_t){a.real + real, a.imag + imag};
                data[start + k + half] = (stereo_wiener_48k_complex_t){a.real - real, a.imag - imag};
            }
        }
    }
}

void stereo_wiener_48k_reset_history(stereo_wiener_48k_t *filter)
{
    filter->transition_frames = 0;
    filter->have_history = false;
}

void stereo_wiener_48k_reset(stereo_wiener_48k_t *filter)
{
    stereo_wiener_48k_reset_history(filter);
    filter->previous_background_power = 0.0f;
    filter->transition_power = 0.0f;
    filter->frames_until_estimate = 0;
    filter->observations = 0;
}

void stereo_wiener_48k_init(stereo_wiener_48k_t *filter)
{
    const float phase_step = 6.283185307179586f / STEREO_WIENER_48K_FFT_SIZE;
    for (unsigned i = 0; i < STEREO_WIENER_48K_FFT_SIZE; ++i) {
        const float phase = phase_step * (float)i;
        const float cosine = cosf(phase);
        filter->window[i] = 0.5f * (1.0f - cosine) / -PCM24_MIN;
        if (i < STEREO_WIENER_48K_FFT_SIZE / 2) {
            filter->twiddle[i] = (stereo_wiener_48k_complex_t){cosine, -sinf(phase)};
        }
    }
    stereo_wiener_48k_reset(filter);
}

static void load_spectrum(stereo_wiener_48k_t *filter, const uint8_t *pcm)
{
    // A single complex FFT carries the two real channels of a centered window.
    pcm += (STEREO_WIENER_48K_FRAME_SAMPLES - STEREO_WIENER_48K_FFT_SIZE) / 2 * STEREO_FRAME_BYTES;
    for (unsigned i = 0; i < STEREO_WIENER_48K_FFT_SIZE; ++i) {
        const float window = filter->window[i];
        filter->spectrum[i] = (stereo_wiener_48k_complex_t){
            (float)unpack_pcm24(pcm) * window,
            (float)unpack_pcm24(pcm + PCM24_BYTES) * window,
        };
        pcm += STEREO_FRAME_BYTES;
    }
}

static void estimate_spectra(stereo_wiener_48k_t *filter)
{
    transform(filter, false);
    const float update = 0.25f;
    for (unsigned k = 0; k < STEREO_WIENER_48K_BINS; ++k) {
        const unsigned mirror = (STEREO_WIENER_48K_FFT_SIZE - k) & (STEREO_WIENER_48K_FFT_SIZE - 1);
        const stereo_wiener_48k_complex_t a = filter->spectrum[k];
        const stereo_wiener_48k_complex_t b = filter->spectrum[mirror];
        const float left_re = 0.5f * (a.real + b.real);
        const float left_im = 0.5f * (a.imag - b.imag);
        const float right_re = 0.5f * (a.imag + b.imag);
        const float right_im = 0.5f * (b.real - a.real);
        const stereo_wiener_48k_bin_t observed = {
            .left_power = left_re * left_re + left_im * left_im,
            .right_power = right_re * right_re + right_im * right_im,
            .cross = {left_re * right_re + left_im * right_im, left_im * right_re - left_re * right_im},
        };
        stereo_wiener_48k_bin_t *bin = &filter->bins[k];
        if (filter->observations == 0) {
            *bin = observed;
        } else {
            bin->left_power += update * (observed.left_power - bin->left_power);
            bin->right_power += update * (observed.right_power - bin->right_power);
            bin->cross.real += update * (observed.cross.real - bin->cross.real);
            bin->cross.imag += update * (observed.cross.imag - bin->cross.imag);
        }
    }
    if (filter->observations < MIN_BACKGROUND_OBSERVATIONS) ++filter->observations;
}

static float wiener_gain(const stereo_wiener_48k_bin_t *bin)
{
    if (bin->left_power < 1.0e-12f || bin->right_power < 1.0e-12f) return 1.0f;
    const float cross_squared = bin->cross.real * bin->cross.real + bin->cross.imag * bin->cross.imag;
    const float coherence = cross_squared / (bin->left_power * bin->right_power);
    const float gain_floor = 0.75f; // Leave headroom above -3 dB after FIR reconstruction.
    if (coherence < gain_floor) return gain_floor;
    return coherence > 1.0f ? 1.0f : coherence;
}

static void build_target(stereo_wiener_48k_t *filter)
{
    stereo_wiener_48k_complex_t *cepstrum = filter->spectrum;
    for (unsigned k = 0; k < STEREO_WIENER_48K_BINS; ++k) {
        cepstrum[k] = (stereo_wiener_48k_complex_t){logf(wiener_gain(&filter->bins[k])), 0.0f};
        if (k > 0 && k < STEREO_WIENER_48K_FFT_SIZE / 2) {
            cepstrum[STEREO_WIENER_48K_FFT_SIZE - k] = cepstrum[k];
        }
    }
    transform(filter, true);

    // Taper the real cepstrum before reconstructing a short minimum-phase FIR.
    float *target = filter->target;
    target[0] = expf(cepstrum[0].real / STEREO_WIENER_48K_FFT_SIZE);
    for (unsigned i = 1; i < STEREO_WIENER_48K_TAPS; ++i) {
        float sum = 0.0f;
        for (unsigned k = 1; k <= i; ++k) {
            const float taper = 1.0f - (float)k / STEREO_WIENER_48K_TAPS;
            sum += (float)k * taper * cepstrum[k].real * target[i - k];
        }
        target[i] = (2.0f / STEREO_WIENER_48K_FFT_SIZE) * sum / (float)i;
    }
}

static void apply_filter(stereo_wiener_48k_t *filter, uint8_t *pcm, float amount)
{
    if (!filter->have_history) {
        const float left = (float)unpack_pcm24(pcm);
        const float right = (float)unpack_pcm24(pcm + PCM24_BYTES);
        for (unsigned i = 0; i < 2 * STEREO_WIENER_48K_TAPS; ++i) {
            filter->history[i][0] = left;
            filter->history[i][1] = right;
        }
        filter->history_pos = 0;
        filter->have_history = true;
        filter->taps[0] = 1.0f;
        memset(filter->taps + 1, 0, sizeof(filter->taps) - sizeof(filter->taps[0]));
    }
    const float step = (float)GAIN_STEP_FRAMES / STEREO_WIENER_48K_FRAME_SAMPLES;
    float destination[STEREO_WIENER_48K_TAPS];
    float tap_step[STEREO_WIENER_48K_TAPS];
    for (unsigned k = 0; k < STEREO_WIENER_48K_TAPS; ++k) {
        const float identity = k == 0 ? 1.0f : 0.0f;
        destination[k] = amount * filter->target[k] + (1.0f - amount) * identity;
        tap_step[k] = step * (destination[k] - filter->taps[k]);
    }
    unsigned pos = filter->history_pos;
    for (unsigned block = 0; block < STEREO_WIENER_48K_FRAME_SAMPLES; block += GAIN_STEP_FRAMES) {
        for (unsigned k = 0; k < STEREO_WIENER_48K_TAPS; ++k) {
            filter->taps[k] += tap_step[k];
        }
        for (unsigned i = 0; i < GAIN_STEP_FRAMES; ++i) {
            const float left = (float)unpack_pcm24(pcm);
            const float right = (float)unpack_pcm24(pcm + PCM24_BYTES);
            filter->history[pos][0] = filter->history[pos + STEREO_WIENER_48K_TAPS][0] = left;
            filter->history[pos][1] = filter->history[pos + STEREO_WIENER_48K_TAPS][1] = right;
            const float (*history)[2] = filter->history + pos + STEREO_WIENER_48K_TAPS;
            float filtered_left = 0.0f, filtered_right = 0.0f;
            for (int k = 0; k < STEREO_WIENER_48K_TAPS; ++k) {
                const float tap = filter->taps[k];
                filtered_left += tap * history[-k][0];
                filtered_right += tap * history[-k][1];
            }
            pack_pcm24(pcm, filtered_left);
            pack_pcm24(pcm + PCM24_BYTES, filtered_right);
            pcm += STEREO_FRAME_BYTES;
            pos = (pos + 1) & (STEREO_WIENER_48K_TAPS - 1);
        }
    }
    filter->history_pos = pos;
    memcpy(filter->taps, destination, sizeof(filter->taps));
}

static bool matching_background_power(float power, float reference)
{
    return power <= 1.6f * reference && reference <= 1.6f * power;
}

stereo_wiener_48k_result_t stereo_wiener_48k_process(stereo_wiener_48k_t *filter,
                                                   uint8_t *packed_pcm24, bool learn_noise, bool defer_estimate)
{
    float power = 0.0f;
    const stereo_wiener_guard_t guard = background_power(packed_pcm24, &power);
    const bool model_ready = filter->observations == MIN_BACKGROUND_OBSERVATIONS;
    if (!learn_noise || guard != STEREO_WIENER_GUARD_NONE) {
        filter->transition_frames = 0;
        const bool apply = model_ready && (guard == STEREO_WIENER_GUARD_NONE ||
                                          guard == STEREO_WIENER_GUARD_HIGH_LEVEL ||
                                          guard == STEREO_WIENER_GUARD_COHERENCE);
        if (apply) {
            // Blend towards unity to preserve foreground level on both channels.
            apply_filter(filter, packed_pcm24, 0.25f);
        } else {
            filter->have_history = false;
        }
        return (stereo_wiener_48k_result_t){
            .applied = apply,
            .background = guard == STEREO_WIENER_GUARD_NONE ? STEREO_WIENER_BACKGROUND_ACCEPTED :
                                                            STEREO_WIENER_BACKGROUND_GUARDED,
            .guard = guard,
        };
    }
    const float previous = filter->previous_background_power;
    if (previous > 0.0f && !matching_background_power(power, previous)) {
        if (filter->transition_frames == 0 || !matching_background_power(power, filter->transition_power)) {
            filter->transition_power = power;
            filter->transition_frames = 1;
        } else if (++filter->transition_frames >= BACKGROUND_TRANSITION_FRAMES) {
            stereo_wiener_48k_reset(filter);
            filter->previous_background_power = power;
            return (stereo_wiener_48k_result_t){.background = STEREO_WIENER_BACKGROUND_RESET};
        }
        filter->have_history = false;
        return (stereo_wiener_48k_result_t){.background = STEREO_WIENER_BACKGROUND_TRANSITION};
    }
    filter->previous_background_power = power;
    filter->transition_frames = 0;

    const bool estimate_due = filter->frames_until_estimate == 0;
    const bool update = estimate_due && !defer_estimate;
    stereo_wiener_48k_result_t result = {
        .applied = model_ready,
        .background = STEREO_WIENER_BACKGROUND_ACCEPTED,
    };
    if (update) load_spectrum(filter, packed_pcm24);
    if (model_ready) apply_filter(filter, packed_pcm24, 1.0f);
    if (update) {
        estimate_spectra(filter);
        if (filter->observations == MIN_BACKGROUND_OBSERVATIONS) {
            build_target(filter);
            filter->frames_until_estimate = ESTIMATE_REFRESH_INTERVAL - 1;
        } else {
            // Prime on five eligible frames so the short VAD pre-roll can establish a model.
            filter->frames_until_estimate = ESTIMATE_STARTUP_INTERVAL - 1;
        }
        result.estimate = STEREO_WIENER_ESTIMATE_UPDATED;
    } else if (estimate_due) {
        result.estimate = STEREO_WIENER_ESTIMATE_DEFERRED;
    } else {
        --filter->frames_until_estimate;
    }
    return result;
}
