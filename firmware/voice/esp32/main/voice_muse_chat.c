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

// The Voice PE borrows Muse's voice session (components/voice/
// voice_chat_session.cpp) without the rest of Muse. These stand in for the Muse
// settings, state, Wi-Fi and Link hooks it calls: the session always uses
// Link's paired account, Link's Noise host and Link's preferred VM.

#include "voice_muse_chat.h"

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"

#include "app.h"
#include "config_store.h"
#include "identity.h"
#include "voice_server_hosts.h"
#include "wifi_mgr.h"

#include "voice_link.h"
#include "voice_settings.h"
#include "voice_state.h"
#include "voice_wifi.h"
#if CONFIG_VOICE_REALTIME_VOICE
#include "voice_session_call.h"
#endif

// The session task's stack is in PSRAM, where reading flash would crash, so
// what it asks for comes from here rather than NVS.
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_linked;
static char s_host[VOICE_HOST_MAX + 1];

void voice_hatch_refresh(void) {
    char host[VOICE_HOST_MAX + 1];
    if (!config_get_str("noise_host", host, sizeof(host)) || !voice_server_noise_allowed(host)) {
        host[0] = '\0';
    }
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_host, host, sizeof(s_host));
    portEXIT_CRITICAL(&s_lock);
    atomic_store(&s_linked, config_is_provisioned());
}

bool voice_link_hatch_linked(void) {
    return atomic_load(&s_linked);
}

// app_hatch_vm_credentials does its work on a task of its own.
bool voice_link_hatch_vm(const char *want_vm, char *vm_id, size_t id_cap, char *vm_name,
                        size_t name_cap, char **vm_token) {
    return atomic_load(&s_linked) &&
           app_hatch_vm_credentials(want_vm, vm_id, id_cap, vm_name, name_cap, vm_token);
}

bool voice_wifi_connected(void) {
    return wifi_mgr_is_connected();
}

// Empty: the session falls back to its default host.
void voice_settings_hatch_host(char out[VOICE_HOST_MAX + 1]) {
    portENTER_CRITICAL(&s_lock);
    strlcpy(out, s_host, VOICE_HOST_MAX + 1);
    portEXIT_CRITICAL(&s_lock);
}

// No VM of its own: Link's preferred one.
void voice_settings_hatch_vm(char out[VOICE_VM_MAX + 1]) {
    out[0] = '\0';
}

// No token of its own: Link's account.
void voice_settings_hatch_token(char out[VOICE_TOKEN_MAX + 1]) {
    out[0] = '\0';
}

size_t voice_settings_hatch_token_len(void) {
    return 0;
}

// No screen to show replies on: anything played goes to the speaker.
bool voice_settings_speaker_on(void) {
    return true;
}

// Muse's default page, for boards that never show reply text. A board that
// does defines its own.
__attribute__((weak)) void voice_state_page(const char *text, int *cols, int *lines) {
    (void)text;
    *cols = 16;
    *lines = 2;
}

#if CONFIG_VOICE_REALTIME_VOICE
// The call names Link's node as its device (a RAM string set at boot).
const char *voice_session_call_device_id(void) {
    return identity_node_id();
}
#endif
