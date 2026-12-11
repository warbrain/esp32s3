#include "voice_ui_mouth.h"

enum {
    DECIMATED_SAMPLES = 160,
    MIN_DECIMATED_SAMPLES = 40,
    LPC_ORDER = 8,
    BIN_HZ = 100,
};

/* Three vowel contours from the LPC spectral envelope. The 100 Hz grid at
 * 8 kHz uses one complex rotation per bin and avoids per-frame trig. */
static voice_mouth_pose_t vowel_contour(const float lpc[LPC_ORDER + 1])
{
    const float step_real = 0.99691733f;
    const float step_imag = 0.07845910f;
    float bin_real = 1.0f, bin_imag = 0.0f;
    float before = 1000.0f, previous = 1000.0f;
    float low = 1000.0f, middle = 1000.0f, front = 1000.0f;
    int low_hz = 0;
    for (int hz = BIN_HZ; hz <= 3400; hz += BIN_HZ) {
        const float rotated = bin_real * step_real - bin_imag * step_imag;
        bin_imag = bin_real * step_imag + bin_imag * step_real;
        bin_real = rotated;

        float real = lpc[LPC_ORDER], imag = 0.0f;
        for (int k = LPC_ORDER - 1; k >= 0; --k) {
            const float next = lpc[k] + real * bin_real - imag * bin_imag;
            imag = real * bin_imag + imag * bin_real;
            real = next;
        }
        const float denominator = real * real + imag * imag;
        const int peak_hz = hz - BIN_HZ;
        if (previous < before && previous <= denominator) {
            if (peak_hz >= 200 && peak_hz <= 1000 && previous < low) {
                low = previous;
                low_hz = peak_hz;
            }
            if (peak_hz >= 700 && peak_hz <= 1700 && previous < middle) middle = previous;
            if (peak_hz >= 1800 && previous < front) front = previous;
        }
        before = previous;
        previous = denominator;
    }

    if (low_hz == 0 || low > 0.1f) return VOICE_MOUTH_CLOSED;
    /* High first formant marks an open vowel. With a low first formant,
     * a strong high resonance indicates spreading, otherwise rounding. */
    if (low_hz >= 700 || (low_hz >= 600 && middle >= low)) return VOICE_MOUTH_OPEN;
    if (front < 0.10f && front < 0.8f * middle) return VOICE_MOUTH_WIDE;
    return VOICE_MOUTH_ROUND;
}

voice_mouth_pose_t voice_mouth_analyze(const int16_t *pcm, size_t samples)
{
    size_t count = samples / 2;
    if (pcm == NULL || count < MIN_DECIMATED_SAMPLES) return VOICE_MOUTH_CLOSED;
    if (count > DECIMATED_SAMPLES) count = DECIMATED_SAMPLES;

    float windowed[DECIMATED_SAMPLES];
    float preceding = 0.5f * ((float)pcm[0] + pcm[1]);
    float sum = 0.0f, power = 0.0f;
    const float step = 2.0f / (float)(count - 1);
    for (size_t i = 0; i < count; ++i) {
        const float current = 0.5f * ((float)pcm[2 * i] + pcm[2 * i + 1]);
        sum += current;
        power += current * current;
        const size_t distance = i < count / 2 ? i : count - 1 - i;
        const float window = 0.08f + 0.92f * step * (float)distance;
        windowed[i] = window * (current - 0.8f * preceding);
        preceding = current;
    }
    /* Gate AC energy at roughly -60 dBFS. DC offset alone cannot open the mouth. */
    if (power - sum * sum / (float)count < 1024.0f * (float)count) return VOICE_MOUTH_CLOSED;

    float corr[LPC_ORDER + 1] = {0};
    for (size_t lag = 0; lag <= LPC_ORDER; ++lag) {
        for (size_t i = lag; i < count; ++i) corr[lag] += windowed[i] * windowed[i - lag];
    }

    /* Levinson recursion, with slight diagonal loading for periodic input. */
    float lpc[LPC_ORDER + 1] = {1.0f};
    float error = 1.001f * corr[0];
    for (int order = 1; order <= LPC_ORDER; ++order) {
        float cross = corr[order];
        for (int i = 1; i < order; ++i) cross += lpc[i] * corr[order - i];
        const float reflection = -cross / error;
        if (reflection <= -1.0f || reflection >= 1.0f) return VOICE_MOUTH_CLOSED;
        for (int left = 1, right = order - 1; left <= right; ++left, --right) {
            const float forward = lpc[left];
            const float backward = lpc[right];
            lpc[left] = forward + reflection * backward;
            lpc[right] = backward + reflection * forward;
        }
        lpc[order] = reflection;
        error *= 1.0f - reflection * reflection;
    }
    /* Noise-like consonants should not flash a strong vowel pose. */
    if (error > 0.58f * corr[0]) return VOICE_MOUTH_CLOSED;
    return vowel_contour(lpc);
}
