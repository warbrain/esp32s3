#include <sys/time.h>
#include <time.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "quic_client.h"

extern const char probe_ca_start[] asm("_binary_probe_ca_pem_start");
extern const char probe_ca_end[] asm("_binary_probe_ca_pem_end");

static const char *TAG = "voice_quic_probe";

enum { WIFI_ADDRESS_READY = BIT0, WIFI_DISCONNECTED = BIT1 };

static void on_wifi_event(void *context, esp_event_base_t base, int32_t id, void *data)
{
    EventGroupHandle_t events = context;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(events, WIFI_ADDRESS_READY);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *failure = data;
        ESP_LOGW(TAG, "Wi-Fi disconnected, reason=%u", (unsigned)failure->reason);
        xEventGroupSetBits(events, WIFI_DISCONNECTED);
    }
}

static esp_err_t connect_saved_wifi(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *station = esp_netif_create_default_wifi_sta();
    if (station == NULL) {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    wifi_config_t saved = {0};
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
    ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA, &saved));
    if (saved.sta.ssid[0] == '\0') {
        ESP_LOGE(TAG, "No saved Wi-Fi network on the watch");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &saved));

    EventGroupHandle_t events = xEventGroupCreate();
    if (events == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_event_handler_instance_t wifi_handler, ip_handler;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                        on_wifi_event, events, &wifi_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        on_wifi_event, events, &ip_handler));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    esp_err_t result = ESP_ERR_TIMEOUT;
    const TickType_t started = xTaskGetTickCount();
    const TickType_t budget = pdMS_TO_TICKS(20000);
    for (unsigned attempt = 1; attempt <= 6; ++attempt) {
        ESP_LOGI(TAG, "Wi-Fi connect attempt %u", attempt);
        result = esp_wifi_connect();
        if (result != ESP_OK) {
            break;
        }
        TickType_t elapsed = xTaskGetTickCount() - started;
        const EventBits_t outcome = xEventGroupWaitBits(events, WIFI_ADDRESS_READY | WIFI_DISCONNECTED,
                                                        pdTRUE, pdFALSE, elapsed < budget ? budget - elapsed : 0);
        if ((outcome & WIFI_ADDRESS_READY) && !(outcome & WIFI_DISCONNECTED)) {
            esp_netif_ip_info_t ip;
            wifi_ap_record_t access_point;
            if (esp_netif_get_ip_info(station, &ip) == ESP_OK &&
                esp_wifi_sta_get_ap_info(&access_point) == ESP_OK) {
                ESP_LOGI(TAG, "Wi-Fi ready at " IPSTR ", RSSI %d dBm", IP2STR(&ip.ip), access_point.rssi);
                result = ESP_OK;
                break;
            }
        }
        result = ESP_ERR_TIMEOUT;
        if (!(outcome & WIFI_DISCONNECTED) || xTaskGetTickCount() - started >= budget) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(350));
    }
    ESP_ERROR_CHECK(esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_handler));
    vEventGroupDelete(events);
    return result;
}

void app_main(void)
{
    ESP_LOGI(TAG, "QUIC voice test with four 20 ms Opus frames");
    const esp_err_t wifi = connect_saved_wifi();
    if (wifi != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi unavailable: %s", esp_err_to_name(wifi));
        return;
    }

    // This offline test uses the build time as the initial certificate clock.
    if (time(NULL) < QUIC_PROBE_BUILD_EPOCH) {
        const struct timeval build_time = {.tv_sec = QUIC_PROBE_BUILD_EPOCH};
        if (settimeofday(&build_time, NULL) != 0) {
            ESP_LOGE(TAG, "Could not initialize the certificate clock");
            return;
        }
    }

    const int result = quic_probe_exchange(CONFIG_QUIC_PROBE_HOST, CONFIG_QUIC_PROBE_PORT,
                                           CONFIG_QUIC_PROBE_SERVER_NAME, probe_ca_start,
                                           (size_t)(probe_ca_end - probe_ca_start));
    if (result == 0) {
        ESP_LOGI(TAG, "QUIC voice probe passed");
    } else {
        ESP_LOGE(TAG, "QUIC voice probe failed: %d", result);
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_stop());
}
