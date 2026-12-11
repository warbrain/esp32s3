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

#include "voice_chat_priv.h"

#include <string.h>

#include "freertos/FreeRTOS.h"

#include "voice_link.h"
#include "voice_settings.h"
#include "voice_wifi.h"

/* Connection state as last reported by the session task (voice_chat_session.cpp). */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static voice_hatch_state_t s_result = VOICE_HATCH_UNTESTED;
static char s_detail[48];
static char s_vm_id[64];

void voice_hatch_report(voice_hatch_state_t state, const char *detail)
{
    portENTER_CRITICAL(&s_lock);
    s_result = state;
    strlcpy(s_detail, detail, sizeof(s_detail));
    portEXIT_CRITICAL(&s_lock);
}

void voice_hatch_report_vm(const char *vm_id)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_vm_id, vm_id, sizeof(s_vm_id));
    portEXIT_CRITICAL(&s_lock);
}

bool voice_hatch_configured(void)
{
    return voice_settings_hatch_token_len() > 0 || voice_link_hatch_linked();
}

void voice_hatch_test(void)
{
    if (!voice_hatch_configured() || !voice_wifi_connected()) {
        return;
    }
    voice_hatch_report(VOICE_HATCH_TESTING, "Connecting...");
    voice_hatch_chat_connect();
}

void voice_hatch_config_changed(void)
{
    voice_hatch_report(VOICE_HATCH_UNTESTED, "");
    voice_hatch_report_vm("");
    voice_hatch_chat_forget();
}

void voice_hatch_status(voice_hatch_status_t *out)
{
    if (!voice_hatch_configured()) {
        out->state = VOICE_HATCH_NOT_SET;
        strlcpy(out->detail, "Pair in the Muse app", sizeof(out->detail));
        out->vm_id[0] = '\0';
        return;
    }
    portENTER_CRITICAL(&s_lock);
    out->state = s_result;
    strlcpy(out->detail, s_detail, sizeof(out->detail));
    strlcpy(out->vm_id, s_vm_id, sizeof(out->vm_id));
    portEXIT_CRITICAL(&s_lock);
    if (!voice_wifi_connected() && out->state != VOICE_HATCH_TESTING) {
        out->state = VOICE_HATCH_OFFLINE;
        strlcpy(out->detail, "Waiting for Wi-Fi", sizeof(out->detail));
    } else if (out->state == VOICE_HATCH_UNTESTED && !out->detail[0]) {
        strlcpy(out->detail, "Connects when you talk", sizeof(out->detail));
    }
}

const char *voice_hatch_state_name(voice_hatch_state_t state)
{
    switch (state) {
    case VOICE_HATCH_NOT_SET: return "Not set up";
    case VOICE_HATCH_OFFLINE: return "Offline";
    case VOICE_HATCH_UNTESTED: return "Saved";
    case VOICE_HATCH_TESTING: return "Connecting";
    case VOICE_HATCH_REACHABLE: return "Connected";
    case VOICE_HATCH_UNREACHABLE: return "Can't connect";
    }
    return "";
}
