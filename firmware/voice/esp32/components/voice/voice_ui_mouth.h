#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOICE_MOUTH_CLOSED = 0,
    VOICE_MOUTH_OPEN,
    VOICE_MOUTH_WIDE,
    VOICE_MOUTH_ROUND,
} voice_mouth_pose_t;

/* Estimate a coarse mouth shape from up to 20 ms of 16 kHz mono PCM. */
voice_mouth_pose_t voice_mouth_analyze(const int16_t *pcm, size_t samples);

#ifdef __cplusplus
}
#endif
