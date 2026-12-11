#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef int esp_err_t;
typedef unsigned nvs_handle_t;
typedef void *QueueHandle_t;

enum {
    ESP_OK, ESP_FAIL, ESP_ERR_NVS_NOT_FOUND, ESP_ERR_INVALID_STATE,
    NVS_READONLY, NVS_READWRITE, pdPASS, MALLOC_CAP_INTERNAL = 8, MALLOC_CAP_8BIT = 16,
};

static uint8_t committed, staged;
static bool commit_fails, read_fails, create_task_fails;
static bool history_blocked, history_exists = true, factory_settings_exist = true;
static bool history_fails, factory_fails, bond_erase_fails, bonds_exist = true;
static bool ota_busy;
static unsigned restarts, history_wipes, factory_wipes;
static int64_t now_us = 2000000;
static void (*queued_task)(void *);
static void *queued_arg;

static esp_err_t nvs_open(const char *name, unsigned mode, nvs_handle_t *out)
{
    assert(strcmp(name, "voice_owner") == 0);
    if (mode == NVS_READONLY && read_fails) return ESP_FAIL;
    if (mode == NVS_READONLY && committed == 0) return ESP_ERR_NVS_NOT_FOUND;
    staged = committed;
    *out = mode;
    return ESP_OK;
}

static esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *out)
{
    assert(handle == NVS_READONLY && strcmp(key, "reset_pending") == 0);
    if (committed == 0) return ESP_ERR_NVS_NOT_FOUND;
    *out = committed;
    return ESP_OK;
}

static esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value)
{
    assert(handle == NVS_READWRITE && strcmp(key, "reset_pending") == 0);
    staged = value;
    return ESP_OK;
}

static esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key)
{
    assert(handle == NVS_READWRITE && strcmp(key, "reset_pending") == 0);
    staged = 0;
    return committed == 0 ? ESP_ERR_NVS_NOT_FOUND : ESP_OK;
}

static esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == NVS_READWRITE);
    if (commit_fails) return ESP_FAIL;
    committed = staged;
    return ESP_OK;
}

static void nvs_close(nvs_handle_t handle) { (void)handle; }
static int64_t esp_timer_get_time(void) { return now_us; }
static const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "error"; }

static void log_event(const char *tag, const char *message, ...)
{
    (void)tag;
    (void)message;
}

#define ESP_LOGE log_event
#define ESP_LOGI log_event

static int xTaskCreateWithCaps(void (*function)(void *), const char *name, unsigned stack,
                               void *arg, unsigned priority, void *out, unsigned caps)
{
    (void)name;
    (void)stack;
    (void)priority;
    (void)out;
    (void)caps;
    if (create_task_fails) return ESP_FAIL;
    assert(!queued_task);
    queued_task = function;
    queued_arg = arg;
    return pdPASS;
}

static void vTaskDeleteWithCaps(void *task) { assert(task == NULL); }

/* Including the real module lets simulated boots reset its RAM state. */
#include "voice_owner.c"

void voice_input_request_restart(void)
{
    assert(committed == OWNER_REPLACE || committed == OWNER_FACTORY);
    assert(history_blocked && voice_owner_blocked());
    ++restarts;
}

void voice_history_set_blocked(bool blocked) { history_blocked = blocked; }

bool voice_history_erase_at_boot(void)
{
    assert(committed != OWNER_NONE && voice_owner_blocked() && history_blocked);
    ++history_wipes;
    if (history_fails) return false;
    history_exists = false;
    return true;
}

static bool clear_factory_settings(void)
{
    assert(committed == OWNER_FACTORY && !history_exists && voice_owner_blocked());
    ++factory_wipes;
    if (factory_fails) return false;
    factory_settings_exist = false;
    return true;
}

esp_err_t voice_ble_erase_saved_bonds(void)
{
    assert(voice_owner_blocked() && history_blocked && !history_exists && committed != OWNER_NONE);
    assert(committed != OWNER_FACTORY || !factory_settings_exist);
    if (bond_erase_fails) return ESP_FAIL;
    bonds_exist = false;
    return ESP_OK;
}

static void run_request(void)
{
    assert(queued_task);
    void (*task)(void *) = queued_task;
    queued_task = NULL;
    task(queued_arg);
}

static bool reset_available(void)
{
    return !ota_busy;
}

static void boot(void)
{
    assert(!queued_task);
    atomic_store(&s_status, LOCAL_VOICE_RESET_IDLE);
    atomic_store(&s_action, OWNER_NONE);
    atomic_store(&s_persisted_action, OWNER_NONE);
    atomic_store(&s_blocked, false);
    atomic_store(&s_open_pairing, false);
    atomic_store(&s_restart_requested_ms, 0);
    history_blocked = false;
    voice_owner_prepare_boot(clear_factory_settings, reset_available);
}

static void expect_blocked_failure(owner_action_t pending)
{
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_FAILED);
    assert(voice_owner_blocked() && history_blocked && committed == pending);
    assert(!voice_owner_take_pairing_request());
}

static void expect_clean_completion(bool opens_pairing)
{
    assert(!history_exists && !bonds_exist && committed == OWNER_NONE);
    assert(!voice_owner_blocked() && !history_blocked);
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_IDLE);
    assert(voice_owner_take_pairing_request() == opens_pairing);
    assert(!voice_owner_take_pairing_request());
}

static void test_normal(void)
{
    boot();
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_IDLE && !voice_owner_blocked());
    assert(!voice_owner_take_pairing_request());
    assert(history_exists && factory_settings_exist && bonds_exist);
    assert(!history_wipes && !factory_wipes && !restarts);
}

static void test_replace(void)
{
    boot();
    assert(voice_owner_request_replace());
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_RUNNING);
    assert(committed == OWNER_NONE && !restarts && !voice_owner_blocked());
    assert(!voice_owner_request_replace() && !local_voice_factory_reset());
    run_request();
    assert(committed == OWNER_REPLACE && restarts == 1 && voice_owner_blocked());
    assert(history_exists && factory_settings_exist && bonds_exist);
    boot();
    expect_clean_completion(true);
    assert(history_wipes == 1 && factory_settings_exist && factory_wipes == 0);
    boot();
    expect_clean_completion(false);
    assert(history_wipes == 1 && factory_wipes == 0);
}

static void test_factory(void)
{
    boot();
    assert(local_voice_factory_reset());
    run_request();
    assert(committed == OWNER_FACTORY && restarts == 1 && factory_settings_exist);
    boot();
    assert(!factory_settings_exist);
    expect_clean_completion(false);
    assert(history_wipes == 1 && factory_wipes == 1);
}

static void test_failures(void)
{
    committed = OWNER_REPLACE;
    history_fails = true;
    boot();
    expect_blocked_failure(OWNER_REPLACE);
    assert(history_exists && bonds_exist && factory_wipes == 0);
    assert(voice_owner_request_replace());
    run_request();
    history_fails = false;
    bond_erase_fails = true;
    boot();
    expect_blocked_failure(OWNER_REPLACE);
    assert(!history_exists && bonds_exist && factory_wipes == 0);

    commit_fails = true;
    assert(local_voice_factory_reset());
    run_request();
    expect_blocked_failure(OWNER_REPLACE);
    assert(!local_voice_reset_is_factory());
    commit_fails = false;
    assert(local_voice_factory_reset());
    run_request();
    factory_fails = true;
    boot();
    expect_blocked_failure(OWNER_FACTORY);
    assert(local_voice_reset_is_factory() && factory_settings_exist && bonds_exist);
    assert(!voice_owner_request_replace() && local_voice_factory_reset());
    run_request();
    factory_fails = false;
    bond_erase_fails = false;
    commit_fails = true;
    boot();
    expect_blocked_failure(OWNER_FACTORY);
    assert(!bonds_exist && !factory_settings_exist);
    commit_fails = false;
    boot();
    expect_clean_completion(false);
}

static void test_request_failure(void)
{
    boot();
    create_task_fails = true;
    assert(!voice_owner_request_replace() && !queued_task);
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_FAILED);
    create_task_fails = false;
    commit_fails = true;
    assert(local_voice_factory_reset());
    run_request();
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_FAILED);
    assert(committed == OWNER_NONE && !restarts && !voice_owner_blocked());
    assert(!history_blocked && history_exists && factory_settings_exist && bonds_exist);
    boot();
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_IDLE);
    assert(history_wipes == 0 && factory_wipes == 0);
}

static void test_read_failure(void)
{
    committed = OWNER_REPLACE;
    read_fails = true;
    boot();
    expect_blocked_failure(OWNER_REPLACE);
    assert(history_exists && factory_settings_exist && bonds_exist);
    read_fails = false;
    boot();
    expect_clean_completion(true);
    assert(factory_settings_exist && factory_wipes == 0);
}

static void test_restart_timeout(void)
{
    boot();
    assert(voice_owner_request_replace());
    run_request();
    now_us += 14900000;
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_RUNNING);
    now_us += 200000;
    expect_blocked_failure(OWNER_REPLACE);
    assert(history_exists && bonds_exist);
    assert(voice_owner_request_replace());
    run_request();
    assert(restarts == 2);
    boot();
    expect_clean_completion(true);
}

static void test_ota_busy(void)
{
    boot();
    ota_busy = true;
    assert(!local_voice_reset_available());
    assert(!voice_owner_request_replace() && !local_voice_factory_reset());
    assert(local_voice_reset_state() == LOCAL_VOICE_RESET_IDLE);
    assert(!queued_task && committed == OWNER_NONE && !restarts && !voice_owner_blocked());
    ota_busy = false;
    assert(local_voice_reset_available() && local_voice_factory_reset());
    run_request();
    assert(committed == OWNER_FACTORY && restarts == 1);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (strcmp(argv[1], "normal") == 0) test_normal();
    else if (strcmp(argv[1], "replace") == 0) test_replace();
    else if (strcmp(argv[1], "factory") == 0) test_factory();
    else if (strcmp(argv[1], "failures") == 0) test_failures();
    else if (strcmp(argv[1], "request_failure") == 0) test_request_failure();
    else if (strcmp(argv[1], "read_failure") == 0) test_read_failure();
    else if (strcmp(argv[1], "restart_timeout") == 0) test_restart_timeout();
    else if (strcmp(argv[1], "ota_busy") == 0) test_ota_busy();
    else return 1;
    return 0;
}
