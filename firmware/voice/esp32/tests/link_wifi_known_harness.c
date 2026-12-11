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

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "wifi_known.h"

#define MAX_ENTRIES 24
#define KEY_BYTES 16
#define VALUE_BYTES 5632

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

typedef struct {
    bool used;
    char key[KEY_BYTES];
    char value[VALUE_BYTES];
} fake_entry_t;

static fake_entry_t s_entries[MAX_ENTRIES];
static bool s_pending_set;
static bool s_pending_erase;
static char s_pending_key[KEY_BYTES];
static char s_pending_value[VALUE_BYTES];
static const char *s_fail_set_key;
static bool s_fail_commit;
static bool s_fail_profile_read;
static bool s_missing_profile_chunk;
static bool s_ignore_profile_erase;
static int s_writes;
static int s_locked;

// ---- Fakes ------------------------------------------------------------------

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    static int mutex;
    return &mutex;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait_ticks) {
    (void)semaphore;
    (void)wait_ticks;
    CHECK(s_locked == 0, "wifi_known took its lock twice");
    s_locked++;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {
    (void)semaphore;
    CHECK(s_locked == 1, "wifi_known gave a lock it didn't hold");
    s_locked--;
    return pdTRUE;
}

static fake_entry_t *find_entry(const char *key) {
    for (size_t i = 0; i < MAX_ENTRIES; i++) {
        if (s_entries[i].used && strcmp(s_entries[i].key, key) == 0) {
            return &s_entries[i];
        }
    }
    return NULL;
}

static void fake_put(const char *key, const char *value) {
    CHECK(strlen(key) < KEY_BYTES, "NVS key too long: %s", key);
    CHECK(strlen(value) < VALUE_BYTES, "NVS value too long for %s", key);
    fake_entry_t *entry = find_entry(key);
    for (size_t i = 0; !entry && i < MAX_ENTRIES; i++) {
        if (!s_entries[i].used) {
            entry = &s_entries[i];
            entry->used = true;
            snprintf(entry->key, sizeof(entry->key), "%s", key);
        }
    }
    CHECK(entry != NULL, "fake NVS is full");
    snprintf(entry->value, sizeof(entry->value), "%s", value);
}

static const char *fake_get(const char *key) {
    fake_entry_t *entry = find_entry(key);
    return entry ? entry->value : NULL;
}

static void fake_reset(void) {
    memset(s_entries, 0, sizeof(s_entries));
    s_pending_set = s_pending_erase = false;
    s_fail_set_key = NULL;
    s_fail_commit = false;
    s_fail_profile_read = false;
    s_missing_profile_chunk = false;
    s_ignore_profile_erase = false;
    s_writes = 0;
}

esp_err_t nvs_flash_init(void) {
    return ESP_OK;
}

esp_err_t nvs_flash_init_partition(const char *part_name) {
    (void)part_name;
    return ESP_OK;
}

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode,
                   nvs_handle_t *out_handle) {
    (void)namespace_name;
    (void)open_mode;
    *out_handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle) {
    (void)handle;
    s_pending_set = s_pending_erase = false;
}

static esp_err_t read_record(const char *key, char *out_value, size_t *length) {
    if (s_fail_profile_read && !strcmp(key, CONFIG_WIFI_PROFILES_KEY)) return ESP_FAIL;
    const char *value = fake_get(key);
    if (!value) return ESP_ERR_NVS_NOT_FOUND;
    size_t required = strlen(value) + 1;
    if (!out_value) {
        *length = required;
        return ESP_OK;
    }
    if (*length < required) {
        *length = required;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    memcpy(out_value, value, required);
    *length = required;
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value,
                      size_t *length) {
    (void)handle;
    if (!strcmp(key, CONFIG_WIFI_PROFILES_KEY)) return ESP_ERR_NVS_NOT_FOUND;
    return read_record(key, out_value, length);
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value) {
    (void)handle;
    if (s_fail_set_key && !strcmp(s_fail_set_key, key)) return ESP_FAIL;
    s_pending_set = true;
    snprintf(s_pending_key, sizeof(s_pending_key), "%s", key);
    snprintf(s_pending_value, sizeof(s_pending_value), "%s", value);
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value,
                       size_t *length) {
    (void)handle;
    if (s_missing_profile_chunk && out_value) return ESP_ERR_NVS_NOT_FOUND;
    return read_record(key, out_value, length);
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value,
                       size_t length) {
    CHECK(strlen(value) + 1 == length, "profile blob contains one complete JSON string");
    return nvs_set_str(handle, key, value);
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key) {
    (void)handle;
    if (!find_entry(key)) return ESP_ERR_NVS_NOT_FOUND;
    if (s_ignore_profile_erase && !strcmp(key, CONFIG_WIFI_PROFILES_KEY)) return ESP_OK;
    s_pending_erase = true;
    snprintf(s_pending_key, sizeof(s_pending_key), "%s", key);
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) {
    (void)handle;
    if (s_fail_commit) return ESP_FAIL;
    if (s_pending_set) {
        fake_put(s_pending_key, s_pending_value);
        s_writes++;
    } else if (s_pending_erase) {
        fake_entry_t *entry = find_entry(s_pending_key);
        if (entry) memset(entry, 0, sizeof(*entry));
        s_writes++;
    }
    s_pending_set = s_pending_erase = false;
    return ESP_OK;
}

const char *esp_err_to_name(esp_err_t err) {
    switch (err) {
        case ESP_OK: return "ESP_OK";
        case ESP_FAIL: return "ESP_FAIL";
        case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
        default: return "ESP_ERR_UNKNOWN";
    }
}

// ---- Helpers ----------------------------------------------------------------

static wifi_known_list_t s_list;

static int load(void) {
    int n = wifi_known_load(&s_list);
    CHECK(n == s_list.count, "load returned %d for %d networks", n, s_list.count);
    CHECK(s_locked == 0, "lock held after load");
    return n;
}

static void expect_order(const char *const *ssids, int count) {
    CHECK(load() == count, "expected %d networks, have %d", count, s_list.count);
    for (int i = 0; i < count; i++) {
        CHECK(strcmp(s_list.nets[i].ssid, ssids[i]) == 0,
              "network %d is %s, expected %s", i, s_list.nets[i].ssid, ssids[i]);
    }
}

static void remember(const char *ssid, const char *password, int hidden) {
    CHECK(wifi_known_remember(ssid, password, hidden), "remember %s failed", ssid);
    CHECK(s_locked == 0, "lock held after remember");
}

// ---- Tests ------------------------------------------------------------------

static void test_empty_and_round_trip(void) {
    fake_reset();
    CHECK(load() == 0, "nothing saved should load as no networks");

    remember("Home", "home-pass", 0);
    const char *one[] = {"Home"};
    expect_order(one, 1);
    CHECK(strcmp(s_list.nets[0].password, "home-pass") == 0, "password lost");
    CHECK(!s_list.nets[0].hidden, "not hidden");
    char ssid[WIFI_KNOWN_SSID_MAX + 1];
    CHECK(wifi_known_primary_ssid(ssid) && !strcmp(ssid, "Home"), "boot reads the atomic profile");
    CHECK(fake_get(CONFIG_WIFI_PROFILES_KEY) && !fake_get("ssid") && !fake_get("password"),
          "fresh saves publish one profile record");

    remember("Office", "office \"pass\" \\ 1", 0);
    remember("Cafe", "", 0);
    const char *three[] = {"Cafe", "Office", "Home"};
    expect_order(three, 3);
    CHECK(strcmp(s_list.nets[0].password, "") == 0, "open network");
    CHECK(strcmp(s_list.nets[1].password, "office \"pass\" \\ 1") == 0,
          "password with quotes and backslash didn't survive: %s",
          s_list.nets[1].password);
    CHECK(strcmp(s_list.nets[2].password, "home-pass") == 0, "oldest password");

    // Saving what's already saved writes nothing.
    int writes = s_writes;
    remember("Cafe", "", -1);
    CHECK(s_writes == writes, "unchanged list rewrote %d keys", s_writes - writes);
}

static void test_legacy_single_network(void) {
    fake_reset();
    fake_put("ssid", "Old");
    fake_put("password", "old-pass");
    const char *one[] = {"Old"};
    expect_order(one, 1);
    CHECK(strcmp(s_list.nets[0].password, "old-pass") == 0, "legacy password");

    fake_reset();
    fake_put("ssid", "Open");   // no password key at all
    expect_order((const char *[]){"Open"}, 1);
    CHECK(s_list.nets[0].password[0] == '\0', "missing password reads as open");
}

static void test_remember_reorders_and_caps(void) {
    fake_reset();
    remember("A", "pa", 0);
    remember("B", "pb", 0);
    remember("C", "pc", 0);
    remember("A", "pa2", -1);
    const char *order[] = {"A", "C", "B"};
    expect_order(order, 3);
    CHECK(strcmp(s_list.nets[0].password, "pa2") == 0, "new password kept");

    char name[8];
    for (int i = 0; i < 10; i++) {
        snprintf(name, sizeof(name), "N%d", i);
        remember(name, "secret", 0);
    }
    CHECK(load() == WIFI_KNOWN_MAX, "capped at %d, have %d", WIFI_KNOWN_MAX,
          s_list.count);
    for (int i = 0; i < WIFI_KNOWN_MAX; i++) {
        snprintf(name, sizeof(name), "N%d", 9 - i);
        CHECK(strcmp(s_list.nets[i].ssid, name) == 0, "slot %d is %s, not %s",
              i, s_list.nets[i].ssid, name);
    }

    // Eight of the longest names and passwords still fit.
    fake_reset();
    char ssid[WIFI_KNOWN_SSID_MAX + 1], pass[WIFI_KNOWN_PASS_MAX + 1];
    for (int i = 0; i < WIFI_KNOWN_MAX; i++) {
        memset(ssid, 'a' + i, WIFI_KNOWN_SSID_MAX);
        ssid[WIFI_KNOWN_SSID_MAX] = '\0';
        memset(pass, '"', WIFI_KNOWN_PASS_MAX);
        pass[WIFI_KNOWN_PASS_MAX] = '\0';
        remember(ssid, pass, i % 2);
    }
    CHECK(load() == WIFI_KNOWN_MAX, "long entries dropped: %d", s_list.count);
    CHECK(strcmp(s_list.nets[WIFI_KNOWN_MAX - 1].password, pass) == 0,
          "long password");

    CHECK(!wifi_known_remember("", "x", 0), "empty name refused");
    CHECK(!wifi_known_remember("123456789012345678901234567890123", "x", 0),
          "33-byte name refused");
}

static void test_forget(void) {
    fake_reset();
    remember("A", "pa", 0);
    remember("B", "pb", 1);
    remember("C", "pc", 0);
    CHECK(wifi_known_set_channel("C", 11), "save C channel");

    // Not the first: the first and its channel stay.
    CHECK(wifi_known_forget("A"), "forget A");
    expect_order((const char *[]){"C", "B"}, 2);
    CHECK(wifi_known_channel("C") == 11, "channel kept");

    // The first: the next takes its place, with its password and flag.
    CHECK(wifi_known_forget("C"), "forget C");
    expect_order((const char *[]){"B"}, 1);
    CHECK(!strcmp(s_list.nets[0].password, "pb"), "B's password promoted");
    CHECK(s_list.nets[0].hidden, "B's hidden flag promoted");
    CHECK(wifi_known_channel("B") == 0, "C's channel is never applied to B");

    CHECK(wifi_known_forget("nope"), "forgetting an unknown network is fine");
    expect_order((const char *[]){"B"}, 1);

    CHECK(wifi_known_forget("B"), "forget the last");
    CHECK(load() == 0, "nothing left");
    CHECK(!fake_get("ssid") && !fake_get("password") && !fake_get("wifi_hidden"),
          "keys erased");

    remember("A", "pa", 0);
    remember("B", "pb", 1);
    fake_put("wifi_channel", "6");
    fake_put("wifi_proxy", "{malformed proxy");
    fake_put("device_state", "keep");
    CHECK(wifi_known_forget_all(), "forget all");
    CHECK(load() == 0, "forget all left networks");
    const char *keys[] = {"ssid", "password", "wifi_hidden", "wifi_others",
                          "wifi_channel", "wifi_proxy", CONFIG_WIFI_CHANNEL_HINT_KEY,
                          CONFIG_WIFI_PROFILES_KEY};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        CHECK(!fake_get(keys[i]), "%s left after forget all", keys[i]);
    }
    CHECK(fake_get("device_state"), "forget all erased unrelated state");
    CHECK(wifi_known_forget_all(), "forget all can be repeated");
}

static void test_hidden_flag(void) {
    fake_reset();
    remember("Hidden", "ph", 1);
    CHECK(load() == 1 && s_list.nets[0].hidden, "hidden flag saved");
    remember("Seen", "ps", 0);
    CHECK(load() == 2 && !s_list.nets[0].hidden && s_list.nets[1].hidden,
          "flag kept in the list");

    remember("Hidden", "ph", -1);
    CHECK(load() == 2 && s_list.nets[0].hidden, "-1 keeps the flag");
    remember("New", "pn", -1);
    CHECK(load() == 3 && !s_list.nets[0].hidden, "-1 on a new network is 0");
    remember("Hidden", "ph", 0);
    CHECK(load() == 3 && !s_list.nets[0].hidden, "0 clears the flag");
}

static void test_channel_follows_first_network(void) {
    fake_reset();
    fake_put("ssid", "A");
    fake_put("password", "pa");
    fake_put("wifi_channel", "6");
    CHECK(wifi_known_channel("A") == 6, "legacy hint belongs to the legacy SSID");
    remember("A", "pa", 0);
    CHECK(wifi_known_channel("A") == 6, "same first network keeps channel");
    remember("B", "pb", 0);
    CHECK(wifi_known_channel("B") == 0, "a new first network cannot inherit the channel");
    CHECK(wifi_known_set_channel("B", 11), "save B's channel");
    CHECK(wifi_known_channel("B") == 11 && wifi_known_channel("A") == 0,
          "the channel hint is stored with its SSID");
}

static void test_owe_requirement_follows_network(void) {
    fake_reset();
    CHECK(wifi_known_remember_owe("Encrypted", "", 0, true), "save OWE");
    CHECK(load() == 1 && s_list.nets[0].owe, "primary OWE policy");

    remember("Open", "", 0);
    CHECK(load() == 2 && !s_list.nets[0].owe && s_list.nets[1].owe,
          "moving OWE to the secondary list preserves its policy");
    network_proxy_config_t proxy;
    bool owe = false;
    CHECK(wifi_known_get_settings("Encrypted", &proxy, &owe) && owe,
          "lookup returns the secondary policy");
    CHECK(wifi_known_get_settings("Missing", &proxy, &owe) && !owe
          && proxy.type == NETWORK_PROXY_OFF, "unknown SSID returns defaults");
    CHECK(!wifi_known_get_proxy("Missing", &proxy), "legacy getter reports no match");

    remember("Encrypted", "", -1);
    CHECK(load() == 2 && s_list.nets[0].owe, "normal remember preserves OWE");
    CHECK(!wifi_known_remember("Encrypted", "password", -1),
          "a normal update cannot substitute a password for OWE");
    CHECK(load() == 2 && s_list.nets[0].owe && !s_list.nets[0].password[0],
          "failed update leaves the OWE profile intact");
    fake_reset();
    fake_put("ssid", "Legacy");
    fake_put("wifi_owe", "Different");
    CHECK(load() == 1 && !s_list.nets[0].owe, "legacy OWE still belongs to its SSID");
    fake_put("wifi_owe", "");
    CHECK(!wifi_known_get_settings("Legacy", &proxy, &owe),
          "an unreadable OWE policy rejects settings lookup");
    fake_put("wifi_owe_prev", "Encrypted");
    CHECK(config_clear_setup(), "clear setup with OWE metadata");
    CHECK(!fake_get("wifi_owe") && !fake_get("wifi_owe_prev"),
          "setup reset removes both OWE markers");
}

static void test_owe_survives_failed_migration(void) {
    fake_reset();
    fake_put("ssid", "Old");
    fake_put("wifi_owe_prev", "Old");
    s_fail_set_key = CONFIG_WIFI_PROFILES_KEY;
    CHECK(!wifi_known_remember_owe("New", "", 0, true), "inject primary update failure");
    s_fail_set_key = NULL;
    CHECK(!strcmp(fake_get("ssid"), "Old") && !fake_get(CONFIG_WIFI_PROFILES_KEY),
          "failed migration leaves legacy records unchanged");
    network_proxy_config_t proxy;
    bool owe = false;
    CHECK(wifi_known_get_settings("Old", &proxy, &owe) && owe,
          "the guard keeps the old primary encrypted");

    CHECK(wifi_known_remember_owe("New", "", 0, true), "retry save");
    CHECK(load() == 2 && s_list.nets[0].owe && s_list.nets[1].owe,
          "both profiles keep their OWE policy after retry");
    CHECK(wifi_known_forget_all() && !fake_get("wifi_owe_prev"), "forget all removes legacy OWE");
}

static void test_failed_snapshot_write_preserves_all_profiles(void) {
    fake_reset();
    fake_put("ssid", "Legacy");
    fake_put("password", "legacy-pass");
    remember("Old", "old-pass", 1);
    CHECK(wifi_known_set_channel("Old", 6), "save old channel");
    for (int failure = 0; failure < 2; ++failure) {
        s_fail_set_key = failure == 0 ? CONFIG_WIFI_PROFILES_KEY : NULL;
        s_fail_commit = failure == 1;
        CHECK(!wifi_known_remember("New", "new-pass", 0), "inject atomic write failure");
        s_fail_set_key = NULL;
        s_fail_commit = false;
        CHECK(load() == 2 && !strcmp(s_list.nets[0].ssid, "Old") &&
              !strcmp(s_list.nets[0].password, "old-pass") && s_list.nets[0].hidden &&
              !strcmp(s_list.nets[1].ssid, "Legacy"), "cold read recovers the complete previous snapshot");
        CHECK(wifi_known_channel("Old") == 6 && wifi_known_channel("New") == 0,
              "failed update preserves the channel owner");
    }
    s_fail_profile_read = true;
    CHECK(load() == 0, "storage error cannot activate the legacy profile");
    CHECK(!wifi_known_remember("New", "new-pass", 0), "storage error blocks replacing the snapshot");
    s_fail_profile_read = false;
    CHECK(load() == 2, "profiles return once storage reads recover");
    s_missing_profile_chunk = true;
    CHECK(load() == 0, "a missing data chunk after reading the index is not legacy storage");
    CHECK(!wifi_known_remember("New", "new-pass", 0), "damaged storage blocks edits");
    s_missing_profile_chunk = false;
    remember("New", "new-pass", 0);
    CHECK(load() == 3 && !strcmp(s_list.nets[0].password, "new-pass"), "retry commits the new full list");
    CHECK(wifi_known_forget("New") && wifi_known_forget("Old") && wifi_known_forget("Legacy"),
          "forget the last remembered profile");
    CHECK(fake_get("ssid") && load() == 0, "an empty snapshot stops legacy credentials from returning");
    fake_put(CONFIG_WIFI_PROFILES_KEY, "[{\"s\":\"New\"}]");
    network_proxy_config_t proxy;
    bool owe = false;
    CHECK(!wifi_known_get_settings("Legacy", &proxy, &owe) && load() == 0,
          "a malformed authoritative snapshot never falls back to legacy");
    CHECK(wifi_known_forget_all() && load() == 0, "a full reset recovers corrupt storage");
}

static void test_bad_list_is_ignored(void) {
    fake_reset();
    fake_put("ssid", "A");
    fake_put("password", "pa");
    fake_put("wifi_others", "{not json");
    expect_order((const char *[]){"A"}, 1);

    // A list that repeats the first network, or itself, loads once each.
    fake_put("wifi_others",
             "[{\"s\":\"A\",\"p\":\"x\"},{\"s\":\"B\",\"p\":\"pb\",\"h\":true},"
             "{\"s\":\"B\",\"p\":\"y\"},{\"p\":\"no name\"},{\"s\":\"\"}]");
    expect_order((const char *[]){"A", "B"}, 2);
    CHECK(strcmp(s_list.nets[0].password, "pa") == 0, "first network's password");
    CHECK(s_list.nets[1].hidden && strcmp(s_list.nets[1].password, "pb") == 0,
          "first copy of B wins");
}

static void test_clear_setup_forgets_networks(void) {
    fake_reset();
    remember("A", "pa", 0);
    remember("B", "pb", 1);
    fake_put("wifi_channel", "1");
    fake_put("device_state", "identity");
    CHECK(fake_get(CONFIG_WIFI_PROFILES_KEY), "set up");
    s_ignore_profile_erase = true;
    CHECK(!config_clear_setup() && load() == 2, "reset reports a surviving profile blob");
    s_ignore_profile_erase = false;
    CHECK(config_clear_setup(), "clear setup");
    CHECK(load() == 0, "networks left after clear setup");
    CHECK(!fake_get("wifi_others"), "wifi_others left");
    CHECK(!fake_get("wifi_hidden"), "wifi_hidden left");
    CHECK(!fake_get(CONFIG_WIFI_PROFILES_KEY), "profile snapshot left");
    CHECK(fake_get("device_state") != NULL, "device keys kept");
}

static void test_proxy_follows_its_network(void) {
    fake_reset();
    remember("Office", "wifi1", 0);
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_SOCKS5, .host = "proxy.example",
                                     .port = 1080, .username = "agent", .password = "secret"};
    CHECK(wifi_known_set_proxy("Office", &proxy), "set remembered network proxy");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_SOCKS5, "primary round trip");
    CHECK(!strcmp(s_list.nets[0].proxy.password, "secret"), "proxy password round trip");
    remember("Home", "wifi2", 0);
    CHECK(load() == 2 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF, "new network defaults to direct");
    CHECK(s_list.nets[1].proxy.port == 1080, "moving to others keeps proxy");
    CHECK(!strcmp(s_list.nets[1].proxy.username, "agent"), "secondary auth round trip");
    remember("Office", "new-wifi-password", -1);
    CHECK(load() == 2 && s_list.nets[0].proxy.port == 1080, "password edit preserves proxy");
    CHECK(wifi_known_forget("Home"), "forget another network");
    CHECK(load() == 1 && s_list.nets[0].proxy.port == 1080, "forget preserves survivor proxy");
    CHECK(!wifi_known_set_proxy("missing", &proxy), "cannot create phantom networks");
    network_proxy_config_t off = {0};
    CHECK(wifi_known_set_proxy("Office", &off), "turn proxy off");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF, "off round trip");
    CHECK(!strstr(fake_get(CONFIG_WIFI_PROFILES_KEY), "secret"), "off removes proxy credentials");
    CHECK(wifi_known_set_proxy("Office", &proxy), "set again");
    fake_reset();
    fake_put("ssid", "Downgraded Home");
    fake_put("wifi_proxy", "{\"ssid\":\"Office\",\"type\":\"socks5\",\"host\":\"proxy.example\",\"port\":1080}");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF,
          "older firmware moving the first network cannot attach its predecessor's proxy");
    CHECK(config_clear_setup() && !fake_get("wifi_proxy"), "full setup reset erases proxy");
    fake_put("ssid", "Office");
    fake_put("password", "wifi1");
    fake_put("wifi_proxy", "{bad json");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_INVALID, "corrupt primary proxy fails closed");
    remember("Home", "wifi2", 0);
    CHECK(load() == 2 && s_list.nets[1].proxy.type == NETWORK_PROXY_INVALID, "invalid proxy survives MRU reorder");
    CHECK(wifi_known_forget("Office") && load() == 1, "forget removes network and proxy");
}

int main(void) {
    wifi_known_init();
    test_proxy_follows_its_network();
    test_empty_and_round_trip();
    test_legacy_single_network();
    test_remember_reorders_and_caps();
    test_forget();
    test_hidden_flag();
    test_channel_follows_first_network();
    test_owe_requirement_follows_network();
    test_owe_survives_failed_migration();
    test_failed_snapshot_write_preserves_all_profiles();
    test_bad_list_is_ignored();
    test_clear_setup_forgets_networks();
    puts("wifi_known: ok");
    return 0;
}
