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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "sdkconfig.h"
#if CONFIG_VOICE_UI_THEME
#include "voice_theme_policy.h"
#endif
#if CONFIG_VOICE_AVATAR_SYNC
#include "voice_avatar_render.h"
#endif

/*
 * User settings, persisted in NVS. Setters save immediately and then notify the
 * change listener (from the caller's task), which applies the setting to the
 * hardware. Brightness, auto-sleep and the speaker are polled where they're used,
 * as is the reply text size, which notifies nothing.
 */

#define VOICE_SSID_MAX 32
#define VOICE_PASS_MAX 64
#define VOICE_HOST_MAX 63
#define VOICE_VM_MAX 63
#define VOICE_TOKEN_MAX 1023

#define VOICE_MIC_GAIN_MAX 36      /* dB; ES7210 PGA, applied in 3 dB steps */

typedef enum {
    VOICE_SETTING_VOLUME,
    VOICE_SETTING_SPEAKER,
    VOICE_SETTING_MIC_GAIN,
    VOICE_SETTING_BRIGHTNESS,
    VOICE_SETTING_SLEEP,
    VOICE_SETTING_WIFI,          /* on/off or credentials */
    VOICE_SETTING_BLE,
    VOICE_SETTING_HATCH,
    VOICE_SETTING_VOICE_NOTES,
#if CONFIG_VOICE_LOCAL_VOICE
    VOICE_SETTING_AUTO_DICTATION,
#endif
#if CONFIG_VOICE_AVATAR_SYNC
    VOICE_SETTING_AVATAR,
#endif
#if CONFIG_VOICE_WAKEWORD_ENABLE
    VOICE_SETTING_WAKEWORD,      /* the wake word opt-in changed */
#endif
} voice_setting_t;

typedef void (*voice_setting_cb_t)(voice_setting_t what);

esp_err_t voice_settings_init(void);
void voice_settings_set_listener(voice_setting_cb_t cb);
#if CONFIG_VOICE_AVATAR_SYNC
voice_avatar_source_t voice_settings_avatar_source(void);
/* Call from the backend's flash-safe worker, not a UI event handler. */
esp_err_t voice_settings_set_avatar_source(voice_avatar_source_t source);
#endif

#if CONFIG_VOICE_UI_THEME
voice_theme_mode_t voice_settings_theme(void);
esp_err_t voice_settings_set_theme(voice_theme_mode_t mode);
#endif

int voice_settings_volume(void);         /* 0..100 */
bool voice_settings_speaker_on(void);    /* off: replies are shown, not played */
#if CONFIG_VOICE_LOCAL_VOICE
typedef enum {
    VOICE_LANGUAGE_CHINESE,
    VOICE_LANGUAGE_ENGLISH,
} voice_language_t;

voice_language_t voice_settings_language(void);
esp_err_t voice_settings_set_language(voice_language_t language);
bool voice_settings_show_recent_transcript(void);
esp_err_t voice_settings_set_show_recent_transcript(bool show);
bool voice_settings_auto_dictation(void);
void voice_settings_set_auto_dictation(bool on);
/* Polled by the local voice task. Both are on unless saved otherwise. */
bool voice_settings_background_listening(void);
void voice_settings_set_background_listening(bool enabled);
bool voice_settings_vad_enabled(void);
void voice_settings_set_vad_enabled(bool enabled);
#endif
int voice_settings_mic_gain(void);       /* dB, 0..VOICE_MIC_GAIN_MAX */
int voice_settings_brightness(void);     /* 10..100 */
int voice_settings_sleep_s(void);        /* 0 = never */
#if CONFIG_VOICE_MOTION_GESTURES
bool voice_settings_lift_wake(void);
bool voice_settings_face_down_quiet(void);
void voice_settings_set_lift_wake(bool on);
void voice_settings_set_face_down_quiet(bool on);
#endif
/* The size of reply text on screen, from Extra small to Extra large. Until
 * it's chosen, the screen's own default (voice_settings_set_text_size_default). */
enum { VOICE_TEXT_XSMALL, VOICE_TEXT_SMALL, VOICE_TEXT_MEDIUM, VOICE_TEXT_LARGE, VOICE_TEXT_XLARGE, VOICE_TEXT_SIZES };
int voice_settings_text_size(void);
/* The UI's size for a person who hasn't chosen one: what the screen showed
 * before the setting existed. Not saved. */
void voice_settings_set_text_size_default(int size);
bool voice_settings_wifi_on(void);
bool voice_settings_ble_on(void);
/* StopWatch: false selects realtime PTT; true selects voice notes only. */
bool voice_settings_voice_notes(void);
void voice_settings_set_voice_notes(bool on);
#if CONFIG_VOICE_WAKEWORD_ENABLE
bool voice_settings_wakeword_on(void);   /* hands-free listening opt-in; default off */
#endif
/* With CONFIG_VOICE_APP_VIEW, Apps in Settings (off until the person turns
 * them on): whether the gadget runs the apps their Muse makes. Changing it
 * restarts the gadget, so Muse learns of the app commands as it reconnects. */
bool voice_settings_apps_on(void);
void voice_settings_set_apps_on(bool on);
#if CONFIG_VOICE_PHOTO_NOTES
/* Photo with voice notes (voice_photo_note.h); default off. */
bool voice_settings_photo_notes(void);
void voice_settings_set_photo_notes(bool on);
#endif

void voice_settings_hatch_host(char out[VOICE_HOST_MAX + 1]);
void voice_settings_hatch_vm(char out[VOICE_VM_MAX + 1]);
void voice_settings_hatch_token(char out[VOICE_TOKEN_MAX + 1]);
size_t voice_settings_hatch_token_len(void);

void voice_settings_set_volume(int pct);
void voice_settings_set_speaker_on(bool on);
void voice_settings_set_mic_gain(int db);
void voice_settings_set_brightness(int pct);
void voice_settings_set_sleep_s(int secs);
void voice_settings_set_text_size(int size);
void voice_settings_set_wifi_on(bool on);
void voice_settings_set_ble_on(bool on);
#if CONFIG_VOICE_WAKEWORD_ENABLE
void voice_settings_set_wakeword_on(bool on);
#endif
/* A network name is remembered first among the saved ones and joined now;
 * an empty ssid forgets every saved network. */
void voice_settings_set_wifi(const char *ssid, const char *pass);
/* False, changing nothing, for a server this build doesn't allow
 * (voice_server_hosts.h); empty means the default. */
bool voice_settings_set_hatch_host(const char *host);
void voice_settings_set_hatch_vm(const char *vm);
/* append=true adds to the stored token (for chunked BLE writes). */
esp_err_t voice_settings_set_hatch_token(const char *token, bool append);
