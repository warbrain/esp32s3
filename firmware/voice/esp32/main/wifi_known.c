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

#include "wifi_known.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "config_store.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "link.wifi_known";

#define SSID_KEY     "ssid"
#define PASSWORD_KEY "password"
#define HIDDEN_KEY   "wifi_hidden"
#define OTHERS_KEY   "wifi_others"
#define CHANNEL_KEY  "wifi_channel"
#define PROXY_KEY    "wifi_proxy"
#define OWE_KEY      "wifi_owe"
#define OWE_PREV_KEY "wifi_owe_prev"
#define PROXY_JSON_MAX 1280

// The NVS string limit; saving drops the oldest networks until their
// credentials and proxy settings fit.
#define OTHERS_JSON_MAX 4000
// A single NVS blob can hold the old primary and secondary JSON together.
#define PROFILES_JSON_MAX 5632
#define CHANNEL_HINT_MAX (WIFI_KNOWN_SSID_MAX + 5)

static SemaphoreHandle_t s_lock;

static void lock(void) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
    if (s_lock) xSemaphoreGive(s_lock);
}

static void wipe(void *buf, size_t len) {
    volatile unsigned char *p = buf;
    while (len--) *p++ = 0;
}

void wifi_known_wipe(wifi_known_list_t *list) {
    if (list) wipe(list, sizeof(*list));
}

void wifi_known_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
}

static bool valid(const char *ssid, const char *password) {
    return ssid && ssid[0] && strlen(ssid) <= WIFI_KNOWN_SSID_MAX
           && strlen(password ? password : "") <= WIFI_KNOWN_PASS_MAX;
}

static int find(const wifi_known_list_t *list, const char *ssid) {
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->nets[i].ssid, ssid) == 0) return i;
    }
    return -1;
}

// Adds a network at the end, unless the list is full or already has it.
static void append(wifi_known_list_t *list, const char *ssid,
                   const char *password, bool hidden) {
    if (list->count >= WIFI_KNOWN_MAX || !valid(ssid, password)
        || find(list, ssid) >= 0) {
        return;
    }
    wifi_known_net_t *net = &list->nets[list->count++];
    memset(net, 0, sizeof(*net));
    strcpy(net->ssid, ssid);
    strcpy(net->password, password ? password : "");
    net->hidden = hidden;
}

// Frees a parsed or built list, clearing the passwords cJSON copied.
static void delete_json(cJSON *root) {
    network_proxy_delete_json(root);
}

static void free_json_text(char *text) {
    if (!text) return;
    wipe(text, strlen(text));
    cJSON_free(text);
}

static bool read_owe(const char *key, wifi_known_net_t *net) {
    char ssid[sizeof(net->ssid)];
    if (!config_get_str(key, ssid, sizeof(ssid))) {
        return config_key_lookup(key) == CONFIG_KEY_NOT_FOUND;
    }
    net->owe |= strcmp(ssid, net->ssid) == 0;
    return ssid[0] != '\0';
}

static bool load_legacy(wifi_known_list_t *list) {
    memset(list, 0, sizeof(*list));
    bool ok = true;
    char ssid[WIFI_KNOWN_SSID_MAX + 1] = {0};
    char pass[WIFI_KNOWN_PASS_MAX + 1] = {0};
    char hidden[2] = {0};
    bool has_first = config_get_str(SSID_KEY, ssid, sizeof(ssid));
    if (has_first && ssid[0]) {
        if (!config_get_str(PASSWORD_KEY, pass, sizeof(pass)) &&
            config_key_lookup(PASSWORD_KEY) != CONFIG_KEY_NOT_FOUND) {
            wipe(pass, sizeof(pass));
            return false;
        }
        append(list, ssid, pass,
               config_get_str(HIDDEN_KEY, hidden, sizeof(hidden))
               && hidden[0] == '1');
        wipe(pass, sizeof(pass));
        bool owe_ok = read_owe(OWE_KEY, &list->nets[0]);
        bool previous_ok = read_owe(OWE_PREV_KEY, &list->nets[0]);
        ok = owe_ok && previous_ok;
    } else if (!has_first && config_key_lookup(SSID_KEY) != CONFIG_KEY_NOT_FOUND) {
        ok = false;
    }

    char *json = malloc(OTHERS_JSON_MAX);
    if (!json) {
        if (list->count) list->nets[0].proxy.type = NETWORK_PROXY_INVALID;
        ESP_LOGW(TAG, "no memory for the other saved networks");
        return false;
    }
    if (list->count && config_key_lookup(PROXY_KEY) != CONFIG_KEY_NOT_FOUND) {
        cJSON *proxy = config_get_str(PROXY_KEY, json, PROXY_JSON_MAX) ? cJSON_Parse(json) : NULL;
        cJSON *owner = cJSON_GetObjectItemCaseSensitive(proxy, "ssid");
        if (!proxy || !cJSON_IsString(owner)) {
            list->nets[0].proxy.type = NETWORK_PROXY_INVALID;
        } else if (!strcmp(owner->valuestring, list->nets[0].ssid)) {
            network_proxy_parse(proxy, &list->nets[0].proxy);
        }
        // Older firmware can change the first SSID while ignoring this key.
        // Its stale proxy must never be applied to a different network.
        delete_json(proxy);
        wipe(json, OTHERS_JSON_MAX);
    }
    if (config_get_str(OTHERS_KEY, json, OTHERS_JSON_MAX)) {
        cJSON *root = cJSON_Parse(json);
        if (cJSON_IsArray(root)) {
            cJSON *item;
            cJSON_ArrayForEach(item, root) {
                cJSON *s = cJSON_GetObjectItemCaseSensitive(item, "s");
                cJSON *p = cJSON_GetObjectItemCaseSensitive(item, "p");
                if (!cJSON_IsString(s)) continue;
                int before = list->count;
                append(list, s->valuestring,
                       cJSON_IsString(p) ? p->valuestring : "",
                       cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "h")));
                if (list->count > before) {
                    network_proxy_parse(cJSON_GetObjectItemCaseSensitive(item, "proxy"),
                                         &list->nets[before].proxy);
                    const cJSON *owe = cJSON_GetObjectItemCaseSensitive(item, "owe");
                    list->nets[before].owe = cJSON_IsTrue(owe);
                    if (owe && !cJSON_IsBool(owe)) ok = false;
                }
            }
        } else if (root || json[0]) {
            ESP_LOGW(TAG, "ignoring unreadable saved networks");
            ok = false;
        }
        delete_json(root);
    } else if (config_key_lookup(OTHERS_KEY) != CONFIG_KEY_NOT_FOUND) {
        ok = false;
    }
    wipe(json, OTHERS_JSON_MAX);
    free(json);
    return ok;
}

static esp_err_t read_profiles(nvs_handle_t nvs, char **out) {
    size_t size = 0;
    esp_err_t err = nvs_get_blob(nvs, CONFIG_WIFI_PROFILES_KEY, NULL, &size);
    if (err != ESP_OK) return err;
    if (size < sizeof("[]") || size > PROFILES_JSON_MAX) return ESP_ERR_INVALID_SIZE;
    const size_t capacity = size;
    char *json = malloc(capacity);
    if (!json) return ESP_ERR_NO_MEM;
    err = nvs_get_blob(nvs, CONFIG_WIFI_PROFILES_KEY, json, &size);
    // NVS may report a missing chunk after returning the size of an existing
    // index. Only a missing index can use the legacy configuration.
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK && (size < sizeof("[]") || size > capacity ||
        json[size - 1] != '\0' || strlen(json) != size - 1)) {
        err = ESP_ERR_INVALID_SIZE;
    }
    if (err == ESP_OK) {
        *out = json;
    } else {
        wipe(json, capacity);
        free(json);
    }
    return err;
}

static bool parse_profiles(const char *json, wifi_known_list_t *list) {
    cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
    bool ok = cJSON_IsArray(root);
    cJSON *item;
    cJSON_ArrayForEach(item, root) {
        if (!ok) break;
        const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(item, "s");
        const cJSON *pass = cJSON_GetObjectItemCaseSensitive(item, "p");
        const cJSON *hidden = cJSON_GetObjectItemCaseSensitive(item, "h");
        const cJSON *owe = cJSON_GetObjectItemCaseSensitive(item, "owe");
        ok = cJSON_IsString(ssid) && cJSON_IsString(pass)
            && (!hidden || cJSON_IsBool(hidden)) && (!owe || cJSON_IsBool(owe))
            && (!cJSON_IsTrue(owe) || !pass->valuestring[0]);
        if (!ok) break;
        const int at = list->count;
        append(list, ssid->valuestring, pass->valuestring, cJSON_IsTrue(hidden));
        ok = list->count > at;
        if (ok) {
            list->nets[at].owe = cJSON_IsTrue(owe);
            network_proxy_parse(cJSON_GetObjectItemCaseSensitive(item, "proxy"),
                                &list->nets[at].proxy);
        }
    }
    delete_json(root);
    return ok;
}

static bool load_locked(wifi_known_list_t *list) {
    memset(list, 0, sizeof(*list));
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(CONFIG_STORE_NAMESPACE, NVS_READONLY, &nvs);
    char *json = NULL;
    if (err == ESP_OK) {
        err = read_profiles(nvs, &json);
        nvs_close(nvs);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) return load_legacy(list);
    const bool ok = err == ESP_OK && parse_profiles(json, list);
    if (json) {
        wipe(json, strlen(json));
        free(json);
    }
    if (!ok) {
        // A missing snapshot is legacy storage. An unreadable snapshot must
        // never revive an older network or discard its encryption policy.
        wifi_known_wipe(list);
        ESP_LOGW(TAG, "could not read saved Wi-Fi profiles: %s",
                 err == ESP_OK ? "invalid record" : esp_err_to_name(err));
    }
    return ok;
}

static char *profiles_json(wifi_known_list_t *list) {
    for (;;) {
        cJSON *root = cJSON_CreateArray();
        bool built = root != NULL;
        for (int i = 0; built && i < list->count; i++) {
            const wifi_known_net_t *net = &list->nets[i];
            cJSON *item = cJSON_CreateObject();
            if (!cJSON_AddItemToArray(root, item)) {
                cJSON_Delete(item);
                built = false;
                break;
            }
            built = cJSON_AddStringToObject(item, "s", net->ssid)
                    && cJSON_AddStringToObject(item, "p", net->password)
                    && (!net->hidden || cJSON_AddTrueToObject(item, "h"))
                    && (!net->owe || cJSON_AddTrueToObject(item, "owe"));
            if (built && net->proxy.type != NETWORK_PROXY_OFF) {
                cJSON *proxy = network_proxy_json(&net->proxy);
                built = proxy && cJSON_AddItemToObject(item, "proxy", proxy);
                if (!built) delete_json(proxy);
            }
        }
        char *text = built ? cJSON_PrintUnformatted(root) : NULL;
        delete_json(root);
        if (!text || strlen(text) < PROFILES_JSON_MAX) return text;
        free_json_text(text);
        if (list->count <= 1) return NULL;
        list->count--;
        ESP_LOGW(TAG, "saved networks too long; forgetting %s",
                 list->nets[list->count].ssid);
        wipe(&list->nets[list->count], sizeof(list->nets[0]));
    }
}

static bool save_locked(wifi_known_list_t *list) {
    char *json = profiles_json(list);
    if (!json) return false;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(CONFIG_STORE_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        char *current = NULL;
        err = read_profiles(nvs, &current);
        const bool changed = err == ESP_ERR_NVS_NOT_FOUND ||
            (err == ESP_OK && strcmp(current, json) != 0);
        if (changed) {
            err = nvs_set_blob(nvs, CONFIG_WIFI_PROFILES_KEY, json, strlen(json) + 1);
            if (err == ESP_OK) err = nvs_commit(nvs);
        }
        if (current) {
            wipe(current, strlen(current));
            free(current);
        }
        nvs_close(nvs);
    }
    free_json_text(json);
    if (err != ESP_OK) ESP_LOGW(TAG, "saving Wi-Fi profiles failed: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

int wifi_known_load(wifi_known_list_t *list) {
    lock();
    load_locked(list);
    unlock();
    return list->count;
}

bool wifi_known_primary_ssid(char ssid[WIFI_KNOWN_SSID_MAX + 1]) {
    wifi_known_list_t *list = malloc(sizeof(*list));
    ssid[0] = '\0';
    if (!list) return false;
    lock();
    const bool found = load_locked(list) && list->count > 0;
    unlock();
    if (found) strcpy(ssid, list->nets[0].ssid);
    wifi_known_wipe(list);
    free(list);
    return found;
}

uint8_t wifi_known_channel(const char *ssid) {
    if (!valid(ssid, NULL)) return 0;
    char hint[CHANNEL_HINT_MAX];
    char *end;
    if (config_get_str(CONFIG_WIFI_CHANNEL_HINT_KEY, hint, sizeof(hint))) {
        const unsigned long channel = strtoul(hint, &end, 10);
        return end != hint && *end == ':' && channel <= UINT8_MAX &&
            strcmp(end + 1, ssid) == 0 ? (uint8_t)channel : 0;
    }
    if (config_key_lookup(CONFIG_WIFI_CHANNEL_HINT_KEY) != CONFIG_KEY_NOT_FOUND) return 0;

    // A legacy hint has no owner field; it only belongs to the legacy SSID.
    char owner[WIFI_KNOWN_SSID_MAX + 1];
    if (!config_get_str(SSID_KEY, owner, sizeof(owner)) || strcmp(owner, ssid) != 0 ||
        !config_get_str(CHANNEL_KEY, hint, sizeof(hint))) return 0;
    const unsigned long channel = strtoul(hint, &end, 10);
    return end != hint && *end == '\0' && channel <= UINT8_MAX ? (uint8_t)channel : 0;
}

bool wifi_known_set_channel(const char *ssid, uint8_t channel) {
    if (!valid(ssid, NULL) || channel == 0) return false;
    char hint[CHANNEL_HINT_MAX];
    char current[sizeof(hint)];
    snprintf(hint, sizeof(hint), "%u:%s", (unsigned)channel, ssid);
    return (config_get_str(CONFIG_WIFI_CHANNEL_HINT_KEY, current, sizeof(current)) &&
        strcmp(current, hint) == 0) || config_set_str(CONFIG_WIFI_CHANNEL_HINT_KEY, hint);
}

// Loads the list, lets edit() build the new one from it, and saves that.
static bool update(bool (*edit)(const wifi_known_list_t *cur,
                                wifi_known_list_t *next, const void *arg),
                   const void *arg) {
    wifi_known_list_t *lists = malloc(2 * sizeof(*lists));
    if (!lists) {
        ESP_LOGW(TAG, "no memory to update the saved networks");
        return false;
    }
    lock();
    memset(&lists[1], 0, sizeof(lists[1]));
    bool ok = load_locked(&lists[0]) && edit(&lists[0], &lists[1], arg)
        && save_locked(&lists[1]);
    unlock();
    wipe(lists, 2 * sizeof(*lists));
    free(lists);
    return ok;
}

typedef struct {
    const char *ssid;
    const char *password;
    int hidden;
    int owe;
} remember_arg_t;

static bool edit_remember(const wifi_known_list_t *cur,
                          wifi_known_list_t *next, const void *arg) {
    const remember_arg_t *r = arg;
    int at = find(cur, r->ssid);
    bool hidden = r->hidden < 0 ? at >= 0 && cur->nets[at].hidden
                                : r->hidden != 0;
    bool owe = r->owe < 0 ? at >= 0 && cur->nets[at].owe : r->owe != 0;
    if (owe && r->password[0]) return false;
    append(next, r->ssid, r->password, hidden);
    next->nets[0].owe = owe;
    if (at >= 0) next->nets[0].proxy = cur->nets[at].proxy;
    for (int i = 0; i < cur->count; i++) {
        if (i != at && next->count < WIFI_KNOWN_MAX) {
            next->nets[next->count++] = cur->nets[i];
        }
    }
    return true;
}

static bool remember(const char *ssid, const char *password, int hidden, int owe) {
    if (!valid(ssid, password)) return false;
    remember_arg_t arg = { ssid, password ? password : "", hidden, owe };
    return update(edit_remember, &arg);
}

bool wifi_known_remember(const char *ssid, const char *password, int hidden) {
    return remember(ssid, password, hidden, -1);
}

bool wifi_known_remember_owe(const char *ssid, const char *password, int hidden, bool owe) {
    return remember(ssid, password, hidden, owe);
}

static bool edit_forget(const wifi_known_list_t *cur,
                        wifi_known_list_t *next, const void *arg) {
    const char *ssid = arg;
    for (int i = 0; i < cur->count; i++) {
        if (strcmp(cur->nets[i].ssid, ssid) == 0) continue;
        next->nets[next->count++] = cur->nets[i];
    }
    return true;
}

bool wifi_known_forget(const char *ssid) {
    if (!ssid || !ssid[0]) return true;
    return update(edit_forget, ssid);
}

bool wifi_known_forget_all(void) {
    lock();
    bool ok = config_clear_wifi();
    unlock();
    return ok;
}

static bool get_settings(const char *ssid, network_proxy_config_t *proxy,
                         bool *owe, bool *found) {
    memset(proxy, 0, sizeof(*proxy));
    *owe = false;
    *found = false;
    if (!ssid || !ssid[0]) return false;
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) { proxy->type = NETWORK_PROXY_INVALID; return false; }
    lock();
    bool ok = load_locked(list);
    unlock();
    int at = find(list, ssid);
    *found = at >= 0;
    if (*found) {
        *proxy = list->nets[at].proxy;
        *owe = list->nets[at].owe;
    }
    wifi_known_wipe(list);
    free(list);
    return ok;
}

bool wifi_known_get_settings(const char *ssid, network_proxy_config_t *proxy, bool *owe) {
    bool found;
    return get_settings(ssid, proxy, owe, &found);
}

bool wifi_known_get_proxy(const char *ssid, network_proxy_config_t *out) {
    bool owe, found;
    get_settings(ssid, out, &owe, &found);
    return found;
}

bool wifi_known_set_proxy(const char *ssid, const network_proxy_config_t *proxy) {
    if (!ssid || !network_proxy_valid(proxy)) return false;
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (!list) return false;
    lock();
    bool loaded = load_locked(list);
    int at = loaded ? find(list, ssid) : -1;
    bool ok = false;
    if (at >= 0) {
        list->nets[at].proxy = *proxy;
        if (proxy->type == NETWORK_PROXY_OFF) memset(&list->nets[at].proxy, 0, sizeof(*proxy));
        ok = save_locked(list);
    }
    unlock();
    wifi_known_wipe(list);
    free(list);
    return ok;
}
