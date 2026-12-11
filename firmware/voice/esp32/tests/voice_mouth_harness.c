#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "voice_ui_mouth.h"

enum { FRAME_SAMPLES = 320 };

/* A harmonic source shaped by three resonances. Match RMS across vowels so
 * an amplitude-only mouth would produce identical poses for this sequence. */
static void vowel(int16_t out[FRAME_SAMPLES], double fundamental, const double formants[3], double rms)
{
    const double tau = 6.283185307179586;
    const double bandwidth[] = {80, 120, 180};
    double frame[FRAME_SAMPLES] = {0};
    for (double hz = fundamental; hz < 7900; hz += fundamental) {
        double weight = hz < 400 ? hz / 400 : 1.0;
        weight *= 1000 / (hz + 800);
        for (int k = 0; k < 3; ++k) {
            const double f = formants[k];
            const double spread = hz * bandwidth[k] / (f * f);
            const double distance = 1 - hz * hz / (f * f);
            weight /= sqrt(distance * distance + spread * spread);
        }
        for (int i = 0; i < FRAME_SAMPLES; ++i) {
            frame[i] += weight * sin(tau * hz * i / 16000 + hz / 35);
        }
    }
    double sum_squares = 0;
    for (int i = 0; i < FRAME_SAMPLES; ++i) sum_squares += frame[i] * frame[i];
    const double gain = rms / sqrt(sum_squares / FRAME_SAMPLES);
    for (int i = 0; i < FRAME_SAMPLES; ++i) out[i] = (int16_t)lround(gain * frame[i]);
}

int main(void)
{
    static const double formants[][3] = {
        {720, 1260, 2550}, {300, 2300, 3000}, {320, 850, 2250},
    };
    static const voice_mouth_pose_t poses[] = {
        VOICE_MOUTH_OPEN, VOICE_MOUTH_WIDE, VOICE_MOUTH_ROUND,
    };
    int16_t pcm[FRAME_SAMPLES] = {0};
    assert(voice_mouth_analyze(NULL, FRAME_SAMPLES) == VOICE_MOUTH_CLOSED);
    assert(voice_mouth_analyze(pcm, FRAME_SAMPLES) == VOICE_MOUTH_CLOSED);
    for (int p = 100; p <= 300; p += 25) {
        for (int i = 0; i < 3; ++i) {
            vowel(pcm, p, formants[i], 1800);
            assert(voice_mouth_analyze(pcm, FRAME_SAMPLES) == poses[i]);
            assert(voice_mouth_analyze(pcm, 40) == VOICE_MOUTH_CLOSED);
            vowel(pcm, p, formants[i], 75);
            assert(voice_mouth_analyze(pcm, FRAME_SAMPLES) == poses[i]);
        }
    }
    vowel(pcm, 125, formants[1], 900);
    assert(voice_mouth_analyze(pcm, 191) == VOICE_MOUTH_WIDE);
    vowel(pcm, 125, formants[0], 12);
    assert(voice_mouth_analyze(pcm, FRAME_SAMPLES) == VOICE_MOUTH_CLOSED);

    /* DC offset and full-scale unvoiced noise should not animate a vowel. */
    uint32_t random = 1;
    for (int i = 0; i < FRAME_SAMPLES; ++i) pcm[i] = INT16_MIN;
    assert(voice_mouth_analyze(pcm, FRAME_SAMPLES) == VOICE_MOUTH_CLOSED);
    for (int i = 0; i < FRAME_SAMPLES; ++i) {
        random = random * 1664525u + 1013904223u;
        pcm[i] = (int16_t)((int32_t)(random >> 16) - 32768);
    }
    assert(voice_mouth_analyze(pcm, FRAME_SAMPLES) == VOICE_MOUTH_CLOSED);
    memset(pcm, 0, sizeof(pcm));
    assert(voice_mouth_analyze(pcm, FRAME_SAMPLES) == VOICE_MOUTH_CLOSED);
    return 0;
}
