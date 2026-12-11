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

#include "voice_settings.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#if CONFIG_VOICE_APP_VIEW
#include "esp_system.h"
#endif

#include "voice_link.h"
#include "voice_server_hosts.h"

static const char *TAG = "muse_settings";

#define NS "muse"
#define DEFAULT_HOST "hatch.metaaivm.com"
#define TEXT_SIZE_KEY "text_sz5"     /* VOICE_TEXT_*; "text_size" had three */
#define TEXT_SIZE_UNSET 0xff
#if CONFIG_VOICE_LOCAL_VOICE
#define SPEAKER_KEY "voice_readback"
#define LANGUAGE_KEY "ui_language"
#define RECENT_TRANSCRIPT_KEY "recent_transcr"
#define BACKGROUND_LISTENING_KEY "voice_bg_on"
#define VOICE_VAD_KEY "voice_vad_on"
static atomic_bool s_auto_dictation = true;
static atomic_bool s_background_listening = true;
static atomic_bool s_voice_vad_enabled = true;
static atomic_uint s_language = VOICE_LANGUAGE_CHINESE;
static atomic_bool s_show_recent_transcript = true;
#else
#define SPEAKER_KEY "speaker"
#endif

static struct {
    uint8_t volume;
    bool speaker_on;
    uint8_t mic_gain;
    uint8_t brightness;
    uint16_t sleep_s;
    uint8_t text_size;
    bool wifi_on;
    bool ble_on;
    char ssid[VOICE_SSID_MAX + 1];
    char pass[VOICE_PASS_MAX + 1];
    char host[VOICE_HOST_MAX + 1];
    char vm[VOICE_VM_MAX + 1];
    char token[VOICE_TOKEN_MAX + 1];
} s = {
    .volume = CONFIG_VOICE_DEFAULT_VOLUME,
#if !CONFIG_VOICE_LOCAL_VOICE
    .speaker_on = true,
#endif
    .mic_gain = 30,
    .brightness = 100,
    .sleep_s = 120,
    .text_size = TEXT_SIZE_UNSET,
    .wifi_on = true,
    .host = DEFAULT_HOST,
};

static SemaphoreHandle_t s_lock;
/* StopWatch samples this at the next press, never during an active call. */
static atomic_bool s_voice_notes;
#if CONFIG_VOICE_MOTION_GESTURES
static atomic_bool s_lift_wake, s_face_down_quiet;
#endif
#if CONFIG_VOICE_APP_VIEW
static bool s_apps_on;
#endif
#if CONFIG_VOICE_UI_THEME
static atomic_uint s_theme;
#endif
static nvs_handle_t s_nvs;
static voice_setting_cb_t s_listener;
static int s_text_default = VOICE_TEXT_SMALL;
#if CONFIG_VOICE_AVATAR_SYNC
static atomic_uint s_avatar_source;
#endif

#define LOCKED(body) do { xSemaphoreTake(s_lock, portMAX_DELAY); body; xSemaphoreGive(s_lock); } while (0)

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Missing keys leave the default in place. */
static void load_str(const char *key, char *out, size_t len)
{
    size_t n = len;
    nvs_get_str(s_nvs, key, out, &n);
}

static void load_u8(const char *key, uint8_t *out)
{
    nvs_get_u8(s_nvs, key, out);
}

static void save_u8(const char *key, uint8_t v)
{
    nvs_set_u8(s_nvs, key, v);
    nvs_commit(s_nvs);
}

static void save_str(const char *key, const char *v)
{
    nvs_set_str(s_nvs, key, v);
    nvs_commit(s_nvs);
}

static void notify(voice_setting_t what)
{
    if (s_listener) {
        s_listener(what);
    }
}

/* The text size someone chose. Before there were five sizes, "text_size"
 * kept one of three for small screens' full-screen replies: their Small
 * (unscii-8), Medium (Montserrat 14) and Large (Montserrat 20) are now Extra
 * small, Small and Large. */
static void load_text_size(void)
{
    static const uint8_t FROM_THREE[] = { VOICE_TEXT_XSMALL, VOICE_TEXT_SMALL, VOICE_TEXT_LARGE };
    uint8_t v;
    if (nvs_get_u8(s_nvs, TEXT_SIZE_KEY, &v) == ESP_OK) {
        s.text_size = v < VOICE_TEXT_SIZES ? v : TEXT_SIZE_UNSET;
    } else if (nvs_get_u8(s_nvs, "text_size", &v) == ESP_OK && v < sizeof(FROM_THREE)) {
        s.text_size = FROM_THREE[v];
    }
}

esp_err_t voice_settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS layout changed, erasing");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    s_lock = xSemaphoreCreateMutex();
    err = nvs_open(NS, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t b;
#if CONFIG_VOICE_MOTION_GESTURES
    if (nvs_get_u8(s_nvs, "lift_wake", &b) == ESP_OK) atomic_store(&s_lift_wake, b != 0);
    if (nvs_get_u8(s_nvs, "face_quiet", &b) == ESP_OK) atomic_store(&s_face_down_quiet, b != 0);
#endif
#if CONFIG_VOICE_UI_THEME
    b=VOICE_THEME_AUTO;load_u8("ui_theme_v1",&b);
    atomic_store(&s_theme,b<=VOICE_THEME_LIGHT?b:VOICE_THEME_AUTO);
#endif
#if CONFIG_VOICE_AVATAR_SYNC
    b = VOICE_AVATAR_BUILTIN;
    load_u8("avatar_src_v1", &b);
    atomic_store(&s_avatar_source, b == VOICE_AVATAR_PERSONAL ? b : VOICE_AVATAR_BUILTIN);
#endif
    load_u8("volume", &s.volume);
    if (nvs_get_u8(s_nvs, SPEAKER_KEY, &b) == ESP_OK) {
        s.speaker_on = b;
    }
#if CONFIG_VOICE_LOCAL_VOICE
    if (nvs_get_u8(s_nvs, "auto_dictation", &b) == ESP_OK) atomic_store(&s_auto_dictation, b != 0);
    if (nvs_get_u8(s_nvs, BACKGROUND_LISTENING_KEY, &b) == ESP_OK) atomic_store(&s_background_listening, b != 0);
    if (nvs_get_u8(s_nvs, VOICE_VAD_KEY, &b) == ESP_OK) atomic_store(&s_voice_vad_enabled, b != 0);
    b = VOICE_LANGUAGE_CHINESE;
    load_u8(LANGUAGE_KEY, &b);
    atomic_store(&s_language, b == VOICE_LANGUAGE_ENGLISH ? b : VOICE_LANGUAGE_CHINESE);
    b = 1;
    load_u8(RECENT_TRANSCRIPT_KEY, &b);
    atomic_store(&s_show_recent_transcript, b != 0);
#endif
    load_u8("mic_gain", &s.mic_gain);
#if CONFIG_VOICE_BOARD_M5STACK_STOPWATCH_FAMILY && CONFIG_VOICE_REALTIME_VOICE
    if (nvs_get_u8(s_nvs, "voice_notes", &b) == ESP_OK) {
        atomic_store(&s_voice_notes, b != 0);
    }
#endif
    load_u8("bright", &s.brightness);
    nvs_get_u16(s_nvs, "sleep_s", &s.sleep_s);
    load_text_size();
    if (nvs_get_u8(s_nvs, "wifi_on", &b) == ESP_OK) {
        s.wifi_on = b;
    }
    if (nvs_get_u8(s_nvs, "ble_on", &b) == ESP_OK) {
        s.ble_on = b;
    }
#if CONFIG_VOICE_APP_VIEW
    if (nvs_get_u8(s_nvs, "apps_on", &b) == ESP_OK) {
        s_apps_on = b;
    }
#endif
    load_str("ssid", s.ssid, sizeof(s.ssid));
    load_str("pass", s.pass, sizeof(s.pass));
#if !CONFIG_VOICE_LOCAL_VOICE
    load_str("host", s.host, sizeof(s.host));
    if (!voice_server_noise_allowed(s.host)) {
        /* Saved by firmware that allowed it: this build uses the default. */
        strlcpy(s.host, DEFAULT_HOST, sizeof(s.host));
    }
    load_str("vm", s.vm, sizeof(s.vm));
    load_str("token", s.token, sizeof(s.token));
#endif

    s.volume = clampi(s.volume, 0, 100);
    s.mic_gain = clampi(s.mic_gain, 0, VOICE_MIC_GAIN_MAX);
    s.brightness = clampi(s.brightness, 10, 100);
#if CONFIG_VOICE_LOCAL_VOICE
    ESP_LOGI(TAG, "vol %d, readback %s, mic %d dB, bright %d, sleep %ds, wifi %s",
             s.volume, s.speaker_on ? "on" : "off", s.mic_gain, s.brightness,
             s.sleep_s, s.wifi_on ? "on" : "off");
#else
    ESP_LOGI(TAG, "vol %d%s, mic %d dB, bright %d, sleep %ds, wifi %s (%s), ble %s, muse %s",
             s.volume, s.speaker_on ? "" : " (speaker off)", s.mic_gain, s.brightness, s.sleep_s, s.wifi_on ? "on" : "off",
             "network saved by Link", s.ble_on ? "on" : "off", s.token[0] ? "token set" : "no token");
#endif
    return ESP_OK;
}

void voice_settings_set_listener(voice_setting_cb_t cb)
{
    s_listener = cb;
}

#if CONFIG_VOICE_UI_THEME
voice_theme_mode_t voice_settings_theme(void) {return (voice_theme_mode_t)atomic_load(&s_theme);}
esp_err_t voice_settings_set_theme(voice_theme_mode_t mode) {
    if(mode<VOICE_THEME_AUTO || mode>VOICE_THEME_LIGHT)return ESP_ERR_INVALID_ARG;
    esp_err_t error=ESP_OK;
    LOCKED({
        if((unsigned)mode!=atomic_load(&s_theme)) {
            error=nvs_set_u8(s_nvs,"ui_theme_v1",(uint8_t)mode);
            if(error==ESP_OK)error=nvs_commit(s_nvs);
            if(error==ESP_OK)atomic_store(&s_theme,(unsigned)mode);
            else {
                /* Do not let a later unrelated settings commit persist a
                 * theme value whose failed commit was rolled back in RAM. */
                nvs_set_u8(s_nvs,"ui_theme_v1",(uint8_t)atomic_load(&s_theme));
            }
        }
    });
    return error;
}
#endif

#if CONFIG_VOICE_AVATAR_SYNC
voice_avatar_source_t voice_settings_avatar_source(void) {
    return (voice_avatar_source_t)atomic_load(&s_avatar_source);
}

esp_err_t voice_settings_set_avatar_source(voice_avatar_source_t source) {
    if (source != VOICE_AVATAR_BUILTIN && source != VOICE_AVATAR_PERSONAL) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_OK;
    LOCKED({
        if (atomic_load(&s_avatar_source) != (unsigned)source) {
            err = nvs_set_u8(s_nvs, "avatar_src_v1", source);
            if (err == ESP_OK) err = nvs_commit(s_nvs);
            if (err == ESP_OK) atomic_store(&s_avatar_source, source);
            else {
                /* An unrelated setting must not later commit the source
                 * whose failed save was rolled back in RAM. */
                nvs_set_u8(s_nvs, "avatar_src_v1", (uint8_t)atomic_load(&s_avatar_source));
            }
        }
    });
    if (err == ESP_OK) notify(VOICE_SETTING_AVATAR);
    return err;
}
#endif

int voice_settings_volume(void) { return s.volume; }
bool voice_settings_speaker_on(void) { return s.speaker_on; }
#if CONFIG_VOICE_LOCAL_VOICE
voice_language_t voice_settings_language(void) { return (voice_language_t)atomic_load(&s_language); }

esp_err_t voice_settings_set_language(voice_language_t language)
{
    if (language != VOICE_LANGUAGE_CHINESE && language != VOICE_LANGUAGE_ENGLISH) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    LOCKED(if (voice_settings_language() != language) {
        err = nvs_set_u8(s_nvs, LANGUAGE_KEY, (uint8_t)language);
        if (err == ESP_OK) err = nvs_commit(s_nvs);
        if (err == ESP_OK) atomic_store(&s_language, language);
    });
    return err;
}

bool voice_settings_show_recent_transcript(void) { return atomic_load(&s_show_recent_transcript); }

esp_err_t voice_settings_set_show_recent_transcript(bool show)
{
    esp_err_t err = ESP_OK;
    LOCKED(if (voice_settings_show_recent_transcript() != show) {
        err = nvs_set_u8(s_nvs, RECENT_TRANSCRIPT_KEY, show);
        if (err == ESP_OK) err = nvs_commit(s_nvs);
        if (err == ESP_OK) atomic_store(&s_show_recent_transcript, show);
    });
    return err;
}

bool voice_settings_auto_dictation(void) { return atomic_load(&s_auto_dictation); }
void voice_settings_set_auto_dictation(bool on)
{
    atomic_store(&s_auto_dictation, on);
    save_u8("auto_dictation", on);
    notify(VOICE_SETTING_AUTO_DICTATION);
}

static void set_voice_toggle(atomic_bool *setting, const char *key, bool enabled)
{
    LOCKED({
        if (atomic_exchange(setting, enabled) != enabled) {
            esp_err_t err = nvs_set_u8(s_nvs, key, enabled);
            if (err == ESP_OK) err = nvs_commit(s_nvs);
            if (err != ESP_OK) ESP_LOGW(TAG, "cannot save %s: %s", key, esp_err_to_name(err));
        }
    });
}

bool voice_settings_background_listening(void) { return atomic_load(&s_background_listening); }

void voice_settings_set_background_listening(bool enabled)
{
    set_voice_toggle(&s_background_listening, BACKGROUND_LISTENING_KEY, enabled);
}

bool voice_settings_vad_enabled(void) { return atomic_load(&s_voice_vad_enabled); }

void voice_settings_set_vad_enabled(bool enabled)
{
    set_voice_toggle(&s_voice_vad_enabled, VOICE_VAD_KEY, enabled);
}
#endif
int voice_settings_mic_gain(void) { return s.mic_gain; }
int voice_settings_brightness(void) { return s.brightness; }
int voice_settings_sleep_s(void) { return s.sleep_s; }
int voice_settings_text_size(void) { return s.text_size == TEXT_SIZE_UNSET ? s_text_default : s.text_size; }
bool voice_settings_wifi_on(void) { return s.wifi_on; }
bool voice_settings_ble_on(void) { return s.ble_on; }
bool voice_settings_voice_notes(void) { return atomic_load(&s_voice_notes); }
#if CONFIG_VOICE_MOTION_GESTURES
bool voice_settings_lift_wake(void) { return atomic_load(&s_lift_wake); }
bool voice_settings_face_down_quiet(void) { return atomic_load(&s_face_down_quiet); }
void voice_settings_set_lift_wake(bool on)
{
    atomic_store(&s_lift_wake, on);
    save_u8("lift_wake", on);
}
void voice_settings_set_face_down_quiet(bool on)
{
    atomic_store(&s_face_down_quiet, on);
    save_u8("face_quiet", on);
}
#endif

void voice_settings_set_voice_notes(bool on)
{
    atomic_store(&s_voice_notes, on);
    save_u8("voice_notes", on);
    notify(VOICE_SETTING_VOICE_NOTES);
}

#if CONFIG_VOICE_APP_VIEW
bool voice_settings_apps_on(void) { return s_apps_on; }

void voice_settings_set_apps_on(bool on)
{
    s_apps_on = on;
    save_u8("apps_on", on);
    esp_restart();   /* Muse learns of the app commands, or that there are none, as it reconnects */
}
#endif

void voice_settings_hatch_host(char out[VOICE_HOST_MAX + 1])
{
    LOCKED(strlcpy(out, s.host, VOICE_HOST_MAX + 1));
}

void voice_settings_hatch_vm(char out[VOICE_VM_MAX + 1])
{
    LOCKED(strlcpy(out, s.vm, VOICE_VM_MAX + 1));
}

void voice_settings_hatch_token(char out[VOICE_TOKEN_MAX + 1])
{
    LOCKED(strlcpy(out, s.token, VOICE_TOKEN_MAX + 1));
}

size_t voice_settings_hatch_token_len(void)
{
    size_t n;
    LOCKED(n = strlen(s.token));
    return n;
}

void voice_settings_set_volume(int pct)
{
    s.volume = clampi(pct, 0, 100);
    save_u8("volume", s.volume);
    notify(VOICE_SETTING_VOLUME);
}

void voice_settings_set_speaker_on(bool on)
{
    s.speaker_on = on;
    save_u8(SPEAKER_KEY, on);
    notify(VOICE_SETTING_SPEAKER);
}

void voice_settings_set_mic_gain(int db)
{
    s.mic_gain = clampi(db, 0, VOICE_MIC_GAIN_MAX);
    save_u8("mic_gain", s.mic_gain);
    notify(VOICE_SETTING_MIC_GAIN);
}

void voice_settings_set_brightness(int pct)
{
    s.brightness = clampi(pct, 10, 100);
    save_u8("bright", s.brightness);
    notify(VOICE_SETTING_BRIGHTNESS);
}

void voice_settings_set_sleep_s(int secs)
{
    s.sleep_s = clampi(secs, 0, 3600);
    nvs_set_u16(s_nvs, "sleep_s", s.sleep_s);
    nvs_commit(s_nvs);
    notify(VOICE_SETTING_SLEEP);
}

void voice_settings_set_text_size(int size)
{
    s.text_size = clampi(size, VOICE_TEXT_XSMALL, VOICE_TEXT_XLARGE);
    save_u8(TEXT_SIZE_KEY, s.text_size);   /* the UI polls it */
}

void voice_settings_set_text_size_default(int size)
{
    s_text_default = clampi(size, VOICE_TEXT_XSMALL, VOICE_TEXT_XLARGE);
}

void voice_settings_set_wifi_on(bool on)
{
    s.wifi_on = on;
    save_u8("wifi_on", on);
    notify(VOICE_SETTING_WIFI);
}

void voice_settings_set_ble_on(bool on)
{
    s.ble_on = on;
    save_u8("ble_on", on);
    notify(VOICE_SETTING_BLE);
}

void voice_settings_set_wifi(const char *ssid, const char *pass)
{
    if (voice_link_wifi_set(ssid ? ssid : "", ssid && ssid[0] && pass ? pass : "")) {
        ESP_LOGI(TAG, "wifi network: %s", ssid && ssid[0] ? ssid : "(all forgotten)");
        notify(VOICE_SETTING_WIFI);
        return;
    }
    LOCKED({
        strlcpy(s.ssid, ssid ? ssid : "", sizeof(s.ssid));
        strlcpy(s.pass, s.ssid[0] && pass ? pass : "", sizeof(s.pass));
        save_str("ssid", s.ssid);
        save_str("pass", s.pass);
    });
    ESP_LOGI(TAG, "wifi network: %s", s.ssid[0] ? s.ssid : "(forgotten)");
    notify(VOICE_SETTING_WIFI);
}

bool voice_settings_set_hatch_host(const char *host)
{
    if (!voice_server_noise_allowed(host)) {
        ESP_LOGW(TAG, "Muse server not allowed in this build; keeping the current one");
        return false;
    }
    LOCKED({
        strlcpy(s.host, host && host[0] ? host : DEFAULT_HOST, sizeof(s.host));
        save_str("host", s.host);
    });
    notify(VOICE_SETTING_HATCH);
    return true;
}

void voice_settings_set_hatch_vm(const char *vm)
{
    LOCKED({
        strlcpy(s.vm, vm ? vm : "", sizeof(s.vm));
        save_str("vm", s.vm);
    });
    notify(VOICE_SETTING_HATCH);
}

esp_err_t voice_settings_set_hatch_token(const char *token, bool append)
{
    esp_err_t err = ESP_OK;
    LOCKED({
        size_t have = append ? strlen(s.token) : 0;
        size_t add = strlen(token ? token : "");
        if (have + add > VOICE_TOKEN_MAX) {
            err = ESP_ERR_INVALID_SIZE;
        } else {
            memcpy(s.token + have, token, add);
            s.token[have + add] = '\0';
            save_str("token", s.token);
        }
    });
    if (err == ESP_OK) {
        notify(VOICE_SETTING_HATCH);
    }
    return err;
}

#if CONFIG_VOICE_WAKEWORD_ENABLE
/* The wake word opt-in, kept apart (and last) so builds without the feature
 * compile this file exactly as before. Read from NVS on first use, which is
 * voice_wakeword_init() after voice_settings_init(). Default off: listening is
 * an explicit opt-in. */
static bool s_wakeword_on, s_wakeword_loaded;

bool voice_settings_wakeword_on(void)
{
    if (!s_wakeword_loaded) {
        uint8_t b = 0;
        s_wakeword_on = nvs_get_u8(s_nvs, "ww_on", &b) == ESP_OK && b;
        s_wakeword_loaded = true;
    }
    return s_wakeword_on;
}

void voice_settings_set_wakeword_on(bool on)
{
    s_wakeword_on = on;
    s_wakeword_loaded = true;
    save_u8("ww_on", on);
    notify(VOICE_SETTING_WAKEWORD);
}
#endif

#if CONFIG_VOICE_PHOTO_NOTES
/* Photo with voice notes, kept apart like the wake word so builds without it
 * compile this file as before. Read from NVS on first use. Default off: the
 * camera takes photos only once the person turns it on. */
static atomic_bool s_photo_notes, s_photo_notes_loaded;

bool voice_settings_photo_notes(void)
{
    if (!atomic_load(&s_photo_notes_loaded)) {
        uint8_t b = 0;
        atomic_store(&s_photo_notes, nvs_get_u8(s_nvs, "photo_notes", &b) == ESP_OK && b);
        atomic_store(&s_photo_notes_loaded, true);
    }
    return atomic_load(&s_photo_notes);
}

void voice_settings_set_photo_notes(bool on)
{
    atomic_store(&s_photo_notes, on);
    atomic_store(&s_photo_notes_loaded, true);
    save_u8("photo_notes", on);
}
#endif
