/**
 * @file app_gnss.h
 * @brief Модуль автоопределения скорости UART, инициализации и приема данных от GNSS модуля.
 */

#ifndef APP_GNSS_H
#define APP_GNSS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "ubx_parser.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GNSS_UART_NUM             UART_NUM_2
#define GNSS_TX_GPIO_PIN          17
#define GNSS_RX_GPIO_PIN          16
#define GNSS_TARGET_BAUD          115200
#define APP_GNSS_MONITOR_RING_CAP 64

/**
 * @brief Направление UBX-кадра в кольцевом буфере мониторинга.
 */
typedef enum {
    APP_GNSS_DIR_RX = 0, // Принят от GNSS-модуля
    APP_GNSS_DIR_TX = 1  // Отправлен к GNSS-модулю
} app_gnss_dir_t;

/**
 * @brief Статус UBX-кадра в кольцевом буфере мониторинга.
 */
typedef enum {
    APP_GNSS_FRAME_OK = 0,  // Обычный валидный кадр
    APP_GNSS_FRAME_ACK = 1, // Подтверждение ACK
    APP_GNSS_FRAME_NAK = 2, // Отказ NAK
    APP_GNSS_FRAME_ERR = 3  // Ошибка разбора / CRC
} app_gnss_frame_status_t;

/**
 * @brief Запись события обмена UBX для онлайн-мониторинга.
 */
typedef struct {
    uint32_t seq;         // Монотонно возрастающий номер события (с 1)
    uint32_t uptime_ms;   // Время с запуска системы в мс
    uint8_t  dir;         // Направление (app_gnss_dir_t)
    uint8_t  msg_class;   // Класс сообщения UBX
    uint8_t  msg_id;      // ID сообщения UBX
    uint8_t  status;      // Статус кадра (app_gnss_frame_status_t)
    uint16_t payload_len; // Полная длина полезной нагрузки
    uint8_t  preview_len; // Число байт в preview (0..16)
    uint8_t  preview[16]; // Превью начала payload
} app_gnss_frame_event_t;

/**
 * @brief Сводная статистика UART/UBX и версии GNSS-модуля.
 */
typedef struct {
    uint32_t baudrate;           // Текущая скорость UART
    bool     ubx_mode;           // true, если модуль переведён в UBX-режим
    bool     initialized;        // true после успешного app_gnss_init()
    uint64_t rx_bytes_total;     // Всего принято байт после старта RX-задачи
    uint64_t tx_bytes_total;     // Всего отправлено байт
    uint32_t rx_frames_total;    // Всего валидных принятых UBX-кадров
    uint32_t tx_frames_total;    // Всего отправленных кадров
    uint32_t pvt_cnt;            // Принято NAV-PVT
    uint32_t dop_cnt;            // Принято NAV-DOP
    uint32_t ack_cnt;            // Принято ACK
    uint32_t nak_cnt;            // Принято NAK
    uint32_t mon_ver_cnt;        // Принято MON-VER
    uint32_t other_cnt;          // Принято прочих валидных кадров
    uint32_t err_cnt;            // Число ошибок парсера
    uint32_t last_rx_age_ms;     // Возраст последнего приёма байт, мс
    uint32_t last_tx_age_ms;     // Возраст последней отправки, мс
    uint32_t last_pvt_age_ms;    // Возраст последнего NAV-PVT, мс
    bool     has_last_rx;        // Был ли хотя бы один приём байт
    bool     has_last_tx;        // Была ли хотя бы одна отправка
    bool     has_last_pvt;       // Был ли хотя бы один NAV-PVT
    bool     has_mon_ver;        // Сохранена ли версия из MON-VER
    char     sw_version[32];     // Версия ПО из MON-VER
    char     hw_version[16];     // Версия АО из MON-VER
    uint32_t latest_seq;         // Последний номер события в мониторе
    uint32_t dropped_before_seq; // Все события с seq <= этого значения уже вытеснены/сброшены
} app_gnss_stats_t;

/**
 * @brief Инициализация GNSS модуля: автоопределение скорости UART, переключение на 115200 бод,
 * верификация и конфигурация динамической модели и масок.
 * @return esp_err_t ESP_OK при успешном выходе на 115200 бод и инициализации.
 */
esp_err_t app_gnss_init(void);

/**
 * @brief Получение актуальных принятых данных PVT.
 * @param pvt Выходной указатель на структуру ubx_nav_pvt_t.
 * @return true если данные доступны.
 */
bool app_gnss_get_latest_pvt(ubx_nav_pvt_t *pvt);

/**
 * @brief Атомарное получение свежего валидного 3D-фикса PVT (устраняет TOCTOU).
 * @param pvt Выходной указатель на структуру ubx_nav_pvt_t.
 * @param max_age_ms Максимально допустимый возраст последнего пакета в мс (0 — без проверки возраста).
 * @return true если получен свежий валидный 3D-фикс (fixType == 3 && gnssFixOK == 1).
 */
bool app_gnss_get_valid_pvt(ubx_nav_pvt_t *pvt, uint32_t max_age_ms);

/**
 * @brief Проверка валидности текущей 3D фиксации GNSS.
 * @return true если зафиксирована 3D позиция и gnssFixOK == 1.
 */
bool app_gnss_is_fix_valid(void);

/**
 * @brief Получение последних принятых данных DOP (Dilution of Precision).
 * @param dop Выходной указатель на структуру ubx_nav_dop_t.
 * @return true если данные DOP доступны (был принят хотя бы один пакет NAV-DOP).
 */
bool app_gnss_get_latest_dop(ubx_nav_dop_t *dop);

/**
 * @brief Возвращает потокобезопасный снимок статистики обмена UART/UBX и версии модуля.
 * @param out Выходной указатель на структуру app_gnss_stats_t.
 */
void app_gnss_get_stats(app_gnss_stats_t *out);

/**
 * @brief Возвращает события UBX из кольцевого буфера мониторинга с seq > since_seq.
 * @param since_seq Возвращать только записи с seq строго больше этого значения (0 — весь буфер).
 * @param dir_filter Фильтр направления: -1 = все, 0 = RX, 1 = TX.
 * @param out_frames Выходной массив событий (может быть NULL при max_frames == 0).
 * @param max_frames Максимальное число копируемых записей.
 * @param out_latest_seq Выходной указатель на текущий последний seq (может быть NULL).
 * @param out_dropped_before Выходной указатель на границу пропущенных seq (может быть NULL).
 * @return Число скопированных записей.
 */
size_t app_gnss_get_monitor_frames(uint32_t since_seq, int dir_filter,
                                   app_gnss_frame_event_t *out_frames, size_t max_frames,
                                   uint32_t *out_latest_seq, uint32_t *out_dropped_before);

/**
 * @brief Очищает записи кольцевого буфера мониторинга (не сбрасывая счётчик seq).
 */
void app_gnss_clear_monitor(void);

/**
 * @brief Отправляет безопасный read-only Poll-запрос UBX (MON-VER, NAV-PVT, NAV-DOP).
 * @param msg_class Класс сообщения UBX.
 * @param msg_id Идентификатор сообщения UBX.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE или ESP_FAIL.
 */
esp_err_t app_gnss_poll_ubx(uint8_t msg_class, uint8_t msg_id);

#ifdef __cplusplus
}
#endif

#endif // APP_GNSS_H
