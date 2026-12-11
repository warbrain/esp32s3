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

"""join_saved_networks()'s rejoin shortcut on the host: the production join
and wifi_mgr_has_cached_ap() against a fake radio."""

import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

from test_link_ota import function_source

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define portENTER_CRITICAL(l) ((void)(l))
#define portEXIT_CRITICAL(l) ((void)(l))
#define pdMS_TO_TICKS(x) (x)
#define LED_STATE_WIFI_CONNECTING 0
#define WIFI_KNOWN_MAX 4
#define WIFI_KNOWN_SSID_MAX 32
#define MAX_CACHED_SCANS 25
#define CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA 1
#define ESP_OK 0
typedef enum {
    WIFI_AUTH_OPEN, WIFI_AUTH_OWE, WIFI_AUTH_WPA2_PSK, WIFI_AUTH_WPA_WPA2_PSK,
    WIFI_AUTH_WPA3_PSK, WIFI_AUTH_WPA2_WPA3_PSK, WIFI_AUTH_ENTERPRISE,
} wifi_auth_mode_t;
@@JOIN_RESULTS@@
typedef struct { char ssid[33]; char password[65]; bool hidden; bool owe; } wifi_known_net_t;
typedef struct { int count; wifi_known_net_t nets[WIFI_KNOWN_MAX]; } wifi_known_list_t;
typedef struct { char ssid[33]; int8_t rssi; uint8_t auth_mode; } wifi_scan_entry_t;
typedef struct {
    char ssid[33]; uint8_t bssid[6]; int8_t rssi; uint8_t channel; wifi_auth_mode_t auth_mode;
} bssid_cache_entry_t;
typedef struct { uint8_t ssid[33]; wifi_auth_mode_t authmode; } wifi_ap_record_t;
typedef struct { uint8_t bssid[6]; uint8_t reason; int8_t rssi; } wifi_event_sta_disconnected_t;
static bssid_cache_entry_t s_bssid_cache[MAX_CACHED_SCANS];
static int s_bssid_cache_count, s_bssid_lock;
static int64_t s_now;
static bool s_ap_here, s_password_ok;
static bool s_hidden_moved, s_legacy_marked_hidden;
static bool s_trial_run, s_trial_dhcp, s_previous_up, s_committed, s_restore_attempted;
static bool s_save_fails, s_trial_owe, s_previous_owe, s_restore_requires_owe;
static bool s_gate_busy, s_gate_released;
static int s_scans, s_connects, s_pinned_connects, s_scans_before_connect = -1;
static int8_t s_ap_rssi, s_drop_rssi;
static int64_t esp_timer_get_time(void) { return s_now; }
static void vTaskDelay(int ms) { s_now += ms * 1000LL; }
static void ui_set_status(const char *s) { (void)s; }
static void led_status_set_state(int s) { (void)s; }
static uint8_t saved_wifi_channel(const char *s) { (void)s; return 6; }
static bool wifi_mgr_is_connected(void) { return s_trial_run && s_previous_up; }
static void wifi_mgr_disconnect(void) { s_previous_up = false; }
static int wifi_mgr_get_cached_scan(wifi_scan_entry_t *o, int m) { (void)o; (void)m; return 0; }
static void wifi_known_wipe(wifi_known_list_t *l) { memset(l, 0, sizeof(*l)); }
static bool wifi_known_remember_owe(const char *s, const char *p, bool h, bool owe) {
    (void)p;
    if (!strcmp(s, "guest")) {
        assert(s_trial_dhcp);
        assert(owe == s_trial_owe);
        if (s_save_fails) return false;
        s_committed = true;
    }
    if (h && s_hidden_moved) s_legacy_marked_hidden = true;
    return true;
}
static int wifi_known_load(wifi_known_list_t *l) {
    memset(l, 0, sizeof(*l));
    l->count = 1;
    strcpy(l->nets[0].ssid, "home");
    strcpy(l->nets[0].password, s_previous_owe ? "" : "pw");
    return 1;
}
static int wifi_mgr_scan(wifi_scan_entry_t *out, int max, uint8_t ch, const char *ssid) {
    (void)max;
    s_scans++;
    s_now += 2000 * 1000LL;
    if (!s_ap_here || (s_hidden_moved && (ch != 0 || !ssid))) return 0;
    memset(out, 0, sizeof(*out));
    strcpy(out->ssid, "home");
    out->rssi = s_ap_rssi;
    return 1;
}
static bool wifi_mgr_connect(const char *ssid, const char *pass, int timeout_ms) {
    if (s_trial_run) {
        if (!strcmp(ssid, "guest")) {
            s_previous_up = false;
            return s_trial_dhcp;
        }
        assert(!strcmp(ssid, "home") && !strcmp(pass, s_previous_owe ? "" : "pw"));
        s_restore_attempted = true;
        s_previous_up = true;
        return true;
    }
    if (s_scans_before_connect < 0) s_scans_before_connect = s_scans;
    s_connects++;
    bool pinned = s_bssid_cache_count > 0;
    s_pinned_connects += pinned;
    if (s_ap_here && s_password_ok) { s_now += 1000 * 1000LL; return true; }
    s_now += (int64_t)timeout_ms * 1000;
    if (pinned) s_bssid_cache_count = 0;   /* a miss drops the cache */
    return false;
}
static bool wifi_mgr_connect_with_auth(const char *ssid, const char *pass, int timeout_ms,
                                       bool require_owe, bool *owe, wifi_join_failure_t *failure) {
    if (s_trial_run && !strcmp(ssid, "home")) s_restore_requires_owe = require_owe;
    if (!wifi_mgr_connect(ssid, pass, timeout_ms)) {
        if (failure) *failure = WIFI_JOIN_NO_IP;
        return false;
    }
    if (owe) *owe = require_owe || s_trial_owe;
    return true;
}
static bool operation_gate_take(int timeout, const char *op) { (void)timeout; (void)op; return !s_gate_busy; }
static void operation_gate_give(void) { s_gate_released = true; }
static int esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) {
    strcpy((char *)ap->ssid, "home");
    ap->authmode = s_previous_owe ? WIFI_AUTH_OWE : WIFI_AUTH_WPA2_PSK;
    return ESP_OK;
}
static bool wifi_mgr_cached_scan_has(const char *ssid) { (void)ssid; return true; }
static void persist_connected_wifi_channel(const char *ssid) { (void)ssid; assert(s_committed); }
static void ui_set_wifi(const char *ssid) { (void)ssid; }
@@WIFI_MGR@@
@@APP@@
static int run(int cached_rssi, bool here, int8_t rssi, bool password_ok) {
    s_now = 0; s_scans = s_connects = s_pinned_connects = 0; s_scans_before_connect = -1;
    s_ap_here = here; s_ap_rssi = rssi; s_password_ok = password_ok;
    s_bssid_cache_count = 1;
    strcpy(s_bssid_cache[0].ssid, "home");
    memcpy(s_bssid_cache[0].bssid, "\x02\x11\x22\x33\x44\x55", 6);
    s_bssid_cache[0].rssi = (int8_t)cached_rssi;
    s_bssid_cache[0].auth_mode = WIFI_AUTH_WPA2_PSK;
    if (s_drop_rssi) {   /* the link dropped from that AP at this signal */
        wifi_event_sta_disconnected_t ev = { .reason = 200, .rssi = s_drop_rssi };
        memcpy(ev.bssid, s_bssid_cache[0].bssid, 6);
        cache_disconnect_rssi(&ev);
    }
    char joined[WIFI_KNOWN_SSID_MAX + 1];
    return join_saved_networks(20000, JOIN_ANY, false, joined);
}
int main(int argc, char **argv) {
    switch (argc > 1 ? atoi(argv[1]) : -1) {
    case 0:   /* near cached AP: joined straight away, no probe first */
        assert(run(-60, true, -60, true) == APP_WIFI_JOINED);
        assert(s_scans_before_connect == 0 && s_connects == 1 && s_pinned_connects == 1);
        break;
    case 1:   /* weak cached AP (a far mesh node): probe first */
        assert(run(-80, true, -55, true) == APP_WIFI_JOINED);
        assert(s_scans_before_connect == 1);
        break;
    case 2:   /* away from home: the shortcut's miss is still "not nearby" */
        assert(run(-60, false, 0, true) == APP_WIFI_NOT_NEARBY);
        assert(s_pinned_connects == 1 && s_scans >= 1);
        break;
    case 3:   /* in range but the join fails: a failure */
        assert(run(-60, true, -60, false) == APP_WIFI_FAILED);
        break;
    case 4:   /* joined near, dropped far from it: probe first */
        s_drop_rssi = -84;
        assert(run(-60, true, -55, true) == APP_WIFI_JOINED);
        assert(s_scans_before_connect == 1);
        break;
    case 5:   /* legacy hidden AP changed channel */
        s_hidden_moved = true;
        assert(run(-80, true, -60, true) == APP_WIFI_JOINED);
        assert(s_scans_before_connect == 3 && s_legacy_marked_hidden);
        break;
    case 6: { /* same SSID, stronger open radio and valid password-required radio */
        s_bssid_cache_count = 3;
        s_bssid_cache[0] = (bssid_cache_entry_t){"home", {1}, -40, 1, WIFI_AUTH_OPEN};
        s_bssid_cache[1] = (bssid_cache_entry_t){"home", {2}, -60, 6, WIFI_AUTH_WPA2_PSK};
        s_bssid_cache[2] = (bssid_cache_entry_t){"home", {3}, -65, 11, WIFI_AUTH_OWE};
        bssid_cache_entry_t selected;
        assert(find_cached_ap("home", true, false, -90, &selected) && selected.bssid[0] == 2);
        assert(find_cached_ap("home", false, true, -90, &selected) && selected.bssid[0] == 3);
        s_bssid_cache_count = 2;
        assert(!find_cached_ap("home", false, true, -90, &selected));
        assert(!wifi_mgr_has_cached_ap("home", true, -50));
        break;
    }
    case 7:   /* association did not produce DHCP: old record and AP kept */
        s_trial_run = s_previous_up = true;
        assert(app_wifi_try_and_remember("guest", "trial", false, 20000) == APP_WIFI_NO_IP);
        assert(!s_committed && s_restore_attempted && s_previous_up && s_gate_released);
        break;
    case 8:   /* DHCP confirmation allows the write */
        s_trial_run = s_previous_up = s_trial_dhcp = true;
        assert(app_wifi_try_and_remember("guest", "trial", false, 20000) == APP_WIFI_JOINED);
        assert(s_committed && !s_restore_attempted && s_gate_released);
        break;
    case 9:   /* busy gate inhibits a competing attempt and storage write */
        s_trial_run = s_previous_up = s_gate_busy = true;
        assert(app_wifi_try_and_remember("guest", "trial", false, 20000) == APP_WIFI_BUSY);
        assert(!s_committed && !s_restore_attempted && s_previous_up && !s_gate_released);
        break;
    case 10:  /* persistence failure reported separately and prior AP restored */
        s_trial_run = s_previous_up = s_trial_dhcp = s_trial_owe = s_save_fails = s_previous_owe = true;
        assert(app_wifi_try_and_remember("guest", "", false, 20000) == APP_WIFI_SAVE_FAILED);
        assert(!s_committed && s_restore_attempted && s_restore_requires_owe && s_previous_up && s_gate_released);
        break;
    default: return 2;
    }
    return 0;
}
'''


class WifiRejoinShortcut(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        app = (ROOT / "main/app.c").read_text()
        wifi = (ROOT / "main/wifi_mgr.c").read_text()
        app_header = (ROOT / "main/app.h").read_text()
        wifi_header = (ROOT / "main/wifi_mgr.h").read_text()
        join_results = "\n".join((
            function_source(app_header, "typedef enum {\n    APP_WIFI_JOINED") + " app_wifi_join_t;",
            function_source(wifi_header, "typedef enum {\n    WIFI_JOIN_FAILED") + " wifi_join_failure_t;",
        ))
        defines = "\n".join(re.findall(r"^#define WIFI_(?:JOIN_\w+|QUICK_MIN_RSSI|REJOIN_MS)\b.*$", app, re.M))
        join = app[app.index("static int64_t s_none_nearby_us;"):app.index("// A network the phone set up")]
        cache = "\n".join(function_source(wifi, signature) for signature in (
            "static void cache_disconnect_rssi(", "static bool compatible_auth(",
            "static bool find_cached_ap(", "bool wifi_mgr_has_cached_ap("))
        code = HARNESS.replace("@@JOIN_RESULTS@@", join_results).replace("@@WIFI_MGR@@", cache).replace(
            "@@APP@@", defines + "\n" + join + "\n" +
            function_source(app, "static app_wifi_join_t app_wifi_trial_failure(") + "\n" +
            function_source(app, "app_wifi_join_t app_wifi_try_and_remember("))
        source = out / "rejoin.c"
        source.write_text(code)
        cls.binary = out / ("rejoin.exe" if os.name == "nt" else "rejoin")
        command = [*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                   "-Wno-unused-function", str(source), "-o", str(cls.binary)]
        compiled = subprocess.run(command, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_near_cached_ap_joins_without_probe(self):
        self.run_case(0)

    def test_weak_cached_ap_probes_first(self):
        self.run_case(1)

    def test_miss_away_from_home_is_not_nearby(self):
        self.run_case(2)

    def test_failed_join_in_range_is_failure(self):
        self.run_case(3)

    def test_drop_far_from_cached_ap_probes_first(self):
        self.run_case(4)

    def test_legacy_hidden_ap_recovers_after_channel_change(self):
        self.run_case(5)

    def test_same_name_aps_respect_credential_type(self):
        self.run_case(6)

    def test_trial_without_dhcp_restores_previous_ap_and_skips_write(self):
        self.run_case(7)

    def test_trial_distinguishes_failed_persistence_and_restores_previous_ap(self):
        self.run_case(10)

    def test_trial_saves_after_dhcp(self):
        self.run_case(8)

    def test_busy_radio_keeps_current_connection(self):
        self.run_case(9)


if __name__ == "__main__":
    unittest.main()
