/* Connect the existing avatar and input tasks to the local PC audio bridge. */
#include "voice_session.h"

#include <math.h>
#include <stdatomic.h>
#include "esp_timer.h"
#include "freertos/task.h"

#include "local_voice/local_voice.h"
#include "voice_device_input.h"
#include "voice_link.h"
#include "voice_settings.h"
#include "voice_state.h"
#include "voice_wakeword_glue.h"
#include "voice_wifi.h"

#if CONFIG_VOICE_LOCAL_OTA_ENABLED
static atomic_bool s_ota_suspended;
static atomic_bool s_ota_rearm;
#endif

static bool voice_input_suspended(void)
{
#if CONFIG_VOICE_LOCAL_OTA_ENABLED
    if (atomic_load(&s_ota_suspended)) return true;
#endif
    return local_voice_capture_stopping();
}

static void show_voice_state(void)
{
    const voice_mode_t previous = voice_state_mode(NULL);
    if (previous == VOICE_MODE_BOOT) return;
    const voice_session_view_t view = voice_session_call_view();
    voice_mode_t mode = VOICE_MODE_IDLE;
    if (view == VOICE_VOICE_VIEW_LISTENING) mode = VOICE_MODE_LISTENING;
    else if (view == VOICE_VOICE_VIEW_THINKING) mode = VOICE_MODE_THINKING;
    else if (view == VOICE_VOICE_VIEW_SPEAKING) mode = VOICE_MODE_SPEAKING;

    if (previous != mode) {
        if (mode == VOICE_MODE_LISTENING && voice_state_asleep()) voice_state_set_asleep(false);
        voice_state_set_mode(mode);
        voice_state_poke();
    }
    float db = -100.0f;
    if (mode == VOICE_MODE_LISTENING) db = local_voice_monitor_db();
    else if (mode == VOICE_MODE_SPEAKING) db = local_voice_playback_db();
    const float level = fminf(fmaxf((db + 60.0f) / 40.0f, 0.0f), 1.0f);
    voice_state_set_level(level);

    const voice_link_state_t link = local_voice_connected() ? VOICE_LINK_ONLINE : VOICE_LINK_OFFLINE;
    if (voice_link_state() != link) voice_link_set_state(link);
}

static void voice_input_task(void *arg)
{
    QueueHandle_t queue = arg;
    local_voice_listening_mode_t previous_listening = LOCAL_VOICE_LISTENING_OFF;
    bool talk_held = false;
    bool wifi_held = false;
    int64_t wake_press_us = 0;
    uint32_t epoch = voice_input_call_epoch();

    for (;;) {
        voice_input_event_t event;
        const bool got_event = xQueueReceive(queue, &event, pdMS_TO_TICKS(30)) == pdTRUE;
        const uint32_t current = voice_input_call_epoch();
        const bool stopping = voice_input_suspended();
        if (current != epoch || stopping) {
            if (talk_held) local_voice_set_ptt(false);
            talk_held = false;
            wake_press_us = 0;
            epoch = current;
        }
        const local_voice_listening_mode_t listening = stopping ? LOCAL_VOICE_LISTENING_OFF :
            local_voice_desired_listening_mode();
        bool rearm = false;
#if CONFIG_VOICE_LOCAL_OTA_ENABLED
        // Even a failure between two input polls may have disarmed the mic.
        rearm = !stopping && atomic_exchange(&s_ota_rearm, false);
#endif
        if (rearm || listening != previous_listening) {
            previous_listening = listening;
            local_voice_set_listening(listening);
        }
        if (got_event) {
            voice_input_clear_call_pending(event.mark);
            if (!stopping && event.epoch == epoch) {
                if (event.type == VOICE_PTT_DOWN) {
                    if (!talk_held && !wake_press_us) {
                        if (event.wake) wake_press_us = event.at_us;
                        else talk_held = local_voice_set_ptt(true);
                    }
                    if (!event.wake && !local_voice_connected()) voice_state_set_hint("CONNECT TO PC");
                } else {
                    wake_press_us = 0;
                    if (talk_held) local_voice_set_ptt(false);
                    talk_held = false;
                }
            }
        }
        if (wake_press_us && esp_timer_get_time() - wake_press_us >= 300000) {
            wake_press_us = 0;
            talk_held = local_voice_set_ptt(true);
        }
        if (!stopping) show_voice_state();
        const bool keep_wifi_awake = !stopping && local_voice_wifi_connected() && voice_session_in_call();
        if (keep_wifi_awake != wifi_held) {
            wifi_held = keep_wifi_awake;
            voice_wifi_keep_awake(wifi_held);
        }
    }
}

esp_err_t voice_session_start(QueueHandle_t queue)
{
    if (!queue) return ESP_ERR_NO_MEM;
    const esp_err_t rc = local_voice_start(voice_settings_volume(), voice_settings_mic_gain());
    if (rc != ESP_OK) return rc;
    local_voice_set_tts(voice_settings_speaker_on());
    if (voice_wakeword_init(queue) != ESP_OK) {
        voice_state_set_hint("Wake word unavailable");
    }
    return xTaskCreate(voice_input_task, "voice_input", 3072, queue, 4, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

voice_session_view_t voice_session_call_view(void)
{
    if (local_voice_recording()) return VOICE_VOICE_VIEW_LISTENING;
    if (local_voice_speaking()) return VOICE_VOICE_VIEW_SPEAKING;
    if (local_voice_processing()) return VOICE_VOICE_VIEW_THINKING;
    return VOICE_VOICE_VIEW_NONE;
}

bool voice_session_in_call(void) { return voice_session_call_view() != VOICE_VOICE_VIEW_NONE; }
bool voice_session_ptt_call(void) { return false; }
bool voice_session_ptt_enabled(void)
{
#if CONFIG_VOICE_LOCAL_OTA_ENABLED
    return !atomic_load(&s_ota_suspended);
#else
    return true;
#endif
}
const char *voice_session_call_label(void) { return NULL; }
const char *voice_session_call_hint(void) { return NULL; }

void voice_session_shutdown(int wait_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)wait_ms * 1000;
    local_voice_stop_capture(wait_ms);
    while (local_voice_processing() && esp_timer_get_time() < deadline) vTaskDelay(pdMS_TO_TICKS(20));
}

void voice_session_cancel_shutdown(void) { local_voice_cancel_capture_stop(); }
#if CONFIG_VOICE_LOCAL_OTA_ENABLED
bool voice_session_suspend_for_ota(void)
{
    if (local_voice_capture_stopping() || !local_voice_suspend_for_ota()) return false;
    atomic_store(&s_ota_suspended, true);
    return true;
}

void voice_session_resume_after_ota(void)
{
    local_voice_resume_after_ota();
    atomic_store(&s_ota_rearm, true);
    atomic_store(&s_ota_suspended, false);
}
#endif
void voice_session_set_monitor(bool on) { local_voice_set_monitor(on); }
float voice_session_monitor_db(void) { return local_voice_monitor_db(); }
void voice_session_request_chirp(void) { local_voice_request_chirp(); }
bool voice_session_resting(void)
{
#if CONFIG_VOICE_LOCAL_OTA_ENABLED
    // Keep the display task and Wi-Fi power state active during the transfer.
    if (atomic_load(&s_ota_suspended)) return false;
#endif
    return !voice_session_in_call() && !local_voice_listening_armed() &&
        !(voice_settings_vad_enabled() && voice_wakeword_enabled());
}
bool voice_session_reply_waiting(void) { return false; }
bool voice_session_notes_waiting(void) { return false; }
