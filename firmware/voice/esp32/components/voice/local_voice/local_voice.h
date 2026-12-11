#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "voice_ui_mouth.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The caller initializes NVS, display and the Wi-Fi station first. The local
 * voice engine is the sole owner of both I2S directions and the BLE host. */
esp_err_t local_voice_start(int volume, int mic_gain_db);
void local_voice_set_volume(int volume);
void local_voice_set_gain(int gain_db);
typedef enum {
    LOCAL_VOICE_LISTENING_OFF,
    LOCAL_VOICE_LISTENING_DICTATION,
    LOCAL_VOICE_LISTENING_KEYWORD,
    LOCAL_VOICE_LISTENING_ASSISTANT,
} local_voice_listening_mode_t;

local_voice_listening_mode_t local_voice_desired_listening_mode(void);
/* Configure the next automatic capture. A capture already in progress can finish. */
void local_voice_set_listening(local_voice_listening_mode_t mode);
/* Disarm listening and finish active capture if its lock is available within the timeout. */
void local_voice_stop_capture(int wait_ms);
bool local_voice_capture_stopping(void);
void local_voice_cancel_capture_stop(void);
void local_voice_set_tts(bool enabled);
bool local_voice_set_ptt(bool pressed);
bool local_voice_send_enter(void);
/* Reserve an idle voice engine for OTA. Listening may be re-armed after resume. */
bool local_voice_suspend_for_ota(void);
void local_voice_resume_after_ota(void);
typedef enum {
    LOCAL_VOICE_ASSISTANT_NONE = 0,
    LOCAL_VOICE_ASSISTANT_LOCAL = 2,
    LOCAL_VOICE_ASSISTANT_DEEPSEEK = 3,
} local_voice_assistant_provider_t;

local_voice_assistant_provider_t local_voice_assistant_provider(void);
local_voice_assistant_provider_t local_voice_selected_assistant(void);
uint32_t local_voice_assistant_context(void);
void local_voice_select_assistant(local_voice_assistant_provider_t provider);
/* A question ID of zero requests a conversation reset. Reuse the ticket when retrying. */
#define LOCAL_VOICE_ASSISTANT_TICKET_MAX (UINT32_MAX >> 2)
typedef enum {
    LOCAL_VOICE_ASSISTANT_PENDING,
    LOCAL_VOICE_ASSISTANT_ACCEPTED,
    LOCAL_VOICE_ASSISTANT_REJECTED,
} local_voice_assistant_ack_t;
bool local_voice_send_assistant_control(uint32_t ticket, uint32_t question, unsigned option);
local_voice_assistant_ack_t local_voice_assistant_ack(uint32_t ticket);

bool local_voice_connected(void);
bool local_voice_wifi_connected(void);
bool local_voice_recording(void);
bool local_voice_recording_automatically(void);
bool local_voice_listening(void);
/* Keep the capture hardware available while connected, including during a host readiness wait. */
bool local_voice_listening_armed(void);
bool local_voice_processing(void);
bool local_voice_speaking(void);
/* Unmixed readout level in dBFS at the speaker, or -100 while silent. */
float local_voice_playback_db(void);
/* Fresh articulation for the current recording or accepted speaker audio. */
voice_mouth_pose_t local_voice_mouth_pose(bool playback);

/* Expressions carry the same numeric values as the Windows Voice protocol. */
typedef enum {
    LOCAL_VOICE_EMOTION_NONE = 0,
    LOCAL_VOICE_EMOTION_HAPPY = 1,
    LOCAL_VOICE_EMOTION_CALM = 2,
    LOCAL_VOICE_EMOTION_SAD = 3,
    LOCAL_VOICE_EMOTION_TENSE = 4,
    LOCAL_VOICE_EMOTION_SURPRISED = 5,
    LOCAL_VOICE_EMOTION_ANGRY = 6,
} local_voice_emotion_t;
local_voice_emotion_t local_voice_emotion(void);

/* The last finalized transcript is kept in RAM for display. */
#define LOCAL_VOICE_RESULT_TEXT_MAX (32 * 1024)
#define LOCAL_VOICE_RESULT_APP_MAX 64
typedef enum {
    LOCAL_VOICE_RESULT_WRITTEN = 1,
    LOCAL_VOICE_RESULT_UNCONFIRMED = 2,
    LOCAL_VOICE_RESULT_NOT_WRITTEN = 3,
} local_voice_result_status_t;

typedef struct {
    uint32_t revision;
    uint32_t received_ms;
    local_voice_result_status_t status;
    char app[LOCAL_VOICE_RESULT_APP_MAX + 1];
    char text[LOCAL_VOICE_RESULT_TEXT_MAX + 1];
} local_voice_result_t;

/* Use a PSRAM snapshot. Leaves out untouched when the revision is unchanged. */
bool local_voice_read_result(uint32_t after_revision, local_voice_result_t *out);

/* Local microphone metering alone never arms or sends a capture. */
void local_voice_set_monitor(bool enabled);
float local_voice_monitor_db(void);
void local_voice_request_chirp(void);

/* Pairing and replacement require an explicit physical action. */
bool local_voice_pair(bool replace);
typedef enum {
    LOCAL_VOICE_RESET_IDLE,
    LOCAL_VOICE_RESET_RUNNING,
    LOCAL_VOICE_RESET_FAILED,
} local_voice_reset_state_t;
bool local_voice_factory_reset(void);
bool local_voice_reset_available(void);
local_voice_reset_state_t local_voice_reset_state(void);
bool local_voice_reset_is_factory(void);
bool local_voice_repair(void);
bool local_voice_retry(void);
bool local_voice_paired(void);
bool local_voice_pairing(void);
bool local_voice_ble_connected(void);
/* Publish the station's IP availability to the voice network worker. */
void local_voice_wifi_online(bool ip_changed);
void local_voice_wifi_offline(void);
/* Format bounded station transition diagnostics for the connected Wi-Fi peer. */
size_t local_voice_wifi_diagnostics(char *out, size_t capacity);

#ifdef __cplusplus
}
#endif
