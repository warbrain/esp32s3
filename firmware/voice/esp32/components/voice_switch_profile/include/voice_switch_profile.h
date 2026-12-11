#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { VOICE_SWITCH_PROFILE_TOP_TASKS = 2 };

typedef struct {
    uint32_t scheduled_us;
    uint8_t task_id;
} voice_switch_profile_peer_t;

typedef struct {
    uint32_t wall_us;
    uint32_t off_task_us;
    uint32_t switches;
    uint32_t irq_us;
    uint32_t irqs;
    uint32_t peer_slices;
    uint32_t other_known_us;
    uint32_t unknown_us;
    voice_switch_profile_peer_t peers[VOICE_SWITCH_PROFILE_TOP_TASKS];
    bool valid;
} voice_switch_profile_sample_t;

/* Bracket one non-nested span on the pinned audio worker. The switch and
 * observed IRQ intervals are disjoint. Nested IRQ time is counted once.
 * irqs counts SDK trace entries during the running span, not hardware events. */
void voice_switch_profile_begin(void);
voice_switch_profile_sample_t voice_switch_profile_end(void);

/* Fixed diagnostic labels. An empty peer is represented by "-". */
const char *voice_switch_profile_peer_name(uint8_t task_id);

#ifdef __cplusplus
}
#endif
