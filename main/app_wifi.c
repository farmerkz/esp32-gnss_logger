/**
 * @file app_wifi.c
 * @brief Реализация FSM драйвера WiFi в режиме Station.
 */

#include "app_wifi.h"
#include <string.h>
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "app_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "WIFI_FSM";

EventGroupHandle_t g_network_event_group;

// Локальные флаги и состояние, разделяемые между event_handler, wifi_fsm_task и API статуса
static volatile bool s_is_connected = false;
static volatile bool s_disconnect_expected = false;
static volatile int s_retry_count = 0;
static volatile app_wifi_state_t s_wifi_state = APP_WIFI_STATE_IDLE;
static volatile int s_last_disc_reason = 0;
static esp_netif_t *s_netif_sta = NULL;

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "WiFi STA started.");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *conn = (wifi_event_sta_connected_t *)event_data;
        ESP_LOGI(TAG, "WiFi STA connected: channel=%u, authmode=%d", conn->channel, (int)conn->authmode);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        s_is_connected = false;
        s_last_disc_reason = (int)disc->reason;
        if (s_wifi_state == APP_WIFI_STATE_CONNECTED) {
            s_wifi_state = s_disconnect_expected ? APP_WIFI_STATE_IDLE : APP_WIFI_STATE_CONNECTING;
        }
        xEventGroupClearBits(g_network_event_group, BIT_WIFI_CONNECTED);
        xEventGroupSetBits(g_network_event_group, BIT_WIFI_DISCONNECTED);
        if (!s_disconnect_expected) {
            ESP_LOGW(TAG, "WiFi disconnected, reason: %d", disc->reason);
        } else {
            ESP_LOGI(TAG, "WiFi intentional disconnect.");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP address: " IPSTR, IP2STR(&event->ip_info.ip));
        s_is_connected = true;
        s_wifi_state = APP_WIFI_STATE_CONNECTED;
        xEventGroupClearBits(g_network_event_group, BIT_WIFI_DISCONNECTED);
        xEventGroupSetBits(g_network_event_group, BIT_WIFI_CONNECTED);
    }
}

static void app_wifi_task(void *pvParameters)
{
    const int MAX_RETRIES = 6;

    for (;;) {
        // Ожидание появления AP от сканера
        s_wifi_state = APP_WIFI_STATE_IDLE;
        s_retry_count = 0;
        ESP_LOGI(TAG, "WIFI_IDLE: Waiting for BIT_AP_AVAILABLE...");
        xEventGroupWaitBits(g_network_event_group, BIT_AP_AVAILABLE,
                            pdFALSE, pdFALSE, portMAX_DELAY);

        ESP_LOGI(TAG, "AP Available detected. Trying to connect...");
        
        wifi_config_t wifi_config;
        memset(&wifi_config, 0, sizeof(wifi_config_t));
        strncpy((char *)wifi_config.sta.ssid, g_app_config.wifi_ssid, sizeof(wifi_config.sta.ssid) - 1);
        strncpy((char *)wifi_config.sta.password, g_app_config.wifi_passwd, sizeof(wifi_config.sta.password) - 1);

        wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        wifi_config.sta.pmf_cfg.capable  = true;
        wifi_config.sta.pmf_cfg.required = false;
        wifi_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
        
        s_retry_count = 0;
        s_disconnect_expected = false;
        s_wifi_state = APP_WIFI_STATE_CONNECTING;

        bool locked = false;

        while (s_retry_count < MAX_RETRIES) {
            // Если AP_AVAILABLE пропал (например, внешне сбросили) - выходим из цикла
            if (!(xEventGroupGetBits(g_network_event_group) & BIT_AP_AVAILABLE)) {
                break;
            }

            if (!s_is_connected) {
                s_wifi_state = APP_WIFI_STATE_CONNECTING;
                if (s_retry_count > 0) {
                    esp_wifi_disconnect();
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
                ESP_LOGI(TAG, "Connecting to SSID '%s' (attempt %d/%d)...",
                         g_app_config.wifi_ssid, s_retry_count + 1, MAX_RETRIES);
                esp_wifi_connect();
                // Ждем либо получения IP (BIT_WIFI_CONNECTED), либо мы сами отвалимся и retry++
                // Для этого ждем 15 секунд на попытку
                EventBits_t bits = xEventGroupWaitBits(g_network_event_group, 
                                                       BIT_WIFI_CONNECTED, 
                                                       pdFALSE, pdFALSE, 
                                                       pdMS_TO_TICKS(15000));
                if (bits & BIT_WIFI_CONNECTED) {
                    s_retry_count = 0; // Сброс счетчика при успешном получении IP
                    s_wifi_state = APP_WIFI_STATE_CONNECTED;
                    // Ждем разрыва связи или пропажи BIT_AP_AVAILABLE
                    while ((xEventGroupGetBits(g_network_event_group) & BIT_WIFI_CONNECTED) &&
                           (xEventGroupGetBits(g_network_event_group) & BIT_AP_AVAILABLE)) {
                        vTaskDelay(pdMS_TO_TICKS(1000));
                    }
                    EventBits_t exit_bits = xEventGroupGetBits(g_network_event_group);
                    ESP_LOGI(TAG, "Leaving WiFi connected loop (connected=%d, ap_avail=%d)",
                             (exit_bits & BIT_WIFI_CONNECTED) != 0,
                             (exit_bits & BIT_AP_AVAILABLE) != 0);
                } else {
                    s_retry_count++;
                    ESP_LOGW(TAG, "Connection attempt %d/%d failed.", s_retry_count, MAX_RETRIES);
                }
            } else {
                // Уже подключены, ждем обрыва связи
                s_wifi_state = APP_WIFI_STATE_CONNECTED;
                while ((xEventGroupGetBits(g_network_event_group) & BIT_WIFI_CONNECTED) &&
                       (xEventGroupGetBits(g_network_event_group) & BIT_AP_AVAILABLE)) {
                    vTaskDelay(pdMS_TO_TICKS(1000));
                }
            }

            // Если AP_AVAILABLE пропал - выходим
            if (!(xEventGroupGetBits(g_network_event_group) & BIT_AP_AVAILABLE)) {
                break;
            }

            if (s_retry_count >= MAX_RETRIES) {
                locked = true;
                break;
            }
        }

        // Отключаемся и ждём фактического WIFI_EVENT_STA_DISCONNECTED перед разблокировкой сканера
        s_disconnect_expected = true;
        xEventGroupClearBits(g_network_event_group, BIT_WIFI_DISCONNECTED);
        esp_wifi_disconnect();
        EventBits_t disc_bits = xEventGroupWaitBits(g_network_event_group, BIT_WIFI_DISCONNECTED,
                                                    pdFALSE, pdFALSE, pdMS_TO_TICKS(2000));
        ESP_LOGI(TAG, "Disconnect wait result: %s",
                 (disc_bits & BIT_WIFI_DISCONNECTED) ? "confirmed" : "timeout (2000 ms)");
        xEventGroupClearBits(g_network_event_group, BIT_WIFI_CONNECTED);
        s_is_connected = false;

        if (locked) {
            s_wifi_state = APP_WIFI_STATE_LOCKED;
            ESP_LOGE(TAG, "WIFI_LOCKED: %d retries failed. Setting BIT_WIFI_FAILED.", MAX_RETRIES);
            xEventGroupSetBits(g_network_event_group, BIT_WIFI_FAILED);
            
            // Ждем пока сканер убедится, что AP исчезла (снимет BIT_AP_AVAILABLE)
            while (xEventGroupGetBits(g_network_event_group) & BIT_AP_AVAILABLE) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            
            // Блокировка снята
            ESP_LOGI(TAG, "AP absence confirmed. Clearing BIT_WIFI_FAILED.");
            xEventGroupClearBits(g_network_event_group, BIT_WIFI_FAILED);
            s_wifi_state = APP_WIFI_STATE_IDLE;
        } else {
            s_wifi_state = APP_WIFI_STATE_IDLE;
        }
    }
}

esp_err_t app_wifi_init(void)
{
    s_is_connected = false;
    s_disconnect_expected = false;
    s_retry_count = 0;
    s_wifi_state = APP_WIFI_STATE_IDLE;
    s_last_disc_reason = 0;

    g_network_event_group = xEventGroupCreate();
    xEventGroupSetBits(g_network_event_group, BIT_WIFI_DISCONNECTED);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_netif_sta = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    xTaskCreatePinnedToCore(app_wifi_task, "wifi_fsm_task", 4096, NULL, 4, NULL, 1);

    ESP_LOGI(TAG, "WiFi FSM driver initialized");
    return ESP_OK;
}

bool app_wifi_is_connected(void)
{
    return s_is_connected;
}

void app_wifi_get_status(app_wifi_status_t *out)
{
    if (out == NULL) {
        return;
    }

    memset(out, 0, sizeof(*out));
    out->connected = s_is_connected;
    out->state = s_wifi_state;
    strncpy(out->target_ssid, g_app_config.wifi_ssid, sizeof(out->target_ssid) - 1);
    out->target_ssid[sizeof(out->target_ssid) - 1] = '\0';
    out->retry_count = s_retry_count;
    out->last_disconnect_reason = s_last_disc_reason;
    out->event_bits = g_network_event_group ? (uint32_t)xEventGroupGetBits(g_network_event_group) : 0;

    if (out->connected && s_netif_sta != NULL) {
        esp_netif_ip_info_t ip_info;
        memset(&ip_info, 0, sizeof(ip_info));
        if (esp_netif_get_ip_info(s_netif_sta, &ip_info) == ESP_OK) {
            snprintf(out->ip, sizeof(out->ip), IPSTR, IP2STR(&ip_info.ip));
            snprintf(out->netmask, sizeof(out->netmask), IPSTR, IP2STR(&ip_info.netmask));
            snprintf(out->gateway, sizeof(out->gateway), IPSTR, IP2STR(&ip_info.gw));
        }
    }

    if (out->connected) {
        wifi_ap_record_t ap_info;
        memset(&ap_info, 0, sizeof(ap_info));
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            memcpy(out->connected_ssid, ap_info.ssid, sizeof(out->connected_ssid) - 1);
            out->connected_ssid[sizeof(out->connected_ssid) - 1] = '\0';
            out->rssi_dbm = ap_info.rssi;
            out->channel = ap_info.primary;
            snprintf(out->bssid, sizeof(out->bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
                     ap_info.bssid[0], ap_info.bssid[1], ap_info.bssid[2],
                     ap_info.bssid[3], ap_info.bssid[4], ap_info.bssid[5]);
        }
    }
}
