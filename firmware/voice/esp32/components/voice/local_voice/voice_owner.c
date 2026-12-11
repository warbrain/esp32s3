#include "voice_owner.h"

#include <stdatomic.h>
#include <stdint.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "nvs.h"

#include "local_voice.h"
#include "voice_ble.h"
#include "voice_device_input.h"
#include "voice_history.h"

typedef enum {
    OWNER_NONE,
    OWNER_REPLACE,
    OWNER_FACTORY,
} owner_action_t;

static const char *TAG = "voice_owner";
static const char *NAMESPACE = "voice_owner";
static const char *RESET_KEY = "reset_pending";
static atomic_int s_status;
static atomic_int s_action;
static atomic_int s_persisted_action;
static atomic_bool s_blocked;
static atomic_bool s_open_pairing;
static atomic_uint s_restart_requested_ms;
static bool (*s_reset_available)(void);

static esp_err_t load_action(owner_action_t *action)
{
    *action = OWNER_NONE;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    uint8_t value = 0;
    err = nvs_get_u8(nvs, RESET_KEY, &value);
    nvs_close(nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    if (value != OWNER_REPLACE && value != OWNER_FACTORY) return ESP_ERR_INVALID_STATE;
    *action = (owner_action_t)value;
    return ESP_OK;
}

static esp_err_t store_action(owner_action_t action)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    if (action == OWNER_NONE) {
        err = nvs_erase_key(nvs, RESET_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    } else {
        err = nvs_set_u8(nvs, RESET_KEY, (uint8_t)action);
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static void block_owner_data(void)
{
    atomic_store(&s_blocked, true);
    voice_history_set_blocked(true);
}

static void report_failure(void)
{
    atomic_store(&s_status, LOCAL_VOICE_RESET_FAILED);
}

bool voice_owner_blocked(void)
{
    return atomic_load(&s_blocked);
}

bool voice_owner_take_pairing_request(void)
{
    return atomic_exchange(&s_open_pairing, false);
}

bool local_voice_reset_available(void)
{
    return s_reset_available && s_reset_available();
}

void voice_owner_prepare_boot(bool (*clear_factory_settings)(void), bool (*reset_available)(void))
{
    s_reset_available = reset_available;
    owner_action_t action;
    esp_err_t err = load_action(&action);
    if (err != ESP_OK) {
        /* An unreadable marker cannot be treated as an ordinary boot. */
        ESP_LOGE(TAG, "could not read owner reset state: %s", esp_err_to_name(err));
        atomic_store(&s_action, OWNER_FACTORY);
        atomic_store(&s_persisted_action, OWNER_FACTORY);
        block_owner_data();
        report_failure();
        return;
    }
    if (action == OWNER_NONE) return;
    atomic_store(&s_persisted_action, action);
    atomic_store(&s_action, action);
    atomic_store(&s_status, LOCAL_VOICE_RESET_RUNNING);
    block_owner_data();

    /* Every step is idempotent. The UI, history writer and BLE host have
     * not started, so none of them can reload or rewrite the old data. */
    if (!voice_history_erase_at_boot() ||
        (action == OWNER_FACTORY && (!clear_factory_settings || !clear_factory_settings()))) {
        ESP_LOGE(TAG, "owner data could not be cleared");
        report_failure();
        return;
    }
    err = voice_ble_erase_saved_bonds();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not erase saved BLE bonds: %s", esp_err_to_name(err));
        report_failure();
        return;
    }
    err = store_action(OWNER_NONE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not finish owner reset: %s", esp_err_to_name(err));
        report_failure();
        return;
    }
    atomic_store(&s_persisted_action, OWNER_NONE);
    atomic_store(&s_open_pairing, action == OWNER_REPLACE);
    voice_history_set_blocked(false);
    atomic_store(&s_blocked, false);
    atomic_store(&s_status, LOCAL_VOICE_RESET_IDLE);
    ESP_LOGI(TAG, "owner reset complete");
}

static void request_task(void *arg)
{
    const owner_action_t action = (owner_action_t)(uintptr_t)arg;
    const esp_err_t err = store_action(action);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not record owner reset: %s", esp_err_to_name(err));
        const int persisted = atomic_load(&s_persisted_action);
        if (persisted != OWNER_NONE) atomic_store(&s_action, persisted);
        report_failure();
    } else {
        atomic_store(&s_persisted_action, action);
        block_owner_data();
        atomic_store(&s_restart_requested_ms, ((uint32_t)(esp_timer_get_time() / 1000)) | 1u);
        voice_input_request_restart();
    }
    vTaskDeleteWithCaps(NULL);
}

static bool request_reset(owner_action_t action)
{
    int previous = atomic_load(&s_status);
    if (previous == LOCAL_VOICE_RESET_RUNNING ||
        (action == OWNER_REPLACE && atomic_load(&s_persisted_action) == OWNER_FACTORY) ||
        !atomic_compare_exchange_strong(&s_status, &previous, LOCAL_VOICE_RESET_RUNNING)) {
        return false;
    }
    /* Publish RUNNING before checking OTA. OTA claims its own state before
     * checking ours, so a reset and an install cannot both proceed. */
    if (!local_voice_reset_available()) {
        atomic_store(&s_status, previous);
        return false;
    }
    atomic_store(&s_action, action);
    atomic_store(&s_restart_requested_ms, 0);
    if (xTaskCreateWithCaps(request_task, "voice_owner", 4096, (void *)(uintptr_t)action,
                            3, NULL, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) == pdPASS) {
        return true;
    }
    const int persisted = atomic_load(&s_persisted_action);
    if (persisted != OWNER_NONE) atomic_store(&s_action, persisted);
    ESP_LOGE(TAG, "could not start owner reset request");
    report_failure();
    return false;
}

bool voice_owner_request_replace(void)
{
    return request_reset(OWNER_REPLACE);
}

bool local_voice_factory_reset(void)
{
    return request_reset(OWNER_FACTORY);
}

local_voice_reset_state_t local_voice_reset_state(void)
{
    const uint32_t restart_ms = atomic_load(&s_restart_requested_ms);
    const uint32_t now_ms = ((uint32_t)(esp_timer_get_time() / 1000)) | 1u;
    int status = atomic_load(&s_status);
    if (status == LOCAL_VOICE_RESET_RUNNING && restart_ms && now_ms - restart_ms > 15000 &&
        atomic_compare_exchange_strong(&s_status, &status, LOCAL_VOICE_RESET_FAILED)) {
        return LOCAL_VOICE_RESET_FAILED;
    }
    return (local_voice_reset_state_t)status;
}

bool local_voice_reset_is_factory(void)
{
    return atomic_load(&s_action) == OWNER_FACTORY;
}
