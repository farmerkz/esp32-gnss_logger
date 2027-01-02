/**
 * @file app_wifi.h
 * @brief Модуль управления инициализацией WiFi и сетевым интерфейсом esp_netif (FSM).
 */

#ifndef APP_WIFI_H
#define APP_WIFI_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#ifdef __cplusplus
extern "C" {
#endif

extern EventGroupHandle_t g_network_event_group;

#define BIT_WIFI_CONNECTED    BIT0
#define BIT_AP_AVAILABLE      BIT1
#define BIT_WIFI_FAILED       BIT2
#define BIT_WIFI_DISCONNECTED BIT3

/**
 * @brief Инициализация сетевого стека NVS, esp_netif, драйвера WiFi и запуск FSM задачи.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_wifi_init(void);

/**
 * @brief Состояние конечного автомата WiFi STA.
 */
typedef enum {
    APP_WIFI_STATE_IDLE = 0,
    APP_WIFI_STATE_CONNECTING,
    APP_WIFI_STATE_CONNECTED,
    APP_WIFI_STATE_LOCKED
} app_wifi_state_t;

/**
 * @brief Снимок текущего состояния и сетевых параметров WiFi STA.
 */
typedef struct {
    bool connected;
    app_wifi_state_t state;
    char target_ssid[33];
    char connected_ssid[33];
    char ip[16];
    char netmask[16];
    char gateway[16];
    int8_t rssi_dbm;
    uint8_t channel;
    char bssid[18];
    int retry_count;
    int last_disconnect_reason;
    uint32_t event_bits;
} app_wifi_status_t;

/**
 * @brief Проверка текущего состояния подключения WiFi.
 * @return true если подключён и имеет IP-адрес.
 */
bool app_wifi_is_connected(void);

/**
 * @brief Получение снимка текущего состояния WiFi STA.
 * @param out Указатель на выходную структуру.
 */
void app_wifi_get_status(app_wifi_status_t *out);

#ifdef __cplusplus
}
#endif

#endif // APP_WIFI_H
