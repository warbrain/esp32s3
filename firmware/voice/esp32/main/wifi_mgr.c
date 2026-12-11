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

#include "wifi_mgr.h"
#include "wifi_known.h"
#include "network_proxy_tls.h"

#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "soc/soc_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"

#include "link_events.h"
#if CONFIG_VOICE_LOCAL_VOICE
#include "local_voice/local_voice.h"
#endif

static const char *TAG = "link.wifi";

#define BIT_CONNECTED   BIT0
#define BIT_FAIL        BIT1
#define BIT_GOT_IP      BIT2

#define MAX_CACHED_SCANS 25
// Raw per-BSSID records to pull before collapsing to one entry per SSID.
// A dual-band/mesh network reports one BSSID per radio, so this is larger
// than the unique-SSID cap to avoid dropping a network whose BSSIDs are dense.
#define SCAN_MAX_RECORDS 40

static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_scan_mutex = NULL;
static SemaphoreHandle_t s_cache_mutex = NULL;
static esp_netif_t *s_sta_netif;
static bool s_inited = false;
static atomic_bool s_connecting = ATOMIC_VAR_INIT(false);
static atomic_int s_join_event_failure = ATOMIC_VAR_INIT(WIFI_JOIN_FAILED);
// The network wifi_mgr_connect() is joining, for status screens.
static portMUX_TYPE s_join_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_join_ssid[33];
static struct {
    char ssid[33];
    bool has_password;
    bool require_owe;
} s_target_ap;
static bool s_keep_connected = false;    // true once we've ever had a successful association
static atomic_bool s_connect_pending = ATOMIC_VAR_INIT(false);
// Not joined or joining: nothing for wifi_mgr_connect() to tear down first.
static atomic_bool s_sta_idle = ATOMIC_VAR_INIT(true);
static int s_retry = 0;
static int s_reconnect_backoff_ms = 1000;  // grows on consecutive failures
// Connectivity history: record only IP-up/down transitions, not every retry.
static bool s_has_ip = false;
static int64_t s_ip_lost_us = 0;
#if CONFIG_VOICE_LOCAL_VOICE
static unsigned s_voice_wifi_channel;
static int s_voice_wifi_rssi;

size_t local_voice_wifi_diagnostics(char *out, size_t capacity) {
    return link_events_format_wifi(out, capacity);
}

static void record_voice_wifi_down(unsigned reason, int rssi) {
    if (!s_has_ip) return;
    s_has_ip = false;
    s_ip_lost_us = esp_timer_get_time();
    link_events_record(LINK_EVENT_WIFI_DOWN, "reason=%u rssi=%d channel=%u",
                       reason, rssi, s_voice_wifi_channel);
}
#endif
#define MAX_INITIAL_RETRY        3
#define RECONNECT_BACKOFF_MIN_MS 1000
#define RECONNECT_BACKOFF_MAX_MS 60000

static wifi_scan_entry_t s_cache[MAX_CACHED_SCANS];
static int s_cache_count = 0;

// Cache the strongest BSSID per SSID and authentication mode. A stronger open
// AP with the same SSID must not replace the WPA2/WPA3 candidate.
// wifi_mgr_connect uses this to target a specific AP with
// WIFI_FAST_SCAN, skipping the ~10s all-channel re-scan the driver does
// when selecting by signal across all BSSIDs.
typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    wifi_auth_mode_t auth_mode;
} bssid_cache_entry_t;

static bssid_cache_entry_t s_bssid_cache[SCAN_MAX_RECORDS];
static int s_bssid_cache_count = 0;
// Guards s_bssid_cache: a scan and a connect (both holding s_scan_mutex)
// update and read it, and so does the event loop's GOT_IP (which caches the AP,
// which can't take s_scan_mutex: a connect holds it while it waits for that
// very event) and wifi_mgr_has_cached_ap. Held for copies only, never a log.
static portMUX_TYPE s_bssid_lock = portMUX_INITIALIZER_UNLOCKED;

// The access point just joined goes into the cache too (the one actually
// associated with, replacing a scan's strongest for that SSID), so a rejoin
// after a drop goes straight to it (wifi_mgr_has_cached_ap).
static void cache_ap(const wifi_ap_record_t *ap) {
    const char *ssid = (const char *)ap->ssid;
    portENTER_CRITICAL(&s_bssid_lock);
    int k = -1;
    int weakest = 0;
    for (int i = 0; i < s_bssid_cache_count; i++) {
        if (s_bssid_cache[i].auth_mode == ap->authmode &&
            strcmp(s_bssid_cache[i].ssid, ssid) == 0) {
            k = i;
            break;
        }
        if (s_bssid_cache[i].rssi < s_bssid_cache[weakest].rssi) weakest = i;
    }
    if (k < 0) k = s_bssid_cache_count < SCAN_MAX_RECORDS ? s_bssid_cache_count++ : weakest;
    bssid_cache_entry_t *e = &s_bssid_cache[k];
    strlcpy(e->ssid, ssid, sizeof(e->ssid));
    memcpy(e->bssid, ap->bssid, sizeof(e->bssid));
    e->rssi = ap->rssi;
    e->channel = ap->primary;
    e->auth_mode = ap->authmode;
    portEXIT_CRITICAL(&s_bssid_lock);
}

// A drop leaves the joined AP's cached signal at the last one heard, so a
// gadget that moved away from it probes for a nearer one next time
// (wifi_mgr_has_cached_ap's floor) instead of going straight back.
static void cache_disconnect_rssi(const wifi_event_sta_disconnected_t *ev) {
    if (!ev || ev->rssi >= 0) return;
    portENTER_CRITICAL(&s_bssid_lock);
    for (int i = 0; i < s_bssid_cache_count; i++) {
        if (memcmp(s_bssid_cache[i].bssid, ev->bssid, sizeof(ev->bssid)) == 0) {
            s_bssid_cache[i].rssi = ev->rssi;
        }
    }
    portEXIT_CRITICAL(&s_bssid_lock);
}

static bool compatible_auth(wifi_auth_mode_t mode, bool has_password) {
    if (has_password) {
        return mode == WIFI_AUTH_WPA2_PSK || mode == WIFI_AUTH_WPA_WPA2_PSK ||
               mode == WIFI_AUTH_WPA3_PSK || mode == WIFI_AUTH_WPA2_WPA3_PSK;
    }
#if CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA
    if (mode == WIFI_AUTH_OWE) return true;
#endif
    return mode == WIFI_AUTH_OPEN;
}

static bool find_cached_ap(const char *ssid, bool has_password, bool require_owe, int min_rssi,
                           bssid_cache_entry_t *out) {
    if (!ssid || !ssid[0]) return false;
    int best = -1;
    portENTER_CRITICAL(&s_bssid_lock);
    for (int i = 0; i < s_bssid_cache_count; i++) {
        const bssid_cache_entry_t *candidate = &s_bssid_cache[i];
        if (candidate->rssi < min_rssi || strcmp(candidate->ssid, ssid) != 0 ||
            !compatible_auth(candidate->auth_mode, has_password) ||
            (require_owe && candidate->auth_mode != WIFI_AUTH_OWE)) continue;

        // Prefer encrypted OWE to a same-name open AP for a passwordless join.
        if (best < 0 || (candidate->auth_mode == WIFI_AUTH_OWE &&
                         s_bssid_cache[best].auth_mode != WIFI_AUTH_OWE) ||
            (s_bssid_cache[best].auth_mode != WIFI_AUTH_OWE &&
             candidate->rssi > s_bssid_cache[best].rssi)) {
            best = i;
        }
    }
    if (best >= 0 && out) *out = s_bssid_cache[best];
    portEXIT_CRITICAL(&s_bssid_lock);
    return best >= 0;
}

bool wifi_mgr_has_cached_ap(const char *ssid, bool has_password, int min_rssi) {
    return find_cached_ap(ssid, has_password, false, min_rssi, NULL);
}

static bool read_verified_ap(wifi_ap_record_t *ap) {
    if (esp_wifi_sta_get_ap_info(ap) != ESP_OK) return false;
    ap->ssid[sizeof(ap->ssid) - 1] = '\0';
    portENTER_CRITICAL(&s_join_lock);
    const bool valid = s_target_ap.ssid[0] && strcmp((const char *)ap->ssid, s_target_ap.ssid) == 0 &&
        compatible_auth(ap->authmode, s_target_ap.has_password) &&
        s_target_ap.require_owe == (ap->authmode == WIFI_AUTH_OWE);
    portEXIT_CRITICAL(&s_join_lock);
    return valid;
}
static struct {
    char ssid[33];
    uint8_t channel;
} s_channel_hint;

static bool channel_hint_valid(uint8_t channel) {
    return (channel >= 1 && channel <= 13)
           || (channel >= 36 && channel <= 64 && channel % 4 == 0)
           || (channel >= 100 && channel <= 144 && channel % 4 == 0)
           || (channel >= 149 && channel <= 177 && (channel - 149) % 4 == 0);
}

static void reconnect_timer_cb(TimerHandle_t t) {
    ESP_LOGI(TAG, "reconnect attempt (post-association)");
    atomic_store(&s_sta_idle, false);
    esp_wifi_connect();
}

static TimerHandle_t s_reconnect_timer = NULL;

static void schedule_reconnect(void) {
    if (!s_reconnect_timer) {
        s_reconnect_timer = xTimerCreate("wifi_rcn",
                                         pdMS_TO_TICKS(s_reconnect_backoff_ms),
                                         pdFALSE, NULL, reconnect_timer_cb);
    } else {
        xTimerChangePeriod(s_reconnect_timer,
                           pdMS_TO_TICKS(s_reconnect_backoff_ms), 0);
    }
    xTimerStart(s_reconnect_timer, 0);
    ESP_LOGI(TAG, "reconnect scheduled in %dms", s_reconnect_backoff_ms);

    // Exponential backoff, capped.
    s_reconnect_backoff_ms *= 2;
    if (s_reconnect_backoff_ms > RECONNECT_BACKOFF_MAX_MS) {
        s_reconnect_backoff_ms = RECONNECT_BACKOFF_MAX_MS;
    }
}

#if CONFIG_VOICE_ENABLED
// A saved channel only says where the last AP was: on a mesh, the node found
// there can be a room too far, and a join to it limps along at -80 dBm. The
// fast scan skips APs weaker than this and goes on to the other channels.
#define FAST_SCAN_MIN_RSSI (-75)

// With no AP above the floor, take the strongest there is.
static bool drop_rssi_floor(uint8_t reason) {
    if (reason != WIFI_REASON_NO_AP_FOUND
        && reason != WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD) {
        return false;
    }
    wifi_config_t wc;
    if (esp_wifi_get_config(WIFI_IF_STA, &wc) != ESP_OK
        || wc.sta.threshold.rssi != FAST_SCAN_MIN_RSSI) {
        return false;
    }
    wc.sta.threshold.rssi = 0;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    if (esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK) return false;
    ESP_LOGI(TAG, "no AP above %d dBm; joining the strongest",
             FAST_SCAN_MIN_RSSI);
    return true;
}
#else
static bool drop_rssi_floor(uint8_t reason) {
    (void)reason;
    return false;
}
#endif

// wifi_mgr_connect() pins the strongest BSSID from the last scan, and
// reconnects after an association reuse that config. Once that AP is gone
// (a mesh node unplugged, a new router), look for the network on every
// channel instead of retrying the vanished BSSID forever.
static bool unpin_bssid(uint8_t reason) {
    if (reason != WIFI_REASON_NO_AP_FOUND
        && reason != WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY
        && reason != WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD
        && reason != WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD) {
        return false;
    }
    wifi_config_t wc;
    if (esp_wifi_get_config(WIFI_IF_STA, &wc) != ESP_OK || !wc.sta.bssid_set) {
        return false;
    }
    wc.sta.bssid_set = false;
    memset(wc.sta.bssid, 0, sizeof(wc.sta.bssid));
    wc.sta.channel = 0;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    if (esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK) return false;
    ESP_LOGI(TAG, "pinned AP not found; scanning every channel for the network");
    return true;
}

static void note_join_disconnect(uint8_t reason) {
    wifi_join_failure_t failure;
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        failure = WIFI_JOIN_NOT_FOUND;
        break;
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        failure = WIFI_JOIN_SECURITY;
        break;
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        failure = WIFI_JOIN_AUTH;
        break;
    default:
        return;
    }
    // Retain the strongest evidence if a later retry has less to report.
    if ((int)failure > atomic_load(&s_join_event_failure)) {
        atomic_store(&s_join_event_failure, failure);
    }
}

static wifi_join_failure_t classify_join_failure(EventBits_t bits) {
    if (!(bits & BIT_FAIL) && (bits & BIT_CONNECTED)) return WIFI_JOIN_NO_IP;
    wifi_join_failure_t failure = (wifi_join_failure_t)atomic_load(&s_join_event_failure);
    if (failure == WIFI_JOIN_FAILED && !(bits & BIT_FAIL)) return WIFI_JOIN_TIMEOUT;
    return failure;
}

static const char *join_failure_name(wifi_join_failure_t failure) {
    switch (failure) {
    case WIFI_JOIN_NOT_FOUND: return "not_found";
    case WIFI_JOIN_SECURITY: return "security";
    case WIFI_JOIN_AUTH: return "auth";
    case WIFI_JOIN_NO_IP: return "no_ip";
    case WIFI_JOIN_TIMEOUT: return "timeout";
    default: return "failed";
    }
}

static void event_handler(void *arg, esp_event_base_t base,
                          int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // Don't auto-connect — wait for explicit wifi_mgr_connect() call.
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        if (s_connecting) atomic_store(&s_join_event_failure, WIFI_JOIN_FAILED);
        xEventGroupSetBits(s_events, BIT_CONNECTED);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
#if CONFIG_VOICE_LOCAL_VOICE
        local_voice_wifi_offline();
#endif
        const wifi_event_sta_disconnected_t *ev =
            (const wifi_event_sta_disconnected_t *)data;
        const char *stage = s_has_ip ? "connected" :
            (xEventGroupGetBits(s_events) & BIT_CONNECTED) ? "dhcp" : "association";
        ESP_LOGW(TAG, "station disconnected stage=%s reason=%u rssi=%d",
                 stage, ev ? ev->reason : 0, ev ? ev->rssi : 0);

        if (s_has_ip) {
#if CONFIG_VOICE_LOCAL_VOICE
            record_voice_wifi_down(ev ? ev->reason : 0u, ev ? ev->rssi : s_voice_wifi_rssi);
#else
            s_has_ip = false;
            s_ip_lost_us = esp_timer_get_time();
            link_events_record(LINK_EVENT_WIFI_DOWN, "esp-idf reason=%u rssi=%d",
                               ev ? ev->reason : 0u, ev ? ev->rssi : 0);
#endif
            cache_disconnect_rssi(ev);
        }

        xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
        atomic_store(&s_sta_idle, true);
        if (s_connecting && !(xEventGroupGetBits(s_events) & BIT_FAIL)) {
            // Initial connect: retry up to MAX_INITIAL_RETRY, then fail.
            // A miss under a scan shortcut gets its own unrestricted attempt.
            if (ev && (unpin_bssid(ev->reason) || drop_rssi_floor(ev->reason))) {
                atomic_store(&s_sta_idle, false);
                esp_wifi_connect();
            } else {
                if (ev) note_join_disconnect(ev->reason);
                if (s_retry < MAX_INITIAL_RETRY) {
                    s_retry++;
                    ESP_LOGI(TAG, "retry connect (%d/%d)", s_retry, MAX_INITIAL_RETRY);
                    atomic_store(&s_sta_idle, false);
                    esp_wifi_connect();
                } else {
                    xEventGroupSetBits(s_events, BIT_FAIL);
                }
            }
        } else if (s_keep_connected) {
            // Post-association drop. Reconnect forever with exponential backoff.
            ESP_LOGW(TAG, "wifi disconnected post-association, scheduling reconnect");
            if (ev) unpin_bssid(ev->reason);
            schedule_reconnect();
        }
#if CONFIG_VOICE_LOCAL_VOICE
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        local_voice_wifi_offline();
        record_voice_wifi_down(0, s_voice_wifi_rssi);
        xEventGroupClearBits(s_events, BIT_GOT_IP);
#endif
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        wifi_ap_record_t ap;
        if (!read_verified_ap(&ap)) {
            ESP_LOGW(TAG, "Wi-Fi IP ignored: association or authentication did not match the requested network");
            if (s_connecting) xEventGroupSetBits(s_events, BIT_FAIL);
            esp_wifi_disconnect();
            return;
        }
        ESP_LOGI(TAG, "got IP " IPSTR, IP2STR(&ev->ip_info.ip));
        cache_ap(&ap);
#if CONFIG_VOICE_LOCAL_VOICE
        s_voice_wifi_channel = ap.primary;
        s_voice_wifi_rssi = ap.rssi;
        if (!s_has_ip || ev->ip_changed) {
            const int64_t outage_ms = !s_has_ip && s_ip_lost_us != 0
                ? (esp_timer_get_time() - s_ip_lost_us) / 1000 : 0;
            link_events_record(LINK_EVENT_WIFI_UP, "changed=%u rssi=%d channel=%u outage_ms=%llu",
                               (unsigned)ev->ip_changed, s_voice_wifi_rssi, s_voice_wifi_channel,
                               (unsigned long long)outage_ms);
        }
        s_has_ip = true;
#else
        if (!s_has_ip) {
            s_has_ip = true;
            if (s_ip_lost_us) {
                link_events_record(LINK_EVENT_WIFI_UP, "got IP after %llus without Wi-Fi",
                                   (unsigned long long)((esp_timer_get_time() - s_ip_lost_us) / 1000000));
            } else {
                link_events_record(LINK_EVENT_WIFI_UP, "got IP");
            }
        }
#endif
        s_retry = 0;
        s_keep_connected = true;
        s_reconnect_backoff_ms = RECONNECT_BACKOFF_MIN_MS;  // reset on success
        xEventGroupSetBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
#if CONFIG_VOICE_LOCAL_VOICE
        local_voice_wifi_online(ev->ip_changed);
#endif
    }
}

void wifi_mgr_init(void) {
    if (s_inited) return;
    s_events = xEventGroupCreate();
    s_scan_mutex = xSemaphoreCreateMutex();
    s_cache_mutex = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));
#if CONFIG_VOICE_LOCAL_VOICE
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_LOST_IP, &event_handler, NULL, NULL));
#endif

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_country_t country = {
        .cc = "US", .schan = 1, .nchan = 13,
        .policy = WIFI_COUNTRY_POLICY_MANUAL,
    };
    ESP_ERROR_CHECK(esp_wifi_set_country(&country));
    ESP_ERROR_CHECK(esp_wifi_start());
#if SOC_WIFI_SUPPORT_5G
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
#endif
#ifdef CONFIG_HOMEHUB_WIFI_MIN_MODEM
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
#else
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
#endif
    s_inited = true;

    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        ESP_LOGI(TAG, "WIFI STA MAC: %02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        ESP_LOGW(TAG, "esp_wifi_get_mac failed");
    }
}

bool wifi_mgr_connect_with_auth(const char *ssid, const char *password, int timeout_ms,
                                bool require_owe, bool *owe, wifi_join_failure_t *failure) {
    if (failure) *failure = WIFI_JOIN_FAILED;
    if (!s_inited) wifi_mgr_init();

    network_proxy_config_t proxy;
    bool saved_owe = false;
    if (!wifi_known_get_settings(ssid, &proxy, &saved_owe)) return false;
    require_owe |= saved_owe;
    const bool has_password = password && password[0];
#if CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA
    const bool can_use_owe = !has_password;
#else
    const bool can_use_owe = false;
#endif
    if (require_owe && !can_use_owe) {
        if (failure) *failure = WIFI_JOIN_SECURITY;
        ESP_LOGW(TAG, "wifi_join outcome=security stage=config");
        network_proxy_wipe(&proxy, sizeof(proxy));
        return false;
    }

    TickType_t started = xTaskGetTickCount();
    TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    bool connected = false;
    wifi_join_failure_t result = WIFI_JOIN_FAILED;

    // Connect owns the radio. If an optional refresh scan is active, abort it
    // and wait for the scan task to release the shared operation mutex.
    s_connecting = false;
    s_keep_connected = false;
    if (s_reconnect_timer) xTimerStop(s_reconnect_timer, 0);
    atomic_store_explicit(&s_connect_pending, true, memory_order_release);
    bool scan_cancelled = false;
    while (xSemaphoreTake(s_scan_mutex, 0) != pdTRUE) {
        esp_err_t stop_err = esp_wifi_scan_stop();
        if (stop_err == ESP_OK && !scan_cancelled) {
            ESP_LOGI(TAG, "cancelled background scan for wifi connect");
            scan_cancelled = true;
        }
        if (xTaskGetTickCount() - started >= timeout_ticks) {
            if (failure) *failure = WIFI_JOIN_TIMEOUT;
            ESP_LOGW(TAG, "wifi_join outcome=timeout stage=radio");
            network_proxy_wipe(&proxy, sizeof(proxy));
            atomic_store_explicit(&s_connect_pending, false,
                                  memory_order_release);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    wifi_config_t wc = {0};
    // The driver reads these arrays without a terminator, so a 32-byte SSID
    // (the 802.11 maximum, which wifi_known and the scan picker accept) or a
    // 64-char PSK fills the whole field. wc is zeroed, so shorter values stay
    // NUL-padded.
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    if (password) {
        memcpy(wc.sta.password, password,
               strnlen(password, sizeof(wc.sta.password)));
    }
    wc.sta.threshold.authmode = has_password ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wc.sta.pmf_cfg.capable = true;
#if CONFIG_VOICE_ENABLED
    // Beacons between wakes in max modem sleep (Muse asleep on battery):
    // about 1 s at the usual 102.4 ms interval, a third of the wakes of the
    // default 3. Min modem sleep (awake between turns) wakes every DTIM.
    wc.sta.listen_interval = 10;
#endif

    // If we have a cached BSSID for this SSID from a recent scan, target it
    // directly with WIFI_FAST_SCAN. This skips the ~10s all-channel re-scan
    // the driver does with WIFI_ALL_CHANNEL_SCAN + WIFI_CONNECT_AP_BY_SIGNAL.
    // Fall back to the full scan when no cache is available (e.g. reconnect
    // after the AP changed channels).
    bssid_cache_entry_t ap;
    bool have_bssid = find_cached_ap(ssid, has_password, require_owe, INT8_MIN, &ap);
    if (have_bssid) {
        memcpy(wc.sta.bssid, ap.bssid, sizeof(wc.sta.bssid));
        wc.sta.bssid_set = true;
        wc.sta.channel = ap.channel;
        require_owe |= ap.auth_mode == WIFI_AUTH_OWE;
        ESP_LOGI(TAG, "using cached AP channel=%u auth=%u rssi=%d",
                 (unsigned)ap.channel, (unsigned)ap.auth_mode, ap.rssi);
    }
#if CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA
    if (require_owe) {
        wc.sta.owe_enabled = true;
        wc.sta.threshold.authmode = WIFI_AUTH_OWE;
        wc.sta.pmf_cfg.required = true;
    }
#endif

    bool have_channel_hint = !have_bssid && s_channel_hint.channel != 0
                             && strcmp(s_channel_hint.ssid, ssid) == 0;
    if (have_channel_hint) {
        wc.sta.channel = s_channel_hint.channel;
#if CONFIG_VOICE_ENABLED
        wc.sta.threshold.rssi = FAST_SCAN_MIN_RSSI;
#endif
        ESP_LOGI(TAG, "starting fast scan on saved channel %u",
                 wc.sta.channel);
    }

    if (have_bssid || have_channel_hint) {
        wc.sta.scan_method = WIFI_FAST_SCAN;
    } else {
        // No cached BSSID — full scan to find the best AP.
        wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    }

    // Let a join in progress (or a connection) wind down first; with none,
    // that would only cost half a second of every rejoin.
    if (!atomic_load(&s_sta_idle)) {
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    network_proxy_set_active(&proxy);
    network_proxy_wipe(&proxy, sizeof(proxy));

    s_retry = 0;
    portENTER_CRITICAL(&s_join_lock);
    strlcpy(s_join_ssid, ssid, sizeof(s_join_ssid));
    strlcpy(s_target_ap.ssid, ssid, sizeof(s_target_ap.ssid));
    s_target_ap.has_password = has_password;
    s_target_ap.require_owe = require_owe;
    portEXIT_CRITICAL(&s_join_lock);
    s_reconnect_backoff_ms = RECONNECT_BACKOFF_MIN_MS;
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_FAIL | BIT_GOT_IP);

    // esp_wifi_set_config returns ESP_ERR_WIFI_STATE while the STA is still
    // tearing down a prior association; poll briefly instead of failing the
    // connect (which would surface as a misleading wifi_failed).
    const char *stage = "config";
    esp_err_t err = ESP_OK;
    for (int i = 0; i < 30; i++) {  // ~1.5s budget @ 50ms
        err = esp_wifi_set_config(WIFI_IF_STA, &wc);
        if (err != ESP_ERR_WIFI_STATE) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (err != ESP_OK) {
        if (err == ESP_ERR_WIFI_PASSWORD) result = WIFI_JOIN_AUTH;
        ESP_LOGE(TAG, "wifi set_config failed: %s", esp_err_to_name(err));
        goto done;
    }
    atomic_store(&s_join_event_failure, WIFI_JOIN_FAILED);
    s_connecting = true;
    atomic_store(&s_sta_idle, false);
    stage = "association";
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        if (err == ESP_ERR_WIFI_PASSWORD) result = WIFI_JOIN_AUTH;
        ESP_LOGE(TAG, "wifi connect start failed: %s", esp_err_to_name(err));
        goto done;
    }

    TickType_t elapsed = xTaskGetTickCount() - started;
    TickType_t remaining = elapsed < timeout_ticks
                           ? timeout_ticks - elapsed : 0;
    EventBits_t bits = xEventGroupWaitBits(
        s_events, BIT_GOT_IP | BIT_FAIL,
        pdFALSE, pdFALSE, remaining);
    connected = (bits & BIT_GOT_IP) != 0;
    if (!connected) {
        result = classify_join_failure(bits);
        if (bits & BIT_CONNECTED) stage = "dhcp";
    }
    if (!connected && have_bssid) {
        // The cached AP may be stale. Preserve other networks and auth modes.
        portENTER_CRITICAL(&s_bssid_lock);
        for (int i = 0; i < s_bssid_cache_count; i++) {
            if (memcmp(s_bssid_cache[i].bssid, ap.bssid, sizeof(ap.bssid)) == 0) {
                s_bssid_cache[i] = s_bssid_cache[--s_bssid_cache_count];
                break;
            }
        }
        portEXIT_CRITICAL(&s_bssid_lock);
    }

done:
    s_connecting = false;          // initial-attempt window is over
    if (!connected) {
        ESP_LOGW(TAG, "wifi_join outcome=%s stage=%s elapsed_ms=%lu",
                 join_failure_name(result), stage,
                 (unsigned long)pdTICKS_TO_MS(xTaskGetTickCount() - started));
        wifi_mgr_disconnect();
    }
    portENTER_CRITICAL(&s_join_lock);
    s_join_ssid[0] = '\0';
    portEXIT_CRITICAL(&s_join_lock);
    atomic_store_explicit(&s_connect_pending, false,
                          memory_order_release);
    xSemaphoreGive(s_scan_mutex);
    if (connected && owe) *owe = require_owe;
    if (!connected && failure) *failure = result;
    return connected;
}

bool wifi_mgr_connect(const char *ssid, const char *password, int timeout_ms) {
    return wifi_mgr_connect_with_auth(ssid, password, timeout_ms, false, NULL, NULL);
}

bool wifi_mgr_seed_channel_hint(const char *ssid, uint8_t channel) {
    if (!ssid || !channel_hint_valid(channel)) return false;
    size_t ssid_len = strnlen(ssid, sizeof(s_channel_hint.ssid));
    if (ssid_len == 0 || ssid_len >= sizeof(s_channel_hint.ssid)) return false;

    memset(&s_channel_hint, 0, sizeof(s_channel_hint));
    memcpy(s_channel_hint.ssid, ssid, ssid_len);
    s_channel_hint.channel = channel;
    return true;
}

bool wifi_mgr_get_connected_channel(uint8_t *channel) {
    if (!s_inited || !channel || !wifi_mgr_is_connected()) return false;

    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK || ap.primary == 0) {
        return false;
    }
    *channel = ap.primary;
    return true;
}

void wifi_mgr_disconnect(void) {
    if (!s_inited) return;
    s_keep_connected = false;      // suppress auto-reconnect
    portENTER_CRITICAL(&s_join_lock);
    s_target_ap.ssid[0] = '\0';
    portEXIT_CRITICAL(&s_join_lock);
    if (s_reconnect_timer) xTimerStop(s_reconnect_timer, 0);
#if CONFIG_VOICE_LOCAL_VOICE
    local_voice_wifi_offline();
#endif
    esp_wifi_disconnect();
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
}

bool wifi_mgr_joining(char *ssid, size_t cap) {
    portENTER_CRITICAL(&s_join_lock);
    bool joining = s_join_ssid[0] != '\0';
    if (joining && ssid && cap) strlcpy(ssid, s_join_ssid, cap);
    portEXIT_CRITICAL(&s_join_lock);
    return joining;
}

bool wifi_mgr_is_connected(void) {
    if (!s_inited) return false;
    return (xEventGroupGetBits(s_events) & BIT_GOT_IP) != 0;
}

esp_netif_t *wifi_mgr_get_netif(void) {
    return s_sta_netif;
}

int wifi_mgr_scan(wifi_scan_entry_t *out, int max_entries, uint8_t channel,
                  const char *target_ssid) {
    if (!s_inited || !out || max_entries <= 0) return 0;

    // The driver refuses to scan while a join is winding down
    // (wifi_mgr_disconnect() during a reconnect attempt); give it a moment.
    for (int i = 0; i < 20 && !atomic_load(&s_sta_idle)
                    && !wifi_mgr_is_connected(); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (xSemaphoreTake(s_scan_mutex, 0) != pdTRUE) {
        ESP_LOGI(TAG, "scan already in progress, skipping");
        return -1;
    }
    if (atomic_load_explicit(&s_connect_pending, memory_order_acquire)) {
        ESP_LOGI(TAG, "wifi connect pending, skipping scan");
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }

    // A probe that names the network is answered by one that hides it too.
    wifi_scan_config_t sc = {
        .ssid = (uint8_t *)target_ssid,
        .channel = channel,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 0, .max = 0 },
    };
    const char *which = target_ssid ? ", one network" : "";
    if (channel) {
        ESP_LOGI(TAG, "starting wifi scan (ch=%u%s)...", channel, which);
    } else {
        wifi_country_t cc;
        esp_wifi_get_country(&cc);
        ESP_LOGI(TAG, "starting wifi scan (country=%s ch=%d-%d%s)...",
                 cc.cc, cc.schan, cc.schan + cc.nchan - 1, which);
    }
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (atomic_load_explicit(&s_connect_pending, memory_order_acquire)) {
        ESP_LOGI(TAG, "scan cancelled for pending wifi connect");
        esp_wifi_clear_ap_list();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan_start failed: %s", esp_err_to_name(err));
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }

    uint16_t total = 0;
    esp_wifi_scan_get_ap_num(&total);
    ESP_LOGI(TAG, "scan complete, %d APs found", total);
    if (total == 0) {
        xSemaphoreGive(s_scan_mutex);
        return 0;
    }
    uint16_t want = total > SCAN_MAX_RECORDS ? SCAN_MAX_RECORDS : total;

    wifi_ap_record_t *recs = calloc(want, sizeof(*recs));
    if (!recs) {
        esp_wifi_clear_ap_list();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    esp_wifi_scan_get_ap_records(&want, recs);

    // Collapse the per-BSSID records to one entry per SSID: a dual-band or
    // mesh network shows up once per radio. recs is sorted by RSSI desc
    // (esp_wifi_scan_get_ap_records), so the first BSSID seen for an SSID is
    // its strongest and the deduped list stays RSSI-ordered. Mark secure if
    // any BSSID is secured, and drop hidden (blank) SSIDs.
    //
    // Also populate the BSSID cache with the strongest AP per auth mode so
    // wifi_mgr_connect can target it directly without re-scanning.
    int n = 0;
    for (int i = 0; i < want; i++) {
        recs[i].ssid[sizeof(recs[i].ssid) - 1] = '\0';
        const char *ssid = (const char *)recs[i].ssid;
        if (ssid[0] == '\0') continue;

        if (compatible_auth(recs[i].authmode, true) || compatible_auth(recs[i].authmode, false)) {
            int stronger = 0;
            while (stronger < i && (recs[stronger].authmode != recs[i].authmode ||
                strcmp((const char *)recs[stronger].ssid, ssid) != 0)) stronger++;
            if (stronger == i) cache_ap(&recs[i]);
        }

        int found = -1;
        for (int j = 0; j < n; j++) {
            if (strcmp(out[j].ssid, ssid) == 0) { found = j; break; }
        }
        if (found >= 0) {
            if (recs[i].rssi > out[found].rssi) out[found].rssi = recs[i].rssi;
            if (!compatible_auth((wifi_auth_mode_t)out[found].auth_mode, true) &&
                (compatible_auth(recs[i].authmode, true) ||
                 (out[found].auth_mode == WIFI_AUTH_OPEN && recs[i].authmode == WIFI_AUTH_OWE))) {
                out[found].auth_mode = (uint8_t)recs[i].authmode;
            }
            continue;
        }
        if (n >= max_entries) continue;
        strncpy(out[n].ssid, ssid, sizeof(out[n].ssid) - 1);
        out[n].ssid[sizeof(out[n].ssid) - 1] = '\0';
        out[n].rssi = recs[i].rssi;
        out[n].auth_mode = (uint8_t)recs[i].authmode;
        n++;
    }
    free(recs);
    xSemaphoreGive(s_scan_mutex);

    ESP_LOGI(TAG, "scan: %d records -> %d unique SSIDs", (int)want, n);
    return n;
}

int wifi_mgr_scan_and_cache(void) {
    wifi_scan_entry_t fresh[MAX_CACHED_SCANS];
    int n = wifi_mgr_scan(fresh, MAX_CACHED_SCANS, 0, NULL);
    if (n <= 0) return 0;

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    memcpy(s_cache, fresh, sizeof(*fresh) * n);
    s_cache_count = n;
    xSemaphoreGive(s_cache_mutex);
    ESP_LOGI(TAG, "cached %d networks", n);
    return n;
}

bool wifi_mgr_cached_scan_has(const char *ssid) {
    if (!ssid || !ssid[0] || !s_cache_mutex) return false;
    bool found = false;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < s_cache_count && !found; i++) {
        found = strcmp(s_cache[i].ssid, ssid) == 0;
    }
    xSemaphoreGive(s_cache_mutex);
    return found;
}

int wifi_mgr_get_cached_scan(wifi_scan_entry_t *out, int max_entries) {
    if (!out || max_entries <= 0) return 0;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    int n = s_cache_count > max_entries ? max_entries : s_cache_count;
    memcpy(out, s_cache, sizeof(*out) * n);
    xSemaphoreGive(s_cache_mutex);
    return n;
}

// Scan and merge into the cache. Existing entries with the same SSID are
// updated to the better RSSI (less negative); new SSIDs are appended.
// We don't drop cached entries that aren't in the fresh scan — under BLE
// coexistence the receiver can miss APs that were detected during the
// clean boot scan, and we don't want to forget them.
// Returns the new total cache count, or 0 when no fresh scan completed.
int wifi_mgr_scan_and_merge_cache(void) {
    wifi_scan_entry_t fresh[MAX_CACHED_SCANS];
    int n = wifi_mgr_scan(fresh, MAX_CACHED_SCANS, 0, NULL);
    if (n <= 0) return 0;

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < n; i++) {
        bool merged = false;
        for (int j = 0; j < s_cache_count; j++) {
            if (strcmp(fresh[i].ssid, s_cache[j].ssid) == 0) {
                if (fresh[i].rssi > s_cache[j].rssi) {
                    s_cache[j].rssi = fresh[i].rssi;
                    s_cache[j].auth_mode = fresh[i].auth_mode;
                }
                merged = true;
                break;
            }
        }
        if (!merged && s_cache_count < MAX_CACHED_SCANS) {
            s_cache[s_cache_count++] = fresh[i];
        }
    }
    int total = s_cache_count;
    xSemaphoreGive(s_cache_mutex);
    ESP_LOGI(TAG, "merged scan: %d fresh, %d cached total", n, total);
    return total;
}
