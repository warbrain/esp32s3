/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "voice_audio.h"
#if CONFIG_VOICE_LOCAL_VOICE
#include "local_voice/local_voice.h"
#endif
#if CONFIG_VOICE_AVATAR_SYNC
#include "voice_avatar.h"
#endif
#include "voice_battery.h"
#include "voice_device_board.h"
#include "voice_ble.h"
#include "voice_chat.h"
#include "voice_device_input.h"
#include "voice_settings.h"
#include "voice_state.h"
#include "voice_text.h"
#include "voice_ui.h"
#include "voice_session.h"
#include "voice_wifi.h"
#if CONFIG_VOICE_VIDEO_WIFI
#include "voice_video_wifi.h"
#endif
#if CONFIG_VOICE_BOARD_SENSECAP_WATCHER || CONFIG_VOICE_LATEST_REPLY
#include "voice_review.h"
#endif

static const char *TAG = "muse";

/* Applies saved settings to hardware; runs in whichever task changed them. */
static void on_setting(voice_setting_t what)
{
    switch (what) {
    case VOICE_SETTING_VOLUME:
#if CONFIG_VOICE_LOCAL_VOICE
        local_voice_set_volume(voice_settings_volume());
#else
        voice_audio_set_volume(voice_settings_volume());
#endif
        break;
#if CONFIG_VOICE_LOCAL_VOICE
    case VOICE_SETTING_SPEAKER:
        local_voice_set_tts(voice_settings_speaker_on());
        break;
#endif
    case VOICE_SETTING_MIC_GAIN:
#if CONFIG_VOICE_LOCAL_VOICE
        local_voice_set_gain(voice_settings_mic_gain());
#else
        voice_audio_set_mic_gain(voice_settings_mic_gain());
#endif
        break;
    case VOICE_SETTING_WIFI:
        voice_wifi_apply();
        break;
    case VOICE_SETTING_BLE:
        voice_ble_apply();
        break;
#if !CONFIG_VOICE_LOCAL_VOICE
    case VOICE_SETTING_HATCH:
#if CONFIG_VOICE_AVATAR_SYNC
        voice_avatar_pairing_changed();
#endif
        voice_hatch_config_changed();
        break;
#endif
    default:
        break;   /* brightness, sleep and the speaker are polled where they're used */
    }
}

const voice_board_t *voice_device_board;

void voice_app_run(const voice_board_t *board)
{
    voice_device_board = board;
    ESP_LOGI(TAG, "board: %s", board->name);
    ESP_ERROR_CHECK(board->init());
    ESP_ERROR_CHECK(voice_settings_init());
    voice_settings_set_listener(on_setting);
    voice_state_init();
#if CONFIG_VOICE_AVATAR_SYNC
    voice_avatar_start();
#endif
#if CONFIG_VOICE_BOARD_SENSECAP_WATCHER || CONFIG_VOICE_LATEST_REPLY
#if CONFIG_VOICE_LATEST_REPLY
    if (voice_review_init() != ESP_OK) ESP_LOGW(TAG, "latest reply storage unavailable");
#else
    ESP_ERROR_CHECK(voice_review_init());
#endif
#endif
    voice_battery_init();
#if CONFIG_VOICE_LATIN_FONT
    voice_text_keep_latin();   /* before the first caption, so it keeps its accents */
#endif
    voice_state_set_caption("WAKING UP...");
    /* Before the UI: the touch boards' settings show Phone camera only when
     * a transport is there as they're built. Its server waits for Wi-Fi. */
#if CONFIG_VOICE_VIDEO_WIFI
    voice_video_wifi_start();
#endif
    ESP_ERROR_CHECK(voice_ui_start());
    ESP_LOGI(TAG, "UI built: free internal %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    QueueHandle_t q = xQueueCreate(16, sizeof(voice_input_event_t));
    ESP_ERROR_CHECK(voice_input_start(q));

    /* Start audio before the boot animation's pause: its I2S DMA buffers
     * need internal RAM, which Link's Wi-Fi and TLS take during those 1.4 s.
     * Started after it, the codec open can fail to get them and crash in
     * i2s_rx_channel_start (Waveshare 1.75C with live voice calls). */
    bool has_audio = board->audio_init || board->mic_init;
    esp_err_t voice_rc = has_audio ? voice_session_start(q) : ESP_OK;
    /* Let the boot animation (flame ignites, eyes open) play out. */
    vTaskDelay(pdMS_TO_TICKS(1400));
    if (!has_audio) {
        ESP_LOGI(TAG, "display-only board: no microphone or speaker");
        voice_state_set_mode(VOICE_MODE_IDLE);
        voice_state_set_caption("%s", "");
    } else if (voice_rc != ESP_OK) {
        ESP_LOGE(TAG, "voice pipeline unavailable");
#if CONFIG_VOICE_LOCAL_VOICE
        voice_state_set_mode(VOICE_MODE_ERROR);
        voice_state_set_caption("AUDIO UNAVAILABLE");
#endif
    } else {
        voice_state_set_mode(VOICE_MODE_IDLE);
        voice_state_set_caption("%s", "");   /* the button icons say how to talk */
    }

#if !CONFIG_VOICE_LOCAL_VOICE
    voice_hatch_start();
#endif
    /* Home Link owns the radios; these just hand it the saved settings. */
    voice_wifi_apply();
    voice_ble_apply();
    ESP_LOGI(TAG, "ready: free heap %u internal, %u psram",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}
