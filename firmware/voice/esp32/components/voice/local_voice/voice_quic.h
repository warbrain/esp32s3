#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t voice_quic_start(void);
bool voice_quic_connected(void);
bool voice_quic_audio_pressured(void);
enum voice_quic_send_policy {
    VOICE_QUIC_SEND_CONTROL,
    VOICE_QUIC_SEND_RETRYABLE_CONTROL,  /* Caller retries a frame that never entered the stream. */
    VOICE_QUIC_SEND_LIVE_AUDIO,
    VOICE_QUIC_SEND_REPLAY_AUDIO,
};
esp_err_t voice_quic_send(const uint8_t *frame, size_t length, enum voice_quic_send_policy policy);
esp_err_t voice_quic_receive(uint8_t *frame, size_t capacity, size_t *length);
/* On success the QUIC task owns and frees this heap allocation. */
bool voice_quic_send_archive(uint8_t *data, size_t size);
bool voice_quic_archive_pending(void);
void voice_quic_set_suspended(bool suspended);
void voice_quic_reset(void);

#ifdef VOICE_VOICE_FRAME_PROFILE
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

TaskHandle_t voice_quic_profile_task(void);
#endif
