#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Mic task only. A NULL block invalidates the onset; sustained quiet
 * releases the AEC resources. Initialization requires a live reference. */
bool voice_barge_observe(const int16_t *mic, uint32_t capture_ended_us, uint32_t now_ms);
