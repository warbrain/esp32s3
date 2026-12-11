#include "stereo_wiener_48k.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum { SAMPLE_BYTES = 3, FRAME_BYTES = 2 * SAMPLE_BYTES, BLOCK_BYTES = STEREO_WIENER_48K_FRAME_SAMPLES * FRAME_BYTES };
typedef uint8_t pcm_block_t[BLOCK_BYTES];

static void put_sample(uint8_t *pcm, int32_t sample)
{
    const uint32_t bits = (uint32_t)sample;
    pcm[0] = (uint8_t)bits;
    pcm[1] = (uint8_t)(bits >> 8);
    pcm[2] = (uint8_t)(bits >> 16);
}

static int32_t get_sample(const uint8_t *pcm)
{
    const uint32_t bits = (uint32_t)pcm[0] | (uint32_t)pcm[1] << 8 | (uint32_t)pcm[2] << 16;
    return (int32_t)(bits ^ 0x800000u) - 0x800000;
}

static void scaled_background(uint8_t *pcm, uint32_t *seed, int divisor)
{
    for (unsigned offset = 0; offset < BLOCK_BYTES; offset += SAMPLE_BYTES) {
        *seed = UINT32_C(1664525) * *seed + UINT32_C(1013904223);
        put_sample(pcm + offset, ((int32_t)(*seed >> 16) - 32768) * 3 / (4 * divisor));
    }
}

static void background(uint8_t *pcm, uint32_t *seed)
{
    scaled_background(pcm, seed, 1);
}

static double energy(const uint8_t *pcm, unsigned channel)
{
    double sum = 0.0;
    for (unsigned i = 0; i < STEREO_WIENER_48K_FRAME_SAMPLES; ++i) {
        const double sample = get_sample(pcm + i * FRAME_BYTES + channel * SAMPLE_BYTES);
        sum += sample * sample;
    }
    return sum;
}

static double gain_db(double before, double after)
{
    return 10.0 * log10(after / before);
}

static void assert_guard(stereo_wiener_48k_t *filter, const uint8_t *input,
                         stereo_wiener_guard_t guard)
{
    pcm_block_t output;
    memcpy(output, input, sizeof(output));
    const stereo_wiener_48k_result_t result = stereo_wiener_48k_process(filter, output, true, false);
    assert(result.background == STEREO_WIENER_BACKGROUND_GUARDED);
    assert(result.guard == guard && !result.applied);
    assert(result.estimate == STEREO_WIENER_ESTIMATE_IDLE && filter->observations == 0);
    assert(memcmp(input, output, sizeof(output)) == 0);
}

static void test_guard_reasons(void)
{
    stereo_wiener_48k_t filter;
    stereo_wiener_48k_init(&filter);
    pcm_block_t input = {0};
    uint32_t seed = 19;
    assert_guard(&filter, input, STEREO_WIENER_GUARD_LOW_LEVEL);

    background(input, &seed);
    for (unsigned i = 0; i < sizeof(input); i += SAMPLE_BYTES) {
        put_sample(input + i, 4 * get_sample(input + i));
    }
    assert_guard(&filter, input, STEREO_WIENER_GUARD_HIGH_LEVEL);

    background(input, &seed);
    for (unsigned i = SAMPLE_BYTES; i < sizeof(input); i += FRAME_BYTES) {
        put_sample(input + i, get_sample(input + i) / 4);
    }
    assert_guard(&filter, input, STEREO_WIENER_GUARD_IMBALANCE);

    background(input, &seed);
    put_sample(input, 220000);
    assert_guard(&filter, input, STEREO_WIENER_GUARD_CREST);

    put_sample(input, -8388608);
    assert_guard(&filter, input, STEREO_WIENER_GUARD_CLIPPED);

    for (unsigned i = 0; i < STEREO_WIENER_48K_FRAME_SAMPLES; ++i) {
        const int32_t sample = i % 2 == 0 ? 8000 : -8000;
        put_sample(input + i * FRAME_BYTES, sample);
        put_sample(input + i * FRAME_BYTES + SAMPLE_BYTES, sample);
    }
    assert_guard(&filter, input, STEREO_WIENER_GUARD_GROUP_ENERGY);

    background(input, &seed);
    for (unsigned i = 0; i < sizeof(input); i += FRAME_BYTES) {
        memcpy(input + i + SAMPLE_BYTES, input + i, SAMPLE_BYTES);
    }
    assert_guard(&filter, input, STEREO_WIENER_GUARD_COHERENCE);
}

static void test_background_transition(stereo_wiener_48k_t *filter, uint32_t *seed)
{
    pcm_block_t original;
    pcm_block_t processed;
    scaled_background(original, seed, 2);
    memcpy(processed, original, sizeof(processed));
    stereo_wiener_48k_result_t result = stereo_wiener_48k_process(filter, processed, true, false);
    assert(result.background == STEREO_WIENER_BACKGROUND_TRANSITION && !result.applied);
    assert(result.guard == STEREO_WIENER_GUARD_NONE);
    assert(memcmp(original, processed, sizeof(processed)) == 0);

    // A valid frame at the old level ends the unconfirmed transition.
    background(processed, seed);
    result = stereo_wiener_48k_process(filter, processed, true, false);
    assert(result.background == STEREO_WIENER_BACKGROUND_ACCEPTED && result.applied);

    // Three frames of a different background level establish a new reference.
    for (unsigned frame = 0; frame < 3; ++frame) {
        scaled_background(original, seed, 2);
        memcpy(processed, original, sizeof(processed));
        result = stereo_wiener_48k_process(filter, processed, true, false);
        assert(!result.applied && result.estimate == STEREO_WIENER_ESTIMATE_IDLE);
        assert(result.background == (frame < 2 ? STEREO_WIENER_BACKGROUND_TRANSITION :
                                                 STEREO_WIENER_BACKGROUND_RESET));
        assert(result.guard == STEREO_WIENER_GUARD_NONE);
        assert(memcmp(original, processed, sizeof(processed)) == 0);
    }
    assert(filter->observations == 0 && !filter->have_history);
    scaled_background(processed, seed, 2);
    result = stereo_wiener_48k_process(filter, processed, true, false);
    assert(result.background == STEREO_WIENER_BACKGROUND_ACCEPTED && !result.applied);
}

static void test_pause_and_model_invalidation(stereo_wiener_48k_t *filter, uint32_t *seed)
{
    pcm_block_t silence = {0};
    stereo_wiener_48k_bin_t bins[STEREO_WIENER_48K_BINS];
    memcpy(bins, filter->bins, sizeof(bins));
    const unsigned observations = filter->observations;
    assert(observations > 0);
    for (unsigned frame = 0; frame < 100; ++frame) {
        const stereo_wiener_48k_result_t result = stereo_wiener_48k_process(filter, silence, false, false);
        assert(!result.applied && result.estimate == STEREO_WIENER_ESTIMATE_IDLE);
        assert(result.guard == STEREO_WIENER_GUARD_LOW_LEVEL);
        assert(result.background == STEREO_WIENER_BACKGROUND_GUARDED);
    }
    stereo_wiener_48k_reset_history(filter);
    assert(filter->observations == observations && !filter->have_history);
    assert(memcmp(bins, filter->bins, sizeof(bins)) == 0);

    pcm_block_t input, processed;
    background(input, seed);
    memcpy(processed, input, sizeof(processed));
    assert(stereo_wiener_48k_process(filter, processed, false, false).applied);

    stereo_wiener_48k_reset(filter);
    memcpy(processed, input, sizeof(processed));
    assert(!stereo_wiener_48k_process(filter, processed, false, false).applied);
    assert(filter->observations == 0 && !filter->have_history);
    assert(memcmp(input, processed, sizeof(processed)) == 0);
}

static void test_cold_capture_with_short_preroll(void)
{
    stereo_wiener_48k_t filter;
    stereo_wiener_48k_init(&filter);
    pcm_block_t frame;
    uint32_t seed = 0x276u;
    unsigned updates = 0;
    /* The 12-frame ready buffer loses four old quiet frames while VAD
     * detects onset. The two newest quiet frames are protected for speech. */
    for (unsigned i = 0; i < 6; ++i) {
        background(frame, &seed);
        const stereo_wiener_48k_result_t result = stereo_wiener_48k_process(&filter, frame, true, false);
        updates += result.estimate == STEREO_WIENER_ESTIMATE_UPDATED;
    }
    assert(updates == 3);

    background(frame, &seed);
    for (unsigned i = 0; i < BLOCK_BYTES; i += SAMPLE_BYTES)
        put_sample(frame + i, 4 * get_sample(frame + i));
    const stereo_wiener_48k_result_t foreground = stereo_wiener_48k_process(&filter, frame, false, false);
    assert(foreground.applied && foreground.guard == STEREO_WIENER_GUARD_HIGH_LEVEL);
    assert(foreground.estimate == STEREO_WIENER_ESTIMATE_IDLE);
}

int main(void)
{
    test_guard_reasons();
    test_cold_capture_with_short_preroll();
    stereo_wiener_48k_t filter;
    stereo_wiener_48k_init(&filter);
    pcm_block_t unfiltered = {0};
    pcm_block_t processed = {0};
    const stereo_wiener_48k_result_t silence = stereo_wiener_48k_process(&filter, processed, true, false);
    assert(!silence.applied && silence.estimate == STEREO_WIENER_ESTIMATE_IDLE);
    assert(silence.background == STEREO_WIENER_BACKGROUND_GUARDED);
    assert(memcmp(unfiltered, processed, BLOCK_BYTES) == 0);

    uint32_t seed = 42;
    double before[2] = {0};
    double after[2] = {0};
    for (unsigned frame = 0; frame < 64; ++frame) {
        if (frame == 4) {
            // A brief pause between estimates must not restart the initial training window.
            memset(processed, 0, sizeof(processed));
            const stereo_wiener_48k_result_t guard = stereo_wiener_48k_process(&filter, processed, false, false);
            assert(guard.background == STEREO_WIENER_BACKGROUND_GUARDED && !guard.applied);
            assert(filter.observations == 2);
        }
        background(unfiltered, &seed);
        memcpy(processed, unfiltered, BLOCK_BYTES);
        const stereo_wiener_48k_result_t result = stereo_wiener_48k_process(&filter, processed, true, false);
        assert(result.estimate ==
               (frame % 4 == 0 || frame == 2 ? STEREO_WIENER_ESTIMATE_UPDATED : STEREO_WIENER_ESTIMATE_IDLE));
        if (frame < 5) {
            assert(!result.applied);
            assert(memcmp(unfiltered, processed, BLOCK_BYTES) == 0);
        } else {
            assert(result.applied);
            for (unsigned channel = 0; channel < 2; ++channel) {
                before[channel] += energy(unfiltered, channel);
                after[channel] += energy(processed, channel);
            }
        }
    }
    for (unsigned channel = 0; channel < 2; ++channel) {
        assert(after[channel] > 0.50 * before[channel]);
        assert(after[channel] < 0.85 * before[channel]);
    }
    printf("stationary noise: left %.2f dB, right %.2f dB\n",
           gain_db(before[0], after[0]), gain_db(before[1], after[1]));

    // A small change in one channel must appear there at the same sample,
    // even when the other channel and filter state are already active.
    stereo_wiener_48k_t second = filter;
    background(unfiltered, &seed);
    memcpy(processed, unfiltered, BLOCK_BYTES);
    const unsigned marker = 503;
    uint8_t *sample = processed + marker * FRAME_BYTES;
    put_sample(sample, get_sample(sample) + 1024);
    assert(stereo_wiener_48k_process(&filter, unfiltered, true, false).applied);
    assert(stereo_wiener_48k_process(&second, processed, true, false).applied);
    for (unsigned i = 0; i < STEREO_WIENER_48K_FRAME_SAMPLES; ++i) {
        assert(get_sample(unfiltered + i * FRAME_BYTES + SAMPLE_BYTES) ==
               get_sample(processed + i * FRAME_BYTES + SAMPLE_BYTES));
        const int32_t difference = get_sample(processed + i * FRAME_BYTES) - get_sample(unfiltered + i * FRAME_BYTES);
        if (i == marker) assert(difference > 512);
        if (i < marker || i >= marker + STEREO_WIENER_48K_TAPS) assert(difference == 0);
    }

    // Backpressure leaves one estimate pending while both channels keep using the learned FIR.
    const unsigned frames_until_estimate = filter.frames_until_estimate;
    float learned_taps[STEREO_WIENER_48K_TAPS];
    stereo_wiener_48k_bin_t learned_bins[STEREO_WIENER_48K_BINS];
    memcpy(learned_taps, filter.target, sizeof(learned_taps));
    memcpy(learned_bins, filter.bins, sizeof(learned_bins));
    for (unsigned frame = 0; frame < 9; ++frame) {
        background(unfiltered, &seed);
        memcpy(processed, unfiltered, BLOCK_BYTES);
        const stereo_wiener_48k_result_t result = stereo_wiener_48k_process(&filter, processed, true, true);
        assert(result.applied);
        assert(result.estimate ==
               (frame >= frames_until_estimate ? STEREO_WIENER_ESTIMATE_DEFERRED : STEREO_WIENER_ESTIMATE_IDLE));
        assert(memcmp(learned_taps, filter.taps, sizeof(learned_taps)) == 0);
        assert(memcmp(learned_bins, filter.bins, sizeof(learned_bins)) == 0);
        for (unsigned channel = 0; channel < 2; ++channel)
            assert(energy(processed, channel) < 0.85 * energy(unfiltered, channel));
    }
    assert(filter.frames_until_estimate == 0);
    background(processed, &seed);
    const stereo_wiener_48k_result_t resumed = stereo_wiener_48k_process(&filter, processed, true, false);
    assert(resumed.applied && resumed.estimate == STEREO_WIENER_ESTIMATE_UPDATED);
    assert(filter.frames_until_estimate == 3);
    assert(memcmp(learned_bins, filter.bins, sizeof(learned_bins)) != 0);

    // A transient between correlation group boundaries passes through intact.
    background(unfiltered, &seed);
    put_sample(unfiltered + 117 * FRAME_BYTES, 1000000);
    memcpy(processed, unfiltered, BLOCK_BYTES);
    memcpy(learned_bins, filter.bins, sizeof(learned_bins));
    filter.frames_until_estimate = 0;
    const stereo_wiener_48k_result_t transient = stereo_wiener_48k_process(&filter, processed, true, true);
    assert(!transient.applied && transient.estimate == STEREO_WIENER_ESTIMATE_IDLE);
    assert(transient.background == STEREO_WIENER_BACKGROUND_GUARDED);
    assert(transient.guard == STEREO_WIENER_GUARD_CREST);
    assert(memcmp(unfiltered, processed, BLOCK_BYTES) == 0);
    assert(!filter.have_history && filter.frames_until_estimate == 0);
    assert(memcmp(filter.bins, learned_bins, sizeof(learned_bins)) == 0);

    // Equal output with different stale histories proves that the gap is not bridged.
    stereo_wiener_48k_t after_gap = filter;
    memset(after_gap.history, 0, sizeof(after_gap.history));
    background(unfiltered, &seed);
    memcpy(processed, unfiltered, BLOCK_BYTES);
    assert(stereo_wiener_48k_process(&filter, unfiltered, true, true).applied);
    assert(stereo_wiener_48k_process(&after_gap, processed, true, true).applied);
    assert(memcmp(unfiltered, processed, BLOCK_BYTES) == 0);

    // A weak signal with near-zero zero-lag correlation remains coherent at
    // the inter-mic travel delay. Its level can overlap the noise floor.
    const float step = 6.283185307179586f / 12.0f;
    for (unsigned i = 0; i < STEREO_WIENER_48K_FRAME_SAMPLES; ++i) {
        put_sample(unfiltered + i * FRAME_BYTES, (int32_t)(20000.0f * sinf(step * (float)i)));
        put_sample(unfiltered + i * FRAME_BYTES + SAMPLE_BYTES,
                   (int32_t)(20000.0f * sinf(step * ((float)i - 3.0f))));
    }
    second.frames_until_estimate = 0;
    stereo_wiener_48k_reset_history(&second);
    memcpy(learned_bins, second.bins, sizeof(learned_bins));
    double foreground_before = 0.0, foreground_after = 0.0;
    for (unsigned frame = 0; frame < 100; ++frame) {
        memcpy(processed, unfiltered, BLOCK_BYTES);
        const stereo_wiener_48k_result_t weak = stereo_wiener_48k_process(&second, processed, false, false);
        assert(weak.applied && weak.estimate == STEREO_WIENER_ESTIMATE_IDLE);
        assert(weak.background == STEREO_WIENER_BACKGROUND_GUARDED);
        assert(weak.guard == STEREO_WIENER_GUARD_COHERENCE);
        const double input = energy(unfiltered, 0);
        const double output = energy(processed, 0);
        assert(output > 0.80 * input && output < input);
        foreground_before += input;
        foreground_after += output;
    }
    assert(memcmp(learned_bins, second.bins, sizeof(learned_bins)) == 0);
    assert(second.frames_until_estimate == 0);
    printf("weak coherent foreground, 100 frames: %.2f dB with zero model updates\n",
           gain_db(foreground_before, foreground_after));

    // High-level but balanced foreground reuses the same bounded correction.
    background(unfiltered, &seed);
    for (unsigned i = 0; i < BLOCK_BYTES; i += SAMPLE_BYTES) {
        put_sample(unfiltered + i, 4 * get_sample(unfiltered + i));
    }
    memcpy(processed, unfiltered, BLOCK_BYTES);
    const stereo_wiener_48k_result_t strong = stereo_wiener_48k_process(&second, processed, false, false);
    assert(strong.applied && strong.guard == STEREO_WIENER_GUARD_HIGH_LEVEL);
    assert(strong.estimate == STEREO_WIENER_ESTIMATE_IDLE);
    assert(energy(processed, 0) > 0.80 * energy(unfiltered, 0));

    put_sample(unfiltered, 8388607);
    memcpy(processed, unfiltered, BLOCK_BYTES);
    const stereo_wiener_48k_result_t clipped = stereo_wiener_48k_process(&second, processed, true, false);
    assert(!clipped.applied && clipped.guard == STEREO_WIENER_GUARD_CLIPPED);
    assert(memcmp(unfiltered, processed, BLOCK_BYTES) == 0);

    background(processed, &seed);
    assert(stereo_wiener_48k_process(&second, processed, true, false).applied);
    test_pause_and_model_invalidation(&second, &seed);
    test_background_transition(&filter, &seed);
    stereo_wiener_48k_reset(&filter);

    // Startup under load stays unfiltered until enough fresh background has been observed.
    for (unsigned frame = 0; frame < 8; ++frame) {
        background(unfiltered, &seed);
        memcpy(processed, unfiltered, BLOCK_BYTES);
        const stereo_wiener_48k_result_t result = stereo_wiener_48k_process(&filter, processed, true, true);
        assert(!result.applied);
        assert(result.estimate == STEREO_WIENER_ESTIMATE_DEFERRED);
        assert(memcmp(unfiltered, processed, BLOCK_BYTES) == 0);
    }
    assert(filter.observations == 0);
    for (unsigned frame = 0; frame < 6; ++frame) {
        background(unfiltered, &seed);
        memcpy(processed, unfiltered, BLOCK_BYTES);
        const stereo_wiener_48k_result_t result = stereo_wiener_48k_process(&filter, processed, true, false);
        assert(result.estimate ==
               (frame % 2 == 0 ? STEREO_WIENER_ESTIMATE_UPDATED : STEREO_WIENER_ESTIMATE_IDLE));
        assert(result.applied == (frame == 5));
        if (!result.applied) assert(memcmp(unfiltered, processed, BLOCK_BYTES) == 0);
    }
    return 0;
}
