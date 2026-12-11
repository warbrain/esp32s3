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

#include "ota.h"
#include "app.h"
#include "esp_app_desc.h"
#include "sdkconfig.h"

#include <stddef.h>

bool ota_is_enabled(void) {
#if CONFIG_HOMEHUB_OTA_ENABLED && !CONFIG_VOICE_LOCAL_VOICE
    return true;
#else
    return false;
#endif
}

#if CONFIG_VOICE_BOARD_ESP_MOSAICO && CONFIG_ESP_IRIS_OTA_DEFAULT_VIA_RECOVERY
#include "esp_ota_ops.h"
#include "esp_partition.h"
#endif

bool ota_installed_by_vibe_mode(void) {
#if CONFIG_VOICE_BOARD_ESP_MOSAICO && CONFIG_ESP_IRIS_OTA_DEFAULT_VIA_RECOVERY
    // Only an ESP-Mosaico build installed through its Vibe Mode firmware
    // (the ESP-Iris overlay, which links Espressif's app-side Recovery
    // support). On the board, Vibe Mode sits in `factory` (Vibe Mode 0.1,
    // Recovery ABI 1) or `vibe_mode`, app/test (0.2, ABI 2), beside its
    // `sysmeta` records and writes apps into an OTA slot: check all of that
    // is there, so nothing else that boots PENDING_VERIFY passes for it.
    const esp_partition_t *running = esp_ota_get_running_partition();
#if CONFIG_ESP_IRIS_RECOVERY_ABI >= 2
    const esp_partition_subtype_t vibe_subtype = ESP_PARTITION_SUBTYPE_APP_TEST;
#else
    const esp_partition_subtype_t vibe_subtype = ESP_PARTITION_SUBTYPE_APP_FACTORY;
#endif
    const esp_partition_t *factory = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, vibe_subtype, NULL);
    const esp_partition_t *sysmeta = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, "sysmeta");
    esp_app_desc_t vibe_mode;
    esp_ota_img_states_t state;
    return running && factory && sysmeta
        && running->type == ESP_PARTITION_TYPE_APP
        && running->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN
        && running->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX
        && running->address != factory->address
        && esp_ota_get_partition_description(factory, &vibe_mode) == ESP_OK
        && esp_ota_get_state_partition(running, &state) == ESP_OK
        && state == ESP_OTA_IMG_PENDING_VERIFY
        // ota_start's own update, if one ever lands here, keeps its check.
        && !ota_verify_recorded_for_running();
#else
    return false;
#endif
}

#if CONFIG_HOMEHUB_OTA_ENABLED && !CONFIG_VOICE_LOCAL_VOICE
#include "stack_monitor.h"
#include "config_store.h"
#include "esp_ota_ops.h"
#include <inttypes.h>
#include <stdint.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "esp_log.h"
#include "esp_system.h"
#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "link.ota";

#define OTA_HTTP_TIMEOUT_MS        30000
#define OTA_MAX_REDIRECTS          5
#define OTA_HTTP_TX_BUFFER_BYTES   4096
#define OTA_USER_AGENT_BYTES       64


typedef struct {
    char *url;
    bool force;
    ota_status_cb cb;
    void *user;
} ota_ctx_t;

// Parse a leading "[v]MAJOR.MINOR.PATCH" into three components. Non-numeric
// suffixes (e.g. git-describe "-15-gabc-dirty") are ignored.
static void parse_ver(const char *s, long out[3]) {
    out[0] = out[1] = out[2] = 0;
    if (!s) return;
    if (*s == 'v' || *s == 'V') s++;
    for (int i = 0; i < 3 && *s; i++) {
        char *end;
        out[i] = strtol(s, &end, 10);
        if (end == s) break;
        s = end;
        if (*s == '.') s++; else break;
    }
}

// True if `cand` is a newer version than `cur`. Numeric semver components win;
// if they're equal, any string difference (e.g. differing git-describe builds)
// counts as newer, and an identical string counts as not-newer.
static bool version_is_newer(const char *cand, const char *cur) {
    long a[3], b[3];
    parse_ver(cand, a);
    parse_ver(cur, b);
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    if (cand && cur && strcmp(cand, cur) != 0) return true;
    return false;
}

static void emit(ota_ctx_t *ctx, ota_result_t result, const char *detail,
                 const char *new_version, const char *running_version) {
    if (!ctx->cb) return;
    ota_event_t ev = {
        .result = result,
        .detail = detail,
        .new_version = new_version,
        .running_version = running_version,
    };
    ctx->cb(&ev, ctx->user);
}

static esp_err_t ota_http_event_handler(esp_http_client_event_t *evt) {
    const char *phase = evt->user_data ? (const char *)evt->user_data : "ota";
    switch (evt->event_id) {
        case HTTP_EVENT_HEADERS_SENT:
            ESP_LOGI(TAG, "%s request headers sent", phase);
            break;
        case HTTP_EVENT_ON_HEADER:
#if CONFIG_HOMEHUB_DEV_BUILD
            ESP_LOGI(TAG, "%s response header: %s", phase,
                     evt->header_key ? evt->header_key : "<unknown>");
#endif
            break;
        case HTTP_EVENT_REDIRECT: {
            esp_http_client_redirect_event_data_t *redirect =
                (esp_http_client_redirect_event_data_t *)evt->data;
            ESP_LOGI(TAG, "%s redirect status=%d", phase,
                     redirect ? redirect->status_code : 0);
            break;
        }
        case HTTP_EVENT_ERROR:
            ESP_LOGW(TAG, "%s http event error", phase);
            break;
        default:
            break;
    }
    return ESP_OK;
}

#if CONFIG_HOMEHUB_DEV_BUILD
static void log_request_headers(const char *phase, const char *method,
                                const char *url, const char *user_agent) {
    (void)url;
    ESP_LOGI(TAG, "%s request: %s", phase, method);
    ESP_LOGI(TAG, "%s request header: User-Agent: %s",
             phase, user_agent ? user_agent : "");
    ESP_LOGI(TAG, "%s request header: Accept: <unset>", phase);
    ESP_LOGI(TAG, "%s request header: Range: <unset>", phase);
}
#else
static void log_request_headers(const char *phase, const char *method,
                                const char *url, const char *user_agent) {
    (void)phase;
    (void)method;
    (void)url;
    (void)user_agent;
}
#endif

// The record of an installed update (ota.h): "<partition address>:<ELF
// SHA-256>" in hex.
#define OTA_VERIFY_KEY "ota_verify"
#define OTA_VERIFY_LEN (8 + 1 + 64)

static void ota_verify_format(uint32_t address, const uint8_t sha[32], char out[OTA_VERIFY_LEN + 1]) {
    int n = snprintf(out, OTA_VERIFY_LEN + 1, "%08" PRIx32 ":", address);
    for (int i = 0; i < 32; i++) {
        n += snprintf(out + n, (size_t)(OTA_VERIFY_LEN + 1 - n), "%02x", sha[i]);
    }
}

bool ota_verify_recorded_for_running(void) {
    const esp_partition_t *part = esp_ota_get_running_partition();
    char want[OTA_VERIFY_LEN + 1], have[OTA_VERIFY_LEN + 2];
    if (!part || !config_get_str(OTA_VERIFY_KEY, have, sizeof(have))) {
        return false;
    }
    ota_verify_format(part->address, esp_app_get_description()->app_elf_sha256, want);
    return strcmp(have, want) == 0;
}

void ota_verify_forget(void) {
    config_erase_key(OTA_VERIFY_KEY);
}

// Streaming OTA on a dedicated task (callers are often on the WS event-handler
// or BLE-host thread, which must not block). Reads the incoming descriptor,
// applies the version gate, then downloads/verifies/installs and reboots.
static void ota_task(void *arg) {
    ota_ctx_t *ctx = (ota_ctx_t *)arg;
    char running[sizeof(esp_app_get_description()->version) + 1];
    memcpy(running, esp_app_get_description()->version, sizeof(running) - 1);
    running[sizeof(running) - 1] = '\0';
    char user_agent[OTA_USER_AGENT_BYTES];
    snprintf(user_agent, sizeof(user_agent), "HatchLink/%s", running);
    ESP_LOGI(TAG, "begin OTA (force=%d, running=%s)", ctx->force, running);

    const char *ota_url = ctx->url;
    log_request_headers("ota download", "GET", ota_url, user_agent);

    esp_http_client_config_t http_cfg = {
        .url = ota_url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = user_agent,
        .timeout_ms = OTA_HTTP_TIMEOUT_MS,
        .keep_alive_enable = true,
        .max_redirection_count = OTA_MAX_REDIRECTS,
        .buffer_size_tx = OTA_HTTP_TX_BUFFER_BYTES,
        .event_handler = ota_http_event_handler,
        .user_data = (void *)"ota download",
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &handle);
    if (err != ESP_OK || !handle) {
        char msg[96];
        snprintf(msg, sizeof(msg), "begin failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "%s", msg);
        emit(ctx, OTA_RESULT_FAILED, msg, NULL, running);
        goto done;
    }

    esp_app_desc_t new_desc;
    err = esp_https_ota_get_img_desc(handle, &new_desc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not read image descriptor: %s",
                 esp_err_to_name(err));
        esp_https_ota_abort(handle);
        emit(ctx, OTA_RESULT_FAILED, "could not read image descriptor", NULL, running);
        goto done;
    }
    char new_version[sizeof(new_desc.version) + 1];
    memcpy(new_version, new_desc.version, sizeof(new_desc.version));
    new_version[sizeof(new_desc.version)] = '\0';
    ESP_LOGI(TAG, "incoming version=%s", new_version);

    if (!ctx->force && !version_is_newer(new_version, running)) {
        ESP_LOGW(TAG, "skipping: %s not newer than %s", new_version, running);
        esp_https_ota_abort(handle);
        emit(ctx, OTA_RESULT_SKIPPED, "image not newer than running version",
             new_version, running);
        goto done;
    }

    while ((err = esp_https_ota_perform(handle)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        // streaming; yield briefly between reads
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    if (err != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "download failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "%s", msg);
        esp_https_ota_abort(handle);
        emit(ctx, OTA_RESULT_FAILED, msg, new_version, running);
        goto done;
    }
    if (!esp_https_ota_is_complete_data_received(handle)) {
        ESP_LOGE(TAG, "incomplete image received");
        esp_https_ota_abort(handle);
        emit(ctx, OTA_RESULT_FAILED, "incomplete image received", new_version, running);
        goto done;
    }

    // The next boot holds this image to the health check (app.c), so record it
    // before finish() can switch the boot partition.
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    char record[OTA_VERIFY_LEN + 1];
    if (target) {
        ota_verify_format(target->address, new_desc.app_elf_sha256, record);
    }
    if (!target || !config_set_str(OTA_VERIFY_KEY, record)) {
        ESP_LOGE(TAG, "could not record the update for its health check");
        esp_https_ota_abort(handle);
        emit(ctx, OTA_RESULT_FAILED, "could not record the update", new_version, running);
        goto done;
    }

    // finish() validates SHA-256 + signature (when enabled) and sets the boot
    // partition. Do NOT abort after calling finish.
    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        ota_verify_forget();
        char msg[96];
        snprintf(msg, sizeof(msg), "verify/finish failed: %s", esp_err_to_name(err));
        ESP_LOGE(TAG, "%s", msg);
        emit(ctx, OTA_RESULT_FAILED, msg, new_version, running);
        goto done;
    }

    ESP_LOGI(TAG, "applied %s -> %s, rebooting", running, new_version);
    emit(ctx, OTA_RESULT_APPLIED, "applied", new_version, running);
    // Let any status notification flush before the reboot tears down the link.
    vTaskDelay(pdMS_TO_TICKS(750));
    stack_monitor_record(NULL);
    esp_restart();

done:
    free(ctx->url);
    free(ctx);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

void ota_start(const char *url, bool force, ota_status_cb cb, void *user) {
    ota_ctx_t *ctx = url && *url ? calloc(1, sizeof(*ctx)) : NULL;
    if (ctx) {
        ctx->url = strdup(url);
        ctx->force = force;
        ctx->cb = cb;
        ctx->user = user;
    }
    if (!ctx || !ctx->url) {
        ESP_LOGE(TAG, "could not start OTA: %s",
                 url && *url ? "out of memory" : "empty URL");
        if (ctx) free(ctx);
        if (cb) {
            ota_event_t ev = { .result = OTA_RESULT_FAILED,
                               .detail = url && *url ? "out of memory" : "empty url" };
            cb(&ev, user);
        }
        return;
    }
    // 16 KB stack: TLS handshake + flash writes during the OTA download.
    if (xTaskCreate(ota_task, "ota", 16384, ctx, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start OTA task");
        free(ctx->url);
        free(ctx);
        if (cb) {
            ota_event_t ev = { .result = OTA_RESULT_FAILED,
                               .detail = "could not start ota task" };
            cb(&ev, user);
        }
    }
}

#else

bool ota_verify_recorded_for_running(void) {
    return false;
}

void ota_verify_forget(void) {
}

void ota_start(const char *url, bool force, ota_status_cb cb, void *user) {
    (void)url;
    (void)force;
    if (cb) {
        ota_event_t ev = {
            .result = OTA_RESULT_SKIPPED,
            .detail = "OTA disabled in this build",
            .new_version = NULL,
            .running_version = esp_app_get_description()->version,
        };
        cb(&ev, user);
    }
}

#endif

#if CONFIG_VOICE_LOCAL_VOICE
// ESP-IDF places this immediately after esp_app_desc_t in the signed image.
// Keep it in the ordinary local profile as well as the optional downloader.
const char voice_local_ota_profile[32] __attribute__((section(".rodata_custom_desc"))) =
    "voice/s3-175c/local-ota/v1";

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wifi_mgr.h"

enum { LOCAL_OTA_IDLE, LOCAL_OTA_PENDING, LOCAL_OTA_CHECKING };
static const char *LOCAL_TAG = "voice.ota";
static atomic_int s_local_verify;
static atomic_bool s_local_ready;
static atomic_bool s_local_installing;

bool ota_local_owner_reset_available(void) {
    return atomic_load(&s_local_verify) == LOCAL_OTA_IDLE && !atomic_load(&s_local_installing);
}

static void local_ota_reply(const char *status, const char *detail) {
    printf("@ota %s %s\n", status, detail);
    fflush(stdout);
}

static void local_ota_rollback(const char *reason) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    ESP_LOGW(LOCAL_TAG, "ota_trial action=rollback running=0x%08" PRIx32 " reason=\"%s\"",
             running ? running->address : 0, reason);
    local_ota_reply("rollback", reason);
    // The bootloader marks a still-pending trial aborted and chooses the
    // verified fallback. Avoid re-verifying it on the small USB or health stack.
    app_request_restart(0);
}

static void local_ota_health_task(void *arg) {
    (void)arg;
    const int64_t deadline = esp_timer_get_time() + 180LL * 1000 * 1000;
    while (atomic_load(&s_local_verify) != LOCAL_OTA_IDLE) {
        int pending = LOCAL_OTA_PENDING;
        if (esp_timer_get_time() >= deadline &&
            atomic_compare_exchange_strong(&s_local_verify, &pending, LOCAL_OTA_CHECKING)) {
            local_ota_rollback("USB confirmation timeout");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    vTaskDelete(NULL);
}

void ota_local_boot(void) {
    const esp_partition_t *partition = esp_ota_get_running_partition();
    if (!partition) return;
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    const esp_err_t status = esp_ota_get_state_partition(partition, &state);
    ESP_LOGI(LOCAL_TAG, "ota_boot running=0x%08" PRIx32 " slot=%s state=%u status=%s",
             partition->address, partition->label, (unsigned)state, esp_err_to_name(status));
    if (status != ESP_OK || state != ESP_OTA_IMG_PENDING_VERIFY) return;
    atomic_store(&s_local_verify, LOCAL_OTA_PENDING);
    ESP_LOGW(LOCAL_TAG, "trial boot; test display, touch, audio and Wi-Fi, then confirm over USB within 180 seconds");
    int pending = LOCAL_OTA_PENDING;
    if (xTaskCreate(local_ota_health_task, "ota_health", 3072, NULL, 4, NULL) != pdPASS &&
        atomic_compare_exchange_strong(&s_local_verify, &pending, LOCAL_OTA_CHECKING)) {
        local_ota_rollback("health watchdog unavailable");
    }
}

void ota_local_set_ready(bool ready) {
    atomic_store(&s_local_ready, ready);
}

static void local_ota_confirm_result(esp_err_t status, const char *detail) {
    const esp_partition_t *running = esp_ota_get_running_partition();
    ESP_LOGI(LOCAL_TAG, "ota_trial action=confirm running=0x%08" PRIx32 " status=%s",
             running ? running->address : 0, esp_err_to_name(status));
    local_ota_reply(status == ESP_OK ? "confirmed" : "failed", detail);
}

static void local_ota_confirm(bool accept) {
    if (atomic_load(&s_local_verify) != LOCAL_OTA_PENDING) {
        local_ota_reply("skipped", "no trial is awaiting confirmation");
        return;
    }
    if (accept && (!atomic_load(&s_local_ready) || !wifi_mgr_is_connected())) {
        local_ota_confirm_result(ESP_ERR_INVALID_STATE, "display, audio or Wi-Fi is not ready");
        return;
    }
    int pending = LOCAL_OTA_PENDING;
    if (!atomic_compare_exchange_strong(&s_local_verify, &pending, LOCAL_OTA_CHECKING)) {
        local_ota_reply("skipped", "no trial is awaiting confirmation");
        return;
    }
    if (!accept) {
        local_ota_rollback("rejected over USB");
        return;
    }
    const esp_err_t error = esp_ota_mark_app_valid_cancel_rollback();
    atomic_store(&s_local_verify, error == ESP_OK ? LOCAL_OTA_IDLE : LOCAL_OTA_PENDING);
    local_ota_confirm_result(error, esp_err_to_name(error));
}

#if CONFIG_VOICE_LOCAL_OTA_ENABLED
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "freertos/idf_additions.h"
#include "local_voice/local_voice.h"
#include "local_voice/voice_owner.h"
#include "mbedtls/base64.h"
#include "voice_session.h"

enum {
    LOCAL_OTA_BUFFER_BYTES = 4096,
    LOCAL_OTA_FLASH_BUFFER_BYTES = 1024,
    LOCAL_OTA_FLASH_STACK_BYTES = 6144,
    LOCAL_OTA_DOWNLOAD_STACK_BYTES = 16384,
    LOCAL_OTA_CERT_BYTES = 720,
    LOCAL_OTA_HEADER_BYTES = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) +
        sizeof(esp_app_desc_t) + sizeof(voice_local_ota_profile),
};
typedef enum {
    LOCAL_OTA_FLASH_WRITE,
    LOCAL_OTA_FLASH_COMMIT,
    LOCAL_OTA_FLASH_DONE,
} local_ota_flash_command_t;
typedef struct {
    char *url;
    size_t certificate_bytes;
    bool allow_same;
    const esp_partition_t *running;
    const esp_partition_t *target;
    int64_t started_us;
    uint32_t received_bytes;
    uint32_t expected_bytes;
    TaskHandle_t writer;
    TaskHandle_t reader;
    uint8_t *flash_buffer;
    // Only one block is in flight. Direct notifications hand ownership over.
    local_ota_flash_command_t command;
    const uint8_t *data;
    size_t bytes;
    esp_err_t result;
    unsigned char certificate[LOCAL_OTA_CERT_BYTES];
} local_ota_request_t;

static bool local_ota_slot(const esp_partition_t *partition) {
    return partition && partition->type == ESP_PARTITION_TYPE_APP &&
        partition->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN &&
        partition->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX;
}

static esp_err_t local_ota_prepare_baseline(const esp_partition_t *running) {
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (!local_ota_slot(running) || !boot || boot->address != running->address)
        return ESP_ERR_INVALID_STATE;
    esp_ota_img_states_t state;
    const esp_err_t status = esp_ota_get_state_partition(running, &state);
    if (status == ESP_OK && state == ESP_OTA_IMG_VALID) return ESP_OK;
    if (status != ESP_ERR_NOT_FOUND && !(status == ESP_OK && state == ESP_OTA_IMG_UNDEFINED))
        return ESP_ERR_INVALID_STATE;

    // Bootloader metadata may be blank after the USB flash of a healthy app.
    // Establish that exact running image as the fallback before switching slots.
    const esp_err_t selected = esp_ota_set_boot_partition(running);
    return selected == ESP_OK ? esp_ota_mark_app_valid_cancel_rollback() : selected;
}

static bool local_ota_parse_version(const char *version, unsigned long parts[3]) {
    for (unsigned i = 0; i < 3; ++i) {
        char *end;
        if (*version < '0' || *version > '9') return false;
        parts[i] = strtoul(version, &end, 10);
        if (parts[i] > 999999 || (i < 2 && *end != '.')) return false;
        if (i == 2) return *end == '\0' || *end == '-' || *end == '+';
        version = end + 1;
    }
    return false;
}

static bool local_ota_version_allowed(const char *incoming, const char *running, bool allow_same) {
    unsigned long a[3], b[3];
    if (!local_ota_parse_version(incoming, a) || !local_ota_parse_version(running, b)) return false;
    for (unsigned i = 0; i < 3; ++i) {
        if (a[i] != b[i]) return a[i] > b[i];
    }
    return allow_same && strcmp(incoming, running) == 0;
}

static esp_err_t local_ota_validate_header(const uint8_t *data, bool allow_same) {
    esp_image_header_t header;
    esp_app_desc_t incoming;
    memcpy(&header, data, sizeof(header));
    const uint8_t *descriptor = data + sizeof(header) + sizeof(esp_image_segment_header_t);
    memcpy(&incoming, descriptor, sizeof(incoming));
    const esp_app_desc_t *running = esp_app_get_description();
    if (header.magic != ESP_IMAGE_HEADER_MAGIC || incoming.magic_word != ESP_APP_DESC_MAGIC_WORD ||
        !memchr(incoming.project_name, '\0', sizeof(incoming.project_name)) ||
        !memchr(incoming.version, '\0', sizeof(incoming.version)) ||
        strcmp(incoming.project_name, running->project_name) != 0 ||
        memcmp(descriptor + sizeof(incoming), voice_local_ota_profile, sizeof(voice_local_ota_profile)) != 0)
        return ESP_ERR_OTA_VALIDATE_FAILED;
    if (!local_ota_version_allowed(incoming.version, running->version, allow_same)) return ESP_ERR_INVALID_VERSION;
    return esp_ota_check_image_validity(ESP_PARTITION_TYPE_APP, &header, &incoming);
}

// Every flash API runs on the internal-stack writer, including image signature
// checks, boot metadata updates and a successful reboot.
static esp_err_t local_ota_begin_image(const local_ota_request_t *request, esp_ota_handle_t *handle) {
    esp_err_t result = local_ota_validate_header(request->data, request->allow_same);
    // A fallback boot can leave the inactive slot selected in otadata.
    // Check the running baseline before the first erase or write to that slot.
    if (result == ESP_OK) result = local_ota_prepare_baseline(request->running);
    if (result != ESP_OK) return result;
    return esp_ota_begin(request->target, OTA_WITH_SEQUENTIAL_WRITES, handle);
}

static esp_err_t local_ota_select_image(const local_ota_request_t *request) {
    esp_err_t result = esp_ota_set_boot_partition(request->target);
    if (result == ESP_OK && !esp_ota_check_rollback_is_possible()) {
        esp_err_t restored = esp_ota_set_boot_partition(request->running);
        if (restored == ESP_OK) restored = esp_ota_mark_app_valid_cancel_rollback();
        if (restored != ESP_OK) ESP_LOGE(LOCAL_TAG, "could not restore fallback boot selection: %s", esp_err_to_name(restored));
        result = ESP_ERR_OTA_ROLLBACK_FAILED;
    }
    return result;
}

static esp_err_t local_ota_write_block(const local_ota_request_t *request, esp_ota_handle_t handle) {
    for (size_t offset = 0; offset < request->bytes;) {
        const size_t remaining = request->bytes - offset;
        const size_t count = remaining < LOCAL_OTA_FLASH_BUFFER_BYTES ? remaining : LOCAL_OTA_FLASH_BUFFER_BYTES;
        memcpy(request->flash_buffer, request->data + offset, count);
        const esp_err_t result = esp_ota_write(handle, request->flash_buffer, count);
        if (result != ESP_OK) return result;
        offset += count;
    }
    return ESP_OK;
}

static void local_ota_release_request(local_ota_request_t *request) {
    if (!request) return;
    free(request->url);
    heap_caps_free(request->flash_buffer);
    heap_caps_free(request);
}

static void local_ota_flash_worker(void *arg) {
    local_ota_request_t *request = arg;
    esp_ota_handle_t handle = 0;
    bool writing = false;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (request->command == LOCAL_OTA_FLASH_DONE) break;
        esp_err_t result = ESP_OK;
        if (request->command == LOCAL_OTA_FLASH_WRITE) {
            if (!writing) {
                result = local_ota_begin_image(request, &handle);
                writing = result == ESP_OK;
            }
            if (writing) result = local_ota_write_block(request, handle);
        } else if (writing) {
            result = esp_ota_end(handle); // Verifies the signature and releases the handle.
            writing = false;
            if (result == ESP_OK) result = local_ota_select_image(request);
        } else {
            result = ESP_ERR_INVALID_STATE;
        }
        request->result = result;
        xTaskNotifyGive(request->reader);
    }
    if (writing) esp_ota_abort(handle);
    const esp_err_t result = request->result;
    ESP_LOGI(LOCAL_TAG, "ota_transfer phase=finish running=0x%08" PRIx32 " target=0x%08" PRIx32
             " bytes=%" PRIu32 " total=%" PRIu32 " elapsed_ms=%" PRIi64 " status=%s",
             request->running->address, request->target->address, request->received_bytes, request->expected_bytes,
             (esp_timer_get_time() - request->started_us) / 1000, esp_err_to_name(result));
    // Completion is the reader's last use of this context. Reclaim its PSRAM
    // stack from here rather than needing a second internal cleanup task.
    if (request->reader) vTaskDeleteWithCaps(request->reader);
    local_ota_release_request(request);
    ESP_LOGI(LOCAL_TAG, "OTA flash worker stack spare: %u bytes", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if (result == ESP_OK) {
        local_ota_reply("rebooting", "signed image verified; test audio, display, touch and Wi-Fi then send >ota.confirm");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    voice_session_resume_after_ota();
    atomic_store(&s_local_installing, false);
    local_ota_reply("failed", esp_err_to_name(result));
    vTaskDelete(NULL);
}

static esp_err_t local_ota_flash_request(local_ota_request_t *request, local_ota_flash_command_t command,
                                        const uint8_t *data, size_t bytes) {
    request->command = command;
    request->data = data;
    request->bytes = bytes;
    xTaskNotifyGive(request->writer);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    return request->result;
}

static esp_err_t local_ota_download(local_ota_request_t *request) {
    const esp_http_client_config_t config = {
        .url = request->url,
        .cert_pem = (const char *)request->certificate,
        .cert_len = request->certificate_bytes,
        .disable_auto_redirect = true,
        .timeout_ms = 5000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    uint8_t *buffer = heap_caps_malloc(LOCAL_OTA_BUFFER_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_err_t result = ESP_ERR_NO_MEM;
    if (!client || !buffer) goto done;
    if (esp_http_client_get_transport_type(client) != HTTP_TRANSPORT_OVER_SSL) {
        result = ESP_ERR_INVALID_ARG;
        goto done;
    }
    const int64_t deadline = esp_timer_get_time() + 180LL * 1000 * 1000;
    result = esp_http_client_open(client, 0);
    if (result != ESP_OK) goto done;
    const int64_t bytes = esp_http_client_fetch_headers(client);
    if (bytes == -ESP_ERR_HTTP_EAGAIN) {
        result = ESP_ERR_TIMEOUT;
        goto done;
    }
    // This low-level client never follows a redirect. Require a complete app
    // file with a bounded Content-Length from the pinned HTTPS origin.
    if (esp_http_client_get_status_code(client) != 200 || esp_http_client_is_chunked_response(client) ||
        bytes < LOCAL_OTA_HEADER_BYTES || bytes > request->target->size) {
        result = ESP_ERR_INVALID_RESPONSE;
        goto done;
    }
    request->expected_bytes = (uint32_t)bytes;
    size_t total = 0;
    bool writing = false;
    while (total < (size_t)bytes) {
        const size_t wanted = writing ? LOCAL_OTA_BUFFER_BYTES : LOCAL_OTA_HEADER_BYTES;
        const size_t remaining = (size_t)bytes - total;
        const size_t request_size = writing ? (remaining < wanted ? remaining : wanted) : wanted - total;
        if (esp_timer_get_time() >= deadline) {
            result = ESP_ERR_TIMEOUT;
            goto done;
        }
        const int received = esp_http_client_read(client, (char *)buffer + (writing ? 0 : total), (int)request_size);
        if (received <= 0) {
            result = received == -ESP_ERR_HTTP_EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
            goto done;
        }
        total += (size_t)received;
        request->received_bytes = (uint32_t)total;
        size_t to_write = (size_t)received;
        if (!writing) {
            if (total < LOCAL_OTA_HEADER_BYTES) continue;
            writing = true;
            to_write = LOCAL_OTA_HEADER_BYTES;
        }
        result = local_ota_flash_request(request, LOCAL_OTA_FLASH_WRITE, buffer, to_write);
        if (result != ESP_OK) goto done;
        vTaskDelay(1);
    }
    if (!esp_http_client_is_complete_data_received(client)) {
        result = ESP_ERR_INVALID_RESPONSE;
        goto done;
    }
    result = local_ota_flash_request(request, LOCAL_OTA_FLASH_COMMIT, NULL, 0);
done:
    if (client) esp_http_client_cleanup(client);
    heap_caps_free(buffer);
    return result;
}

static void local_ota_finish_download(local_ota_request_t *request, esp_err_t result) {
    request->result = result;
    request->command = LOCAL_OTA_FLASH_DONE;
    xTaskNotifyGive(request->writer);
}

static void local_ota_worker(void *arg) {
    local_ota_request_t *request = arg;
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY); // Wait for the USB start reply.
    const esp_err_t result = local_ota_download(request);
    ESP_LOGI(LOCAL_TAG, "OTA HTTPS worker stack spare: %u bytes", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    local_ota_finish_download(request, result);
    // The same-core writer deletes this suspended task and returns its stack.
    vTaskSuspend(NULL);
}

static bool local_ota_url_valid(const char *url, size_t length) {
    if (length <= 8 || memcmp(url, "https://", 8) != 0) return false;
    const char *authority = url + 8;
    const char *slash = memchr(authority, '/', length - 8);
    if (!slash || slash == authority || memchr(authority, '@', (size_t)(slash - authority))) return false;
    for (size_t i = 8; i < length; ++i) {
        const unsigned char c = (unsigned char)url[i];
        if (c <= ' ' || c >= 0x7f || c == '#' || c == '\\') return false;
    }
    return true;
}

static void local_ota_install(const char *arguments, bool allow_same) {
    if (!atomic_load(&s_local_ready) || !wifi_mgr_is_connected()) {
        local_ota_reply("failed", "wait for device startup and Wi-Fi before updating");
        return;
    }
    if (atomic_load(&s_local_verify) != LOCAL_OTA_IDLE || atomic_exchange(&s_local_installing, true)) {
        local_ota_reply("skipped", "an update or trial is already in progress");
        return;
    }
    if (local_voice_reset_state() == LOCAL_VOICE_RESET_RUNNING || voice_owner_blocked()) {
        atomic_store(&s_local_installing, false);
        local_ota_reply("skipped", "device cleanup is pending");
        return;
    }
    local_ota_request_t *request = NULL;
    bool suspended = false;
    const char *error = "expected HTTPS URL and base64 DER CA certificate";
    const char *separator = strchr(arguments, ' ');
    if (!separator || !local_ota_url_valid(arguments, (size_t)(separator - arguments)) || !separator[1]) goto fail;
    error = "out of memory";
    request = heap_caps_calloc(1, sizeof(*request), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!request) goto fail;
    request->url = strndup(arguments, (size_t)(separator - arguments));
    if (!request->url) goto fail;
    request->allow_same = allow_same;
    error = "invalid or oversized DER CA certificate";
    const unsigned char *pin = (const unsigned char *)separator + 1;
    if (mbedtls_base64_decode(request->certificate, sizeof(request->certificate), &request->certificate_bytes,
            pin, strlen((const char *)pin)) != 0 || request->certificate_bytes == 0) goto fail;
    error = "another voice capture or readback is active";
    if (!voice_session_suspend_for_ota()) goto fail;
    suspended = true;
    error = "no distinct inactive OTA app slot";
    request->running = esp_ota_get_running_partition();
    if (!local_ota_slot(request->running)) goto fail;
    request->target = esp_ota_get_next_update_partition(request->running);
    if (!local_ota_slot(request->target) || request->running->address == request->target->address) goto fail;
    request->started_us = esp_timer_get_time();
    error = "could not reserve internal OTA flash memory";
    const BaseType_t core = xPortGetCoreID();
    if (xTaskCreatePinnedToCore(local_ota_flash_worker, "ota_flash", LOCAL_OTA_FLASH_STACK_BYTES,
            request, 4, &request->writer, core) != pdPASS) goto fail;
    ESP_LOGI(LOCAL_TAG, "ota_transfer phase=start running=0x%08" PRIx32 " target=0x%08" PRIx32,
             request->running->address, request->target->address);
    request->flash_buffer = heap_caps_malloc(LOCAL_OTA_FLASH_BUFFER_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!request->flash_buffer ||
        xTaskCreatePinnedToCoreWithCaps(local_ota_worker, "ota_https", LOCAL_OTA_DOWNLOAD_STACK_BYTES,
            request, 4, &request->reader, core, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        local_ota_finish_download(request, ESP_ERR_NO_MEM);
        return;
    }
    local_ota_reply("started", "downloading to the inactive slot");
    xTaskNotifyGive(request->reader);
    return;
fail:
    local_ota_release_request(request);
    if (suspended) voice_session_resume_after_ota();
    atomic_store(&s_local_installing, false);
    local_ota_reply("failed", error);
}
#else
static void local_ota_install(const char *arguments, bool allow_same) {
    (void)arguments;
    (void)allow_same;
    local_ota_reply("skipped", "local download disabled in this build");
}
#endif

bool ota_local_console_command(const char *line) {
    if (!strcmp(line, "ota.status")) {
        const int verify = atomic_load(&s_local_verify);
        const bool installing = atomic_load(&s_local_installing);
        const esp_partition_t *running = esp_ota_get_running_partition();
        ESP_LOGI(LOCAL_TAG, "ota_state running=0x%08" PRIx32 " verify=%d installing=%u",
                 running ? running->address : 0, verify, (unsigned)installing);
        const char *status = verify != LOCAL_OTA_IDLE ? "trial; awaiting USB confirmation" :
            installing ? "downloading" :
#if CONFIG_VOICE_LOCAL_OTA_ENABLED
            "idle";
#else
            "idle; local download disabled";
#endif
        local_ota_reply("status", status);
    } else if (!strcmp(line, "ota.confirm")) {
        local_ota_confirm(true);
    } else if (!strcmp(line, "ota.reject")) {
        local_ota_confirm(false);
    } else if (!strncmp(line, "ota.install=", 12)) {
        local_ota_install(line + 12, false);
    } else if (!strncmp(line, "ota.install_same=", 17)) {
        local_ota_install(line + 17, true);
    } else {
        return false;
    }
    return true;
}
#endif
