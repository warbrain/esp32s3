#pragma once

#include <stdbool.h>
#include <stdint.h>

enum {
    VOICE_BARGE_AEC_SAMPLES = 512,
    VOICE_BARGE_VERIFY_FRAMES = 3,
    VOICE_BARGE_ECHO_LEASE_FRAMES = 18,
    VOICE_BARGE_RATIO_BITS = 10,
};

typedef struct {
    uint32_t echo_ratio;
    uint32_t residual_ratio;
    unsigned verified;
    unsigned recent;
    unsigned onset;
} voice_barge_policy_t;

typedef struct {
    bool failed, active;
    uint32_t last_active_ms, last_failure_ms;
} voice_barge_resources_t;

/* Keep the DSP across short gaps, with one allocation attempt per playback
 * and a further cooldown between failed short turns. */
static inline bool voice_barge_resources_allow_attempt(const voice_barge_resources_t *resources, uint32_t now_ms)
{
    return !resources->active && (!resources->failed || now_ms - resources->last_failure_ms >= 5000);
}

static inline void voice_barge_resources_note_attempt(voice_barge_resources_t *resources, uint32_t now_ms, bool ready)
{
    resources->active = true;
    resources->failed = !ready;
    if (!ready) resources->last_failure_ms = now_ms;
}

static inline bool voice_barge_resources_quiet(voice_barge_resources_t *resources, uint32_t now_ms)
{
    if (!resources->active || now_ms - resources->last_active_ms < 750) return false;
    resources->active = false;
    return true;
}

static inline bool voice_barge_policy_armed(const voice_barge_policy_t *policy)
{
    return policy->verified == VOICE_BARGE_VERIFY_FRAMES && policy->recent != 0;
}

static inline unsigned voice_barge_policy_candidates(const voice_barge_policy_t *policy)
{
    const unsigned onset = policy->onset;
    return (onset & 1u) + ((onset >> 1) & 1u) + ((onset >> 2) & 1u) + ((onset >> 3) & 1u);
}

static inline uint32_t voice_barge_echo_envelope(uint32_t previous, uint64_t power, uint64_t reference)
{
    const uint32_t ratio = (uint32_t)((power << VOICE_BARGE_RATIO_BITS) / reference);
    /* Follow increases immediately; forget high echo estimates gradually. */
    return ratio >= previous ? ratio : previous - (previous - ratio + 31) / 32;
}

static inline uint64_t voice_barge_expected_echo(uint64_t reference, uint32_t ratio)
{
    const uint64_t mask = (1u << VOICE_BARGE_RATIO_BITS) - 1u;
    return (reference >> VOICE_BARGE_RATIO_BITS) * ratio +
           (((reference & mask) * ratio) >> VOICE_BARGE_RATIO_BITS);
}

/* Only learn from matched, attenuated echo without residual speech. A
 * candidate must exceed the measured echo both before and after AEC. */
static inline bool voice_barge_policy_push(voice_barge_policy_t *policy, bool near_speech,
    uint64_t reference_power, uint64_t raw_power, uint64_t clean_power)
{
    const uint64_t speech_minimum = VOICE_BARGE_AEC_SAMPLES * 160u * 160u;
    const uint64_t echo_minimum = VOICE_BARGE_AEC_SAMPLES * 64u * 64u;
    const bool reference_active = reference_power >= speech_minimum;
    if (reference_active && !near_speech && raw_power >= echo_minimum && clean_power * 6 <= raw_power) {
        policy->echo_ratio = voice_barge_echo_envelope(policy->echo_ratio, raw_power, reference_power);
        policy->residual_ratio = voice_barge_echo_envelope(policy->residual_ratio, clean_power, reference_power);
        if (policy->verified < VOICE_BARGE_VERIFY_FRAMES) ++policy->verified;
        policy->recent = VOICE_BARGE_ECHO_LEASE_FRAMES;
    } else {
        if (policy->recent) --policy->recent;
        if (!policy->recent) *policy = (voice_barge_policy_t){0};
    }
    if (!reference_active || !voice_barge_policy_armed(policy)) {
        policy->onset = 0;
        return false;
    }

    const uint64_t echo_power = voice_barge_expected_echo(reference_power, policy->echo_ratio);
    const uint64_t residual_power = voice_barge_expected_echo(reference_power, policy->residual_ratio);
    const bool candidate = near_speech && clean_power >= speech_minimum &&
        raw_power * 4 >= echo_power * 5 && clean_power >= residual_power * 4;
    /* Three qualified 32 ms windows, allowing one brief gap. */
    policy->onset = ((policy->onset << 1) | candidate) & 15u;
    return candidate && voice_barge_policy_candidates(policy) >= 3;
}
