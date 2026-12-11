#include "voice_barge.h"

#include <stddef.h>
#include <string.h>

#include "board_audio.h"
#include "esp_aec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vad.h"
#include "voice_barge_policy.h"

enum { AEC_SAMPLES = VOICE_BARGE_AEC_SAMPLES };

typedef struct {
    aec_handle_t *aec;
    vad_handle_t vad;
    voice_barge_policy_t policy;
    size_t used;
    bool previous_valid;
    uint32_t previous_ended_us;
    struct {
        unsigned timing_gaps;
        unsigned reference_misses;
        unsigned monitor_pauses;
        unsigned processed;
        unsigned vad_positive;
        unsigned echo_armed;
        unsigned peak_verified;
        unsigned peak_candidates;
    } stats;
    int16_t previous[BOARD_AUDIO_FRAME_SAMPLES];
    int16_t reference[BOARD_AUDIO_FRAME_SAMPLES];
    _Alignas(16) int16_t mic_frame[AEC_SAMPLES];
    _Alignas(16) int16_t ref_frame[AEC_SAMPLES];
    _Alignas(16) int16_t clean[AEC_SAMPLES];
} voice_barge_t;

static const char *TAG = "voice_barge";

static void destroy_detector(voice_barge_t *d)
{
    if (d->aec) aec_destroy(d->aec);
    if (d->vad) vad_destroy(d->vad);
    heap_caps_free(d);
}

static voice_barge_t *create_detector(void)
{
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    voice_barge_t *d = heap_caps_aligned_calloc(16, 1, sizeof(*d), caps);
    if (!d) return NULL;
    aec_config_t config = {
        .mic_num = 1, .ref_num = 1, .out_num = 1, .filter_length = 4,
        .sample_rate = BOARD_AUDIO_VOICE_RATE, .caps = caps,
        .mode = AEC_MODE_FD_LOW_COST, .nlp_level = AEC_NLP_LEVEL_AGGR,
    };
    d->aec = aec_create_from_config(&config);
    d->vad = vad_create(VAD_MODE_3);
    if (d->aec && d->vad && aec_get_chunksize(d->aec) == AEC_SAMPLES) return d;
    destroy_detector(d);
    return NULL;
}

static uint64_t signal_power(const int16_t *samples, size_t count)
{
    uint64_t result = 0;
    for (size_t i = 0; i < count; ++i) result += (int32_t)samples[i] * samples[i];
    return result;
}

static bool audible_reference(uint32_t ended_us)
{
    int16_t reference[BOARD_AUDIO_FRAME_SAMPLES];
    /* A 20 ms old frame has a completed corresponding TX descriptor. */
    return board_audio_echo_reference(ended_us - BOARD_AUDIO_FRAME_MS * 1000u, reference) &&
        signal_power(reference, BOARD_AUDIO_FRAME_SAMPLES) >= BOARD_AUDIO_FRAME_SAMPLES * 160u * 160u;
}

static bool feed_previous(voice_barge_t *d)
{
    size_t offset = 0;
    bool detected = false;
    while (offset < BOARD_AUDIO_FRAME_SAMPLES) {
        size_t take = AEC_SAMPLES - d->used;
        if (take > BOARD_AUDIO_FRAME_SAMPLES - offset) take = BOARD_AUDIO_FRAME_SAMPLES - offset;
        memcpy(d->mic_frame + d->used, d->previous + offset, take * sizeof(int16_t));
        memcpy(d->ref_frame + d->used, d->reference + offset, take * sizeof(int16_t));
        offset += take;
        d->used += take;
        if (d->used == AEC_SAMPLES) {
            const uint64_t input_power = signal_power(d->mic_frame, AEC_SAMPLES);
            const uint64_t reference_power = signal_power(d->ref_frame, AEC_SAMPLES);
            aec_process(d->aec, d->mic_frame, d->ref_frame, d->clean);
            unsigned voiced = 0;
            for (unsigned i = 0; i + 160 <= AEC_SAMPLES; i += 160) {
                voiced += vad_process(d->vad, d->clean + i, BOARD_AUDIO_VOICE_RATE, 10) == VAD_SPEECH;
            }
            const bool near_speech = voiced >= 2;
            detected = voice_barge_policy_push(&d->policy, near_speech, reference_power, input_power,
                                                signal_power(d->clean, AEC_SAMPLES));
            ++d->stats.processed;
            d->stats.vad_positive += near_speech;
            d->stats.echo_armed += voice_barge_policy_armed(&d->policy);
            if (d->stats.peak_verified < d->policy.verified) d->stats.peak_verified = d->policy.verified;
            const unsigned candidates = voice_barge_policy_candidates(&d->policy);
            if (d->stats.peak_candidates < candidates) d->stats.peak_candidates = candidates;
            d->used = 0;
        }
    }
    return detected;
}

bool voice_barge_observe(const int16_t *mic, uint32_t ended_us, uint32_t now_ms)
{
    static voice_barge_t *d;
    static voice_barge_resources_t resources;
    const unsigned internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    if (!mic) {
        if (voice_barge_resources_quiet(&resources, now_ms) && d) {
            ESP_LOGI(TAG, "AEC summary: processed=%u timing_gaps=%u reference_misses=%u pauses=%u vad_positive=%u "
                     "echo_armed=%u peak_verified=%u peak_candidates=%u",
                     d->stats.processed, d->stats.timing_gaps, d->stats.reference_misses, d->stats.monitor_pauses,
                     d->stats.vad_positive, d->stats.echo_armed, d->stats.peak_verified, d->stats.peak_candidates);
            destroy_detector(d);
            d = NULL;
            ESP_LOGI(TAG, "AEC released; internal=%u largest=%u",
                     (unsigned)heap_caps_get_free_size(internal), (unsigned)heap_caps_get_largest_free_block(internal));
        }
        if (d) {
            d->stats.monitor_pauses += d->previous_valid;
            d->previous_valid = false;
            d->used = 0;
            d->policy = (voice_barge_policy_t){0};
        }
        return false;
    }
    resources.last_active_ms = now_ms;
    if (!d) {
        if (!voice_barge_resources_allow_attempt(&resources, now_ms) || !audible_reference(ended_us)) return false;
        const unsigned before = heap_caps_get_free_size(internal);
        d = create_detector();
        voice_barge_resources_note_attempt(&resources, now_ms, d != NULL);
        if (!d) {
            ESP_LOGW(TAG, "AEC unavailable for this playback; speaker guard retained (internal=%u)", before);
            return false;
        }
        ESP_LOGI(TAG, "AEC allocated for playback; internal=%u before=%u largest=%u",
                 (unsigned)heap_caps_get_free_size(internal), before, (unsigned)heap_caps_get_largest_free_block(internal));
    }
    bool detected = false;
    const uint32_t step = ended_us - d->previous_ended_us;
    /* Delay the detector by one mic block so the corresponding TX descriptor
     * has actually completed even when the DMA channels have different phases. */
    const bool contiguous = d->previous_valid && step >= 19000 && step <= 21000;
    if (contiguous && board_audio_echo_reference(d->previous_ended_us, d->reference)) {
        detected = feed_previous(d);
    } else {
        d->stats.timing_gaps += d->previous_valid && !contiguous;
        d->stats.reference_misses += contiguous;
        d->used = 0;
        d->policy = (voice_barge_policy_t){0};
    }
    d->previous_valid = true;
    memcpy(d->previous, mic, sizeof(d->previous));
    d->previous_ended_us = ended_us;
    return detected;
}
