# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Test AP reconnect and local Voice routing through real IP event handlers.

wifi_mgr_connect() targets the strongest BSSID from the last scan. This builds
the real disconnect handling from main/wifi_mgr.c against fakes and checks that
a reconnect keeps that BSSID while the AP may come back, and stops pinning it
once the driver reports the AP isn't there, so another AP of the same network
can take over.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_link_ota import function_source


ROOT = Path(__file__).resolve().parents[1]
WIFI_MGR_C = ROOT / "main" / "wifi_mgr.c"
LOCAL_VOICE_C = ROOT / "components" / "voice" / "local_voice" / "local_voice.c"

PRELUDE = r"""
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef const char *esp_event_base_t;
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA 1
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
static int s_join_lock;
static struct { char ssid[33]; bool has_password; bool require_owe; } s_target_ap;
enum {
    WIFI_AUTH_OPEN, WIFI_AUTH_OWE, WIFI_AUTH_WPA2_PSK, WIFI_AUTH_WPA_WPA2_PSK,
    WIFI_AUTH_WPA3_PSK, WIFI_AUTH_WPA2_WPA3_PSK,
};
typedef int wifi_auth_mode_t;
typedef struct { uint8_t ssid[33], primary; int8_t rssi; wifi_auth_mode_t authmode; } wifi_ap_record_t;
static wifi_auth_mode_t s_ap_auth = WIFI_AUTH_WPA2_PSK;
static esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) {
    *ap = (wifi_ap_record_t){ .ssid = "home", .primary = 6, .rssi = -57, .authmode = s_ap_auth };
    return ESP_OK;
}
static const char WIFI_EVENT[] = "WIFI_EVENT";
static const char IP_EVENT[] = "IP_EVENT";
enum { WIFI_EVENT_STA_START = 2, WIFI_EVENT_STA_CONNECTED = 4, WIFI_EVENT_STA_DISCONNECTED = 5 };
enum { IP_EVENT_STA_GOT_IP = 0, IP_EVENT_STA_LOST_IP = 1 };
enum {
    WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT = 15,
    WIFI_REASON_BEACON_TIMEOUT = 200,
    WIFI_REASON_NO_AP_FOUND = 201,
    WIFI_REASON_AUTH_FAIL = 202,
    WIFI_REASON_HANDSHAKE_TIMEOUT = 204,
    WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY = 210,
    WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD = 211,
    WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD = 212,
};
typedef enum { WIFI_FAST_SCAN = 0, WIFI_ALL_CHANNEL_SCAN = 1 } wifi_scan_method_t;
typedef enum { WIFI_CONNECT_AP_BY_SIGNAL = 0, WIFI_CONNECT_AP_BY_SECURITY = 1 } wifi_sort_method_t;
typedef enum { WIFI_IF_STA = 0 } wifi_interface_t;
typedef struct {
    uint8_t ssid[32];
    uint8_t password[64];
    wifi_scan_method_t scan_method;
    bool bssid_set;
    uint8_t bssid[6];
    uint8_t channel;
    wifi_sort_method_t sort_method;
    struct { int8_t rssi; int authmode; } threshold;
} wifi_sta_config_t;
typedef union { wifi_sta_config_t sta; } wifi_config_t;
typedef struct { uint8_t reason; int8_t rssi; } wifi_event_sta_disconnected_t;
typedef struct { struct { uint32_t addr; } ip; } esp_ip_info_t;
typedef struct { esp_ip_info_t ip_info; bool ip_changed; } ip_event_got_ip_t;
#define IPSTR "%u"
#define IP2STR(ip) (unsigned)(ip)->addr
static void log_ignore(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
#define ESP_LOGI(tag, ...) log_ignore(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) log_ignore(tag, __VA_ARGS__)
static const char *TAG = "test";

static wifi_config_t s_cfg;
static int s_connects, s_reconnects, s_set_configs, s_disconnects;
static esp_err_t esp_wifi_get_config(wifi_interface_t i, wifi_config_t *c) {
    (void)i; *c = s_cfg; return ESP_OK;
}
static esp_err_t esp_wifi_set_config(wifi_interface_t i, wifi_config_t *c) {
    (void)i; s_cfg = *c; s_set_configs++; return ESP_OK;
}
static esp_err_t esp_wifi_connect(void) { s_connects++; return ESP_OK; }
static esp_err_t esp_wifi_disconnect(void) { s_disconnects++; return ESP_OK; }
static int64_t esp_timer_get_time(void) { return 1000000; }
enum { LINK_EVENT_WIFI_DOWN, LINK_EVENT_WIFI_UP };
static void link_events_record(int ev, const char *fmt, ...) { (void)ev; (void)fmt; }
typedef int EventGroupHandle_t;
typedef int EventBits_t;
static EventGroupHandle_t s_events;
#define BIT_CONNECTED 1
#define BIT_FAIL 2
#define BIT_GOT_IP 4
static void xEventGroupClearBits(EventGroupHandle_t e, int b) { (void)e; s_events &= ~b; }
static void xEventGroupSetBits(EventGroupHandle_t e, int b) { (void)e; s_events |= b; }
static int xEventGroupGetBits(EventGroupHandle_t e) { return e; }
static bool s_has_ip;
static int64_t s_ip_lost_us;
static atomic_bool s_sta_idle;
static atomic_bool s_connecting;
static atomic_int s_join_event_failure;
static bool s_keep_connected;
static int s_retry;
#define MAX_INITIAL_RETRY 3
#define RECONNECT_BACKOFF_MIN_MS 1000
static int s_reconnect_backoff_ms = 1000;
static void schedule_reconnect(void) { s_reconnects++; }
static void cache_ap(const wifi_ap_record_t *ap) { (void)ap; }
static void cache_disconnect_rssi(const wifi_event_sta_disconnected_t *ev) { (void)ev; }
"""

HARNESS = r"""
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static void disconnect(uint8_t reason) {
    wifi_event_sta_disconnected_t ev = { .reason = reason, .rssi = -60 };
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &ev);
}

int main(void) {
    static const uint8_t pinned[6] = {1, 2, 3, 4, 5, 6};
    memcpy(s_cfg.sta.ssid, "home", 4);
    memcpy(s_cfg.sta.bssid, pinned, 6);
    s_cfg.sta.bssid_set = true;
    s_cfg.sta.channel = 6;
    s_cfg.sta.scan_method = WIFI_FAST_SCAN;
    s_keep_connected = true;   // associated once: reconnects run forever

    // The AP drops out: the first reconnect still targets it.
    disconnect(WIFI_REASON_BEACON_TIMEOUT);
    CHECK(s_reconnects == 1);
    CHECK(s_cfg.sta.bssid_set);
    CHECK(memcmp(s_cfg.sta.bssid, pinned, 6) == 0);

    // That reconnect finds no AP with that BSSID: stop pinning it.
    disconnect(WIFI_REASON_NO_AP_FOUND);
    CHECK(s_reconnects == 2);
    CHECK(!s_cfg.sta.bssid_set);
    CHECK(s_cfg.sta.channel == 0);
    CHECK(s_cfg.sta.scan_method == WIFI_ALL_CHANNEL_SCAN);
    CHECK(s_cfg.sta.sort_method == WIFI_CONNECT_AP_BY_SIGNAL);
    CHECK(memcmp(s_cfg.sta.ssid, "home", 4) == 0);

    // Nothing pinned any more: further misses don't rewrite the config.
    int writes = s_set_configs;
    disconnect(WIFI_REASON_NO_AP_FOUND);
    CHECK(s_reconnects == 3);
    CHECK(s_set_configs == writes);

    // A miss for a pinned AP is provisional. Subsequent evidence comes
    // from the unrestricted scan, with more specific failures retained.
    s_keep_connected = false;
    s_connecting = true;
    s_cfg.sta.bssid_set = true;
    disconnect(WIFI_REASON_NO_AP_FOUND);
    CHECK(!s_cfg.sta.bssid_set && !(s_events & BIT_FAIL));
    CHECK(classify_join_failure(s_events) == WIFI_JOIN_TIMEOUT);
    disconnect(WIFI_REASON_NO_AP_FOUND);
    CHECK(classify_join_failure(s_events) == WIFI_JOIN_NOT_FOUND);
    disconnect(WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY);
    CHECK(classify_join_failure(s_events) == WIFI_JOIN_SECURITY);
    disconnect(WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT);
    CHECK(classify_join_failure(s_events) == WIFI_JOIN_AUTH);
    disconnect(WIFI_REASON_NO_AP_FOUND);
    CHECK((s_events & BIT_FAIL) && classify_join_failure(s_events) == WIFI_JOIN_AUTH);

    // Association supersedes earlier authentication evidence, but only a
    // join deadline with the AP still associated points to DHCP.
    xEventGroupClearBits(s_events, BIT_FAIL);
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, NULL);
    CHECK(classify_join_failure(s_events) == WIFI_JOIN_NO_IP);
    xEventGroupSetBits(s_events, BIT_FAIL);
    CHECK(classify_join_failure(s_events) == WIFI_JOIN_FAILED);
    printf("ok\n");
    return 0;
}
"""

LOCAL_VOICE_PRELUDE = r"""
static unsigned s_voice_wifi_channel;
static int s_voice_wifi_rssi;
static atomic_uint s_wifi_network_state, s_wifi_applied_state, s_capture_id;
static atomic_int s_capture_transport;
static atomic_bool s_ble_link_up, s_quic_link_up;
static bool s_talking, s_release_pending;
static struct { unsigned count; } s_wifi_repair_request;
static struct { unsigned id; } s_result_transfer;
static int s_tx_lock, s_audio_resets, s_quic_resets;
static bool s_quic_suspended;
static bool s_owner_blocked;
static bool voice_owner_blocked(void) { return s_owner_blocked; }
#define portMAX_DELAY 1000
static void xSemaphoreTake(int mutex, int wait) {
    (void)mutex; (void)wait; ++s_tx_lock;
}
static void xSemaphoreGive(int mutex) { (void)mutex; --s_tx_lock; }
static void voice_quic_reset(void) { ++s_quic_resets; }
static void voice_quic_set_suspended(bool suspended) { s_quic_suspended = suspended; }
static void reset_voice_audio(void) { ++s_audio_resets; }
"""

LOCAL_VOICE_HARNESS = r"""
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static void got_ip(bool changed) {
    ip_event_got_ip_t ev = { .ip_changed = changed };
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &ev);
}

int main(void) {
    apply_wifi_network_state();
    CHECK(!wifi_network_current() && s_quic_resets == 0);
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_START, NULL);
    apply_wifi_network_state();
    CHECK(!wifi_network_current() && s_quic_resets == 0);

    strcpy(s_target_ap.ssid, "home");
    s_target_ap.require_owe = true;
    s_ap_auth = WIFI_AUTH_OPEN;
    s_connecting = true;
    got_ip(false);
    apply_wifi_network_state();
    CHECK((s_events & BIT_FAIL) && !(s_events & BIT_GOT_IP));
    CHECK(s_disconnects == 1 && !wifi_network_current() && s_quic_resets == 0);
    s_connecting = false;
    xEventGroupClearBits(s_events, BIT_FAIL);
    s_ap_auth = WIFI_AUTH_OWE;

    got_ip(false);
    CHECK(!wifi_network_current());
    apply_wifi_network_state();
    CHECK(wifi_network_current() && s_quic_suspended && s_quic_resets == 1);
    CHECK(!wifi_voice_link_up());
    s_quic_link_up = true;
    CHECK(current_transport() == CAPTURE_TRANSPORT_QUIC);

    // An owner reset immediately blocks voice even while the links are up.
    s_owner_blocked = true;
    CHECK(!wifi_voice_link_up() && !voice_link_up() && current_transport() == CAPTURE_TRANSPORT_NONE);
    s_ble_link_up = true;
    CHECK(!voice_link_up() && current_transport() == CAPTURE_TRANSPORT_NONE);
    s_ble_link_up = false;
    s_owner_blocked = false;

    // An unchanged DHCP renewal keeps the current QUIC connection.
    got_ip(false);
    apply_wifi_network_state();
    CHECK(wifi_voice_link_up() && s_quic_resets == 1);

    // DHCP address replacement gates a previously live transport before the
    // network worker resets it.
    got_ip(true);
    CHECK(!wifi_voice_link_up() && current_transport() == CAPTURE_TRANSPORT_NONE);
    CHECK(s_quic_link_up && s_quic_resets == 1);
    apply_wifi_network_state();
    CHECK(wifi_network_current() && !s_quic_link_up && s_tx_lock == 0);
    CHECK(!wifi_voice_link_up() && s_audio_resets == 1 && s_quic_resets == 2);

    // A full STA down/up can arrive between successive network worker ticks.
    s_quic_link_up = true;
    wifi_event_sta_disconnected_t ev = { .reason = WIFI_REASON_BEACON_TIMEOUT, .rssi = -72 };
    event_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &ev);
    CHECK(!wifi_network_current() && s_quic_link_up);
    got_ip(false);
    CHECK(!wifi_network_current() && s_quic_link_up);
    apply_wifi_network_state();
    apply_wifi_network_state();
    CHECK(wifi_network_current() && s_quic_resets == 3);
    CHECK(!wifi_voice_link_up() && s_audio_resets == 2);

    // Losing the station IP invalidates QUIC and preserves the BLE turn.
    s_quic_link_up = true;
    s_ble_link_up = true;
    s_result_transfer.id = 9;
    s_wifi_repair_request.count = 1;
    event_handler(NULL, IP_EVENT, IP_EVENT_STA_LOST_IP, NULL);
    CHECK(current_transport() == CAPTURE_TRANSPORT_BLE && voice_link_up());
    apply_wifi_network_state();
    CHECK(!wifi_network_current() && s_quic_resets == 4);
    CHECK(!s_quic_link_up && !s_wifi_repair_request.count);
    CHECK(current_transport() == CAPTURE_TRANSPORT_BLE && s_audio_resets == 2);
    CHECK(s_result_transfer.id == 9 && s_tx_lock == 0);
    puts("ok");
    return 0;
}
"""


def _extract(source: str) -> str:
    start = source.index("#if CONFIG_VOICE_ENABLED\n// A saved channel only")
    sig = source.index("static void event_handler(void *arg, esp_event_base_t base,", start)
    brace = source.index("{", sig)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start : i + 1]
    raise AssertionError("could not find the end of event_handler")


class WifiReconnectUnpinTest(unittest.TestCase):
    def _run(self, muse: int, local_voice: bool = False) -> None:
        requested_cc = os.environ.get("CC")
        compiler = shlex.split(requested_cc) if requested_cc else [shutil.which("cc") or "clang"]
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("C compiler unavailable")

        wifi_mgr = WIFI_MGR_C.read_text(encoding="utf-8")
        header = WIFI_MGR_C.with_suffix(".h").read_text(encoding="utf-8")
        failure_type = function_source(header, "typedef enum {\n    WIFI_JOIN_FAILED") + " wifi_join_failure_t;"
        code = (f"#define CONFIG_VOICE_ENABLED {muse}\n"
                f"#define CONFIG_VOICE_LOCAL_VOICE {int(local_voice)}\n" + PRELUDE)
        if local_voice:
            voice = LOCAL_VOICE_C.read_text(encoding="utf-8")
            ready_flags = next(line for line in voice.splitlines() if "WIFI_IP_READY =" in line)
            transports = function_source(voice, "enum capture_transport {") + ";"
            functions = (
                "static bool wifi_network_current(void)",
                "static bool wifi_voice_link_up(void)",
                "static bool voice_link_up(void)",
                "static enum capture_transport current_transport(void)",
                "static bool is_wifi_transport(",
                "static const char *capture_transport_name(",
                "static void publish_wifi_network_state(",
                "void local_voice_wifi_online(",
                "void local_voice_wifi_offline(",
                "static void drop_wifi_voice_peer(",
                "static void apply_wifi_network_state(void)",
            )
            code += "\n".join((
                LOCAL_VOICE_PRELUDE, ready_flags, transports,
                *(function_source(voice, signature) for signature in functions),
                function_source(wifi_mgr, "static void record_voice_wifi_down("),
            ))
        code += "\n" + "\n".join((
            failure_type,
            function_source(wifi_mgr, "static bool compatible_auth("),
            function_source(wifi_mgr, "static bool read_verified_ap("),
            _extract(wifi_mgr),
            LOCAL_VOICE_HARNESS if local_voice else HARNESS,
        ))

        sanitizers = [] if os.name == "nt" else ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "wifi_reconnect.c"
            binary = Path(tmp) / ("wifi_reconnect.exe" if os.name == "nt" else "wifi_reconnect")
            src.write_text(code, encoding="utf-8")
            built = subprocess.run(
                [*compiler, "-std=c11", "-O1",
                 "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                 "-Wno-unused-parameter", *sanitizers,
                 str(src), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("ok", ran.stdout)

    def test_link_build_stops_pinning_a_vanished_ap(self) -> None:
        self._run(0)

    def test_muse_build_stops_pinning_a_vanished_ap(self) -> None:
        self._run(1)

    def test_local_voice_rebinds_only_for_ip_transitions_and_preserves_ble(self) -> None:
        self._run(1, local_voice=True)


if __name__ == "__main__":
    unittest.main()
