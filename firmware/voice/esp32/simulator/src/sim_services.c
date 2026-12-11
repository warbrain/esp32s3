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

#include "sim_services.h"

#include <stdio.h>
#include <string.h>

#include "voice_console.h"
#include "voice_audio.h"
#include "voice_device_input.h"
#include "voice_menu.h"
#include "voice_settings.h"
#include "voice_settings_ui.h"
#include "voice_session.h"

/* The preview drives modes directly; it has no live call transport. */
static bool s_in_call;
bool voice_session_in_call(void) { return s_in_call; }
bool voice_session_reply_waiting(void) { return false; }
voice_session_view_t voice_session_call_view(void) { return s_in_call ? VOICE_VOICE_VIEW_SPEAKING : VOICE_VOICE_VIEW_NONE; }

#define SIM_DEFAULT_NAME "MuseGadget-SIM001"
#define SIM_DEFAULT_SSID "Muse Simulator"

static voice_wifi_status_t s_wifi = {
    .state = VOICE_WIFI_CONNECTED,
    .ssid = SIM_DEFAULT_SSID,
    .ip = "192.0.2.2",
    .rssi = -45,
};
static voice_ble_status_t s_ble = {
    .state = VOICE_BLE_CONNECTED,
    .secure = true,
    .name = SIM_DEFAULT_NAME,
};
static voice_hatch_status_t s_chat = {
    .state = VOICE_HATCH_REACHABLE,
};
static voice_link_state_t s_link = VOICE_LINK_ONLINE;
static int s_brightness = 75;
static int s_volume = 70;
static bool s_speaker = true;

static void copy_text(char *out, size_t cap, const char *text)
{
    if (!cap) {
        return;
    }
    if (!text) {
        text = "";
    }
    size_t n = strlen(text);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, text, n);
    out[n] = '\0';
}

void sim_services_reset(void)
{
    s_wifi = (voice_wifi_status_t){
        .state = VOICE_WIFI_CONNECTED,
        .ssid = SIM_DEFAULT_SSID,
        .ip = "192.0.2.2",
        .rssi = -45,
    };
    s_ble = (voice_ble_status_t){
        .state = VOICE_BLE_CONNECTED,
        .secure = true,
        .name = SIM_DEFAULT_NAME,
    };
    s_chat = (voice_hatch_status_t){
        .state = VOICE_HATCH_REACHABLE,
    };
    s_link = VOICE_LINK_ONLINE;
    s_brightness = 75;
    s_volume = 70;
    s_speaker = true;
    s_in_call = false;
}

void sim_services_set_wifi(voice_wifi_state_t state, const char *ssid)
{
    s_wifi.state = state;
    copy_text(s_wifi.ssid, sizeof(s_wifi.ssid), ssid);
    copy_text(s_wifi.ip, sizeof(s_wifi.ip), state == VOICE_WIFI_CONNECTED ? "192.0.2.2" : "");
    s_wifi.rssi = state == VOICE_WIFI_CONNECTED ? -45 : 0;
    s_wifi.detail[0] = '\0';
}

void sim_services_set_ble(voice_ble_state_t state, const char *name, uint32_t passkey)
{
    s_ble.state = state;
    s_ble.passkey = passkey;
    s_ble.secure = state == VOICE_BLE_CONNECTED;
    copy_text(s_ble.name, sizeof(s_ble.name), name);
}

void sim_services_set_paired(bool paired)
{
    if (!paired) {
        s_chat.state = VOICE_HATCH_NOT_SET;
        s_chat.detail[0] = '\0';
    } else if (s_chat.state == VOICE_HATCH_NOT_SET) {
        s_chat.state = VOICE_HATCH_REACHABLE;
    }
}

void sim_services_set_chat_status(voice_hatch_state_t state, const char *detail)
{
    s_chat.state = state;
    copy_text(s_chat.detail, sizeof(s_chat.detail), detail);
}

void sim_services_set_link_state(voice_link_state_t state)
{
    s_link = state;
}

void sim_services_set_brightness(int pct)
{
    if (pct < 10) {
        pct = 10;
    } else if (pct > 100) {
        pct = 100;
    }
    s_brightness = pct;
}

void sim_services_set_speaker(bool on)
{
    s_speaker = on;
}

int voice_settings_brightness(void)
{
    return s_brightness;
}

int voice_settings_volume(void) { return s_volume; }
void voice_settings_set_volume(int pct) { s_volume = pct; }
void voice_audio_set_volume(int pct) { (void)pct; }

bool voice_settings_speaker_on(void)
{
    return s_speaker;
}

void voice_settings_set_brightness(int pct)
{
    sim_services_set_brightness(pct);
}

void voice_settings_set_speaker_on(bool on)
{
    sim_services_set_speaker(on);
}

/* Text size: the screen's default until someone picks one, as on a board. */
static int s_text_default = VOICE_TEXT_SMALL;
int voice_settings_text_size(void) { return s_text_default; }
void voice_settings_set_text_size_default(int size) { s_text_default = size; }

void voice_wifi_status(voice_wifi_status_t *out)
{
    if (out) {
        *out = s_wifi;
    }
}

bool voice_wifi_connected(void)
{
    return s_wifi.state == VOICE_WIFI_CONNECTED;
}

void voice_ble_status(voice_ble_status_t *out)
{
    if (out) {
        *out = s_ble;
    }
}

void voice_hatch_status(voice_hatch_status_t *out)
{
    if (out) {
        *out = s_chat;
    }
}

/* The latest-reply harness links the production text helpers. */
#if !CONFIG_VOICE_LATEST_REPLY
void voice_chat_set_caption_px(int width_px, int (*glyph_px)(uint32_t letter, uint32_t next))
{
    (void)width_px;
    (void)glyph_px;
}
#endif

voice_link_state_t voice_link_state(void)
{
    return s_link;
}

void voice_settings_ui_build(lv_obj_t *tile)
{
    lv_obj_t *label = lv_label_create(tile);
    lv_label_set_text(label, "Settings unavailable in preview");
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(label);
}

void voice_settings_ui_tick(bool visible)
{
    (void)visible;
}

bool voice_settings_ui_in_subpage(void)
{
    return false;
}

void voice_menu_key(voice_menu_key_t key)
{
    (void)key;
}

bool voice_menu_is_open(void)
{
    return false;
}

void voice_menu_build(lv_obj_t *parent, int w, int h)
{
    (void)parent;
    (void)w;
    (void)h;
}

bool voice_menu_tick(float now)
{
    (void)now;
    return false;
}

void voice_menu_close(void)
{
}

bool voice_console_write(const void *buf, size_t n)
{
    if (!n) {
        return true;
    }
    return buf && fwrite(buf, 1, n, stdout) == n && fflush(stdout) == 0;
}

void voice_input_touch_talk(bool pressed)
{
    (void)pressed;
}

void sim_services_set_call(bool on)
{
    s_in_call = on;
}

#if CONFIG_VOICE_UI_THEME
static voice_theme_mode_t s_ui_theme;
voice_theme_mode_t voice_settings_theme(void) {return s_ui_theme;}
esp_err_t voice_settings_set_theme(voice_theme_mode_t mode) {s_ui_theme=mode;return ESP_OK;}
#endif
