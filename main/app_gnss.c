/**
 * @file app_gnss.c
 * @brief Реализация автоопределения скорости UART, переключения на 115200 бод и обработки UBX.
 */

#include "app_gnss.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "app_config.h"
#include "app_buzzer.h"

static const char *TAG = "GNSS";

static ubx_parser_t    s_ubx_parser;
static ubx_nav_pvt_t   s_latest_pvt;
static ubx_nav_dop_t   s_latest_dop;
static bool            s_has_pvt      = false;
static bool            s_has_dop      = false;
static bool            s_prev_fix_state = false;
static TickType_t      s_last_pvt_tick = 0;
static SemaphoreHandle_t s_pvt_mutex  = NULL;

/* Синхронизация и состояние подсистемы онлайн-мониторинга UBX */
static portMUX_TYPE      s_mon_spinlock     = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_tx_mutex         = NULL;
static bool              s_gnss_initialized = false;
static uint32_t          s_current_baud     = 0;
static bool              s_ubx_mode         = false;

static app_gnss_frame_event_t s_mon_ring[APP_GNSS_MONITOR_RING_CAP];
static size_t   s_mon_write_idx = 0;
static size_t   s_mon_count     = 0;
static uint32_t s_mon_seq       = 0;

/* Кумулятивная статистика UART/UBX и сохранённая версия из MON-VER */
static uint64_t   s_rx_bytes_total    = 0;
static uint64_t   s_tx_bytes_total    = 0;
static uint32_t   s_rx_frames_total   = 0;
static uint32_t   s_tx_frames_total   = 0;
static uint32_t   s_pvt_cnt           = 0;
static uint32_t   s_dop_cnt           = 0;
static uint32_t   s_ack_cnt           = 0;
static uint32_t   s_nak_cnt           = 0;
static uint32_t   s_mon_ver_cnt       = 0;
static uint32_t   s_other_cnt         = 0;
static uint32_t   s_err_cnt           = 0;
static TickType_t s_last_rx_tick      = 0;
static TickType_t s_last_tx_tick      = 0;
static bool       s_has_last_rx       = false;
static bool       s_has_last_tx       = false;
static TickType_t s_last_err_log_tick = 0;
static bool       s_has_err_log       = false;
static bool       s_has_mon_ver       = false;
static char       s_sw_version[32]    = {0};
static char       s_hw_version[16]    = {0};

static const uint32_t s_baud_rates[] = {115200, 9600, 38400, 57600, 19200};
#define NUM_BAUD_RATES (sizeof(s_baud_rates) / sizeof(s_baud_rates[0]))

/**
 * @brief Переводит число тиков FreeRTOS в миллисекунды без промежуточного переполнения uint32_t.
 */
static inline uint32_t ticks_to_ms_u32(TickType_t ticks)
{
    return (uint32_t)(((uint64_t)ticks * 1000ULL) / configTICK_RATE_HZ);
}

/**
 * @brief Записывает событие UBX-кадра в кольцевой буфер мониторинга.
 *        Должна вызываться строго под portENTER_CRITICAL(&s_mon_spinlock).
 */
static void mon_push_frame_locked(uint8_t dir, uint8_t msg_class, uint8_t msg_id,
                                  uint8_t status, uint16_t payload_len,
                                  const uint8_t *preview, uint8_t preview_len,
                                  TickType_t now_tick)
{
    if (preview_len > sizeof(s_mon_ring[0].preview)) {
        preview_len = (uint8_t)sizeof(s_mon_ring[0].preview);
    }

    s_mon_seq++;
    if (s_mon_seq == 0) {
        s_mon_seq = 1; // Значение 0 зарезервировано для пустого фильтра since_seq
    }

    app_gnss_frame_event_t *slot = &s_mon_ring[s_mon_write_idx];
    slot->seq = s_mon_seq;
    slot->uptime_ms = ticks_to_ms_u32(now_tick);
    slot->dir = dir;
    slot->msg_class = msg_class;
    slot->msg_id = msg_id;
    slot->status = status;
    slot->payload_len = payload_len;

    if (preview != NULL && preview_len > 0) {
        memcpy(slot->preview, preview, preview_len);
        slot->preview_len = preview_len;
    } else {
        slot->preview_len = 0;
    }
    if (slot->preview_len < sizeof(slot->preview)) {
        memset(&slot->preview[slot->preview_len], 0, sizeof(slot->preview) - slot->preview_len);
    }

    s_mon_write_idx = (s_mon_write_idx + 1U) % APP_GNSS_MONITOR_RING_CAP;
    if (s_mon_count < APP_GNSS_MONITOR_RING_CAP) {
        s_mon_count++;
    }
}

/**
 * @brief Сохраняет строки swVersion/hwVersion из ответа UBX-MON-VER, если длина payload >= 40 байт.
 */
static void save_mon_ver_if_valid(const uint8_t *payload, uint16_t len)
{
    if (payload == NULL || len < 40) {
        return;
    }

    char sw[sizeof(s_sw_version)];
    char hw[sizeof(s_hw_version)];
    memset(sw, 0, sizeof(sw));
    memset(hw, 0, sizeof(hw));

    memcpy(sw, payload, 30);
    sw[30] = '\0';
    memcpy(hw, payload + 30, 10);
    hw[10] = '\0';

    portENTER_CRITICAL(&s_mon_spinlock);
    memcpy(s_sw_version, sw, sizeof(s_sw_version));
    memcpy(s_hw_version, hw, sizeof(s_hw_version));
    s_has_mon_ver = true;
    portEXIT_CRITICAL(&s_mon_spinlock);
}

/**
 * @brief Потокобезопасная отправка UBX-пакета в UART с учётом статистики и опциональной записью в монитор.
 */
static int gnss_uart_write_ubx(const uint8_t *data, size_t len, bool record_event)
{
    if (data == NULL || len == 0) {
        return -1;
    }

    bool locked = false;
    if (s_tx_mutex != NULL) {
        if (xSemaphoreTake(s_tx_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
            ESP_LOGW(TAG, "GNSS TX mutex timeout");
            return -1;
        }
        locked = true;
    }

    int written = uart_write_bytes(GNSS_UART_NUM, (const char *)data, len);

    if (locked) {
        xSemaphoreGive(s_tx_mutex);
    }

    if (written > 0) {
        TickType_t now_tick = xTaskGetTickCount();
        portENTER_CRITICAL(&s_mon_spinlock);
        s_tx_bytes_total += (uint64_t)written;
        s_tx_frames_total++;
        s_last_tx_tick = now_tick;
        s_has_last_tx = true;

        if (record_event && len >= 6 &&
            data[0] == UBX_SYNC_CHAR1 && data[1] == UBX_SYNC_CHAR2) {
            uint8_t cls = data[2];
            uint8_t id = data[3];
            uint16_t plen = (uint16_t)data[4] | ((uint16_t)data[5] << 8);
            uint8_t avail = (len > 6) ? (uint8_t)((len - 6 > 16) ? 16 : (len - 6)) : 0;
            uint8_t pprev = (plen < avail) ? (uint8_t)plen : avail;
            mon_push_frame_locked(APP_GNSS_DIR_TX, cls, id, APP_GNSS_FRAME_OK,
                                  plen, (pprev > 0) ? (data + 6) : NULL, pprev, now_tick);
        }
        portEXIT_CRITICAL(&s_mon_spinlock);
    }

    return written;
}

/**
 * @brief Зондирование скорости UART GNSS-модуля.
 *
 * Устанавливает скорость UART, сбрасывает буфер приёма, отправляет UBX-MON-VER Poll
 * и ждёт ответа до 700 мс. Определяет как UBX-ответ, так и NMEA-поток (символ '$').
 *
 * @param baud              Скорость для проверки.
 * @param out_ubx_detected  Выходной флаг: true — пришёл валидный UBX-пакет,
 *                          false — только NMEA или ничего.
 * @return true если скорость определена (есть хоть какой-то сигнал от модуля).
 */
static bool app_gnss_probe_baud(uint32_t baud, bool *out_ubx_detected)
{
    ESP_LOGI(TAG, "Probing GNSS UART at %lu baud...", baud);

    if (out_ubx_detected != NULL) {
        *out_ubx_detected = false;
    }

    uart_config_t uart_config = {
        .baud_rate  = baud,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_APB,
    };
    uart_param_config(GNSS_UART_NUM, &uart_config);

    // Очищаем буфер приема UART
    uart_flush_input(GNSS_UART_NUM);

    // Формируем запрос версии UBX-MON-VER (Poll)
    uint8_t poll_cmd[16];
    size_t cmd_len = ubx_build_mon_ver_poll(poll_cmd);

    ubx_parser_init(&s_ubx_parser);
    gnss_uart_write_ubx(poll_cmd, cmd_len, false);

    uint8_t rx_buf[128];
    int rx_len = 0;
    bool nmea_detected = false;
    char nmea_prefix[8] = {0};
    size_t nmea_pos = 0;
    bool in_nmea = false;
    uint32_t total_rx_bytes = 0;
    uint32_t parse_errors = 0;
    TickType_t start_tick = xTaskGetTickCount();

    // Ожидаем ответа до 700 мс:
    // - UBX-ответ (MON-VER, PVT, ACK, любой другой валидный пакет)
    // - ИЛИ валидное NMEA-предложение ($GP/$GN/$GL/$GA/$BD ... \n) — признак NMEA-режима
    while ((xTaskGetTickCount() - start_tick) < pdMS_TO_TICKS(700)) {
        rx_len = uart_read_bytes(GNSS_UART_NUM, rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(20));
        if (rx_len > 0) {
            total_rx_bytes += (uint32_t)rx_len;
            for (int i = 0; i < rx_len; i++) {
                uint8_t b = rx_buf[i];

                if (b == '$') {
                    in_nmea = true;
                    nmea_pos = 0;
                    nmea_prefix[nmea_pos++] = '$';
                } else if (in_nmea) {
                    if (b == '\n' || b == '\r') {
                        if (nmea_pos >= 5 &&
                            (memcmp(nmea_prefix, "$GP", 3) == 0 ||
                             memcmp(nmea_prefix, "$GN", 3) == 0 ||
                             memcmp(nmea_prefix, "$GL", 3) == 0 ||
                             memcmp(nmea_prefix, "$GA", 3) == 0 ||
                             memcmp(nmea_prefix, "$BD", 3) == 0)) {
                            nmea_detected = true;
                        }
                        in_nmea = false;
                        nmea_pos = 0;
                    } else if (nmea_pos < 6) {
                        nmea_prefix[nmea_pos++] = (char)b;
                    }
                }

                ubx_parse_result_t res = ubx_parser_process_byte(&s_ubx_parser, b);
                if (res == UBX_PARSE_ERROR) {
                    parse_errors++;
                } else if (res == UBX_PARSE_GOT_MON_VER || res == UBX_PARSE_GOT_PVT ||
                    res == UBX_PARSE_GOT_ACK    || res == UBX_PARSE_GOT_OTHER) {
                    if (res == UBX_PARSE_GOT_MON_VER) {
                        save_mon_ver_if_valid(s_ubx_parser.payload, s_ubx_parser.payload_len);
                    }
                    ESP_LOGI(TAG, "UBX response detected at %lu baud!", baud);
                    if (out_ubx_detected != NULL) {
                        *out_ubx_detected = true;
                    }
                    return true;
                }
            }
        }
    }

    // Если пришёл NMEA — скорость верная, но модуль в NMEA-режиме (UBX не обнаружен)
    if (nmea_detected) {
        ESP_LOGI(TAG, "NMEA data detected at %lu baud (module in NMEA-only mode).", baud);
        return true;
    }

    ESP_LOGI(TAG, "Probe %lu baud: no valid UBX/NMEA (rx_bytes=%lu, ubx_err=%lu)",
             baud, (unsigned long)total_rx_bytes, (unsigned long)parse_errors);
    return false;
}

/**
 * @brief Перевод гражданской даты/времени UTC в Unix epoch (алгоритм Ховарда Хиннанта).
 *        Не зависит от текущего значения TZ и не использует mktime().
 */
static time_t utc_to_epoch(int year, int month, int day, int hour, int min, int sec)
{
    int y = year - (month <= 2 ? 1 : 0);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (unsigned)(month + (month > 2 ? -3 : 9)) + 2) / 5 + (unsigned)day - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return (time_t)(days * 86400LL + (int64_t)hour * 3600LL + (int64_t)min * 60LL + (int64_t)sec);
}

static void app_gnss_sync_system_time(const ubx_nav_pvt_t *pvt)
{
    static bool s_time_synced = false;
    static bool s_tz_configured = false;
    static TickType_t s_last_sync_tick = 0;

    TickType_t now_tick = xTaskGetTickCount();
    /* Первичная синхронизация и периодическая ресинхронизация раз в 1 час */
    if (s_time_synced && (now_tick - s_last_sync_tick) < pdMS_TO_TICKS(3600000)) {
        return;
    }

    if ((pvt->valid & 0x07) == 0x07 && pvt->fixType == 3 && pvt->year >= 2020) {
        if (!s_tz_configured) {
            /* В POSIX TZ знак смещения инвертирован: UTC+5 задаётся как "UTC-5" */
            char tz_str[16];
            snprintf(tz_str, sizeof(tz_str), "UTC%+d", -(int)g_app_config.timezone_offset);
            setenv("TZ", tz_str, 1);
            tzset();
            s_tz_configured = true;
        }

        struct timeval tv = {
            .tv_sec  = utc_to_epoch(pvt->year, pvt->month, pvt->day, pvt->hour, pvt->min, pvt->sec),
            .tv_usec = 0
        };
        settimeofday(&tv, NULL);
        s_time_synced = true;
        s_last_sync_tick = now_tick;
        ESP_LOGI(TAG, "System time synchronized via GNSS UTC: %04d-%02d-%02d %02d:%02d:%02d (TZ: UTC%+d)",
                 pvt->year, pvt->month, pvt->day, pvt->hour, pvt->min, pvt->sec, g_app_config.timezone_offset);
    }
}

static void app_gnss_rx_task(void *pvParameters)
{
    uint8_t rx_buf[256];
    uint32_t rx_bytes_win = 0;
    uint32_t pvt_cnt = 0;
    uint32_t dop_cnt = 0;
    uint32_t ack_cnt = 0;
    uint32_t nak_cnt = 0;
    uint32_t err_cnt = 0;
    uint32_t other_cnt = 0;
    TickType_t last_stat_tick = xTaskGetTickCount();

    ESP_LOGI(TAG, "GNSS RX task started");

    for (;;) {
        int rx_len = uart_read_bytes(GNSS_UART_NUM, rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(50));
        if (rx_len > 0) {
            TickType_t rx_now = xTaskGetTickCount();
            portENTER_CRITICAL(&s_mon_spinlock);
            s_rx_bytes_total += (uint64_t)rx_len;
            s_last_rx_tick = rx_now;
            s_has_last_rx = true;
            portEXIT_CRITICAL(&s_mon_spinlock);

            rx_bytes_win += (uint32_t)rx_len;
            for (int i = 0; i < rx_len; i++) {
                ubx_parse_result_t res = ubx_parser_process_byte(&s_ubx_parser, rx_buf[i]);

                if (res == UBX_PARSE_BUSY) {
                    continue;
                }

                TickType_t ev_now = xTaskGetTickCount();

                if (res == UBX_PARSE_GOT_PVT) {
                    pvt_cnt++;
                    uint8_t pprev = (s_ubx_parser.payload_len > 16) ? 16 : (uint8_t)s_ubx_parser.payload_len;
                    portENTER_CRITICAL(&s_mon_spinlock);
                    s_rx_frames_total++;
                    s_pvt_cnt++;
                    mon_push_frame_locked(APP_GNSS_DIR_RX, s_ubx_parser.msg_class, s_ubx_parser.msg_id,
                                          APP_GNSS_FRAME_OK, s_ubx_parser.payload_len,
                                          s_ubx_parser.payload, pprev, ev_now);
                    portEXIT_CRITICAL(&s_mon_spinlock);

                    xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);

                    memcpy(&s_latest_pvt, &s_ubx_parser.last_pvt, sizeof(ubx_nav_pvt_t));
                    s_has_pvt = true;
                    s_last_pvt_tick = ev_now;

                    bool current_fix = (s_latest_pvt.fixType == 3 && (s_latest_pvt.flags & 0x01));
                    bool fix_changed = (current_fix != s_prev_fix_state);
                    if (fix_changed) {
                        s_prev_fix_state = current_fix;
                    }

                    app_gnss_sync_system_time(&s_latest_pvt);
                    xSemaphoreGive(s_pvt_mutex);

                    if (fix_changed) {
                        if (current_fix) {
                            ESP_LOGI(TAG, "GNSS 3D Fix ACQUIRED!");
                        } else {
                            ESP_LOGW(TAG, "GNSS 3D Fix LOST!");
                        }
                    }

                } else if (res == UBX_PARSE_GOT_DOP) {
                    dop_cnt++;
                    uint8_t pprev = (s_ubx_parser.payload_len > 16) ? 16 : (uint8_t)s_ubx_parser.payload_len;
                    portENTER_CRITICAL(&s_mon_spinlock);
                    s_rx_frames_total++;
                    s_dop_cnt++;
                    mon_push_frame_locked(APP_GNSS_DIR_RX, s_ubx_parser.msg_class, s_ubx_parser.msg_id,
                                          APP_GNSS_FRAME_OK, s_ubx_parser.payload_len,
                                          s_ubx_parser.payload, pprev, ev_now);
                    portEXIT_CRITICAL(&s_mon_spinlock);

                    // Сохраняем DOP данные под тем же мьютексом (iTOW связывает их с PVT)
                    xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);
                    memcpy(&s_latest_dop, &s_ubx_parser.last_dop, sizeof(ubx_nav_dop_t));
                    s_has_dop = true;
                    xSemaphoreGive(s_pvt_mutex);
                } else if (res == UBX_PARSE_GOT_ACK) {
                    ack_cnt++;
                    uint8_t ack_prev[2] = { s_ubx_parser.last_ack.clsID, s_ubx_parser.last_ack.msgID };
                    portENTER_CRITICAL(&s_mon_spinlock);
                    s_rx_frames_total++;
                    s_ack_cnt++;
                    mon_push_frame_locked(APP_GNSS_DIR_RX, s_ubx_parser.msg_class, s_ubx_parser.msg_id,
                                          APP_GNSS_FRAME_ACK, s_ubx_parser.payload_len,
                                          ack_prev, sizeof(ack_prev), ev_now);
                    portEXIT_CRITICAL(&s_mon_spinlock);

                    ESP_LOGI(TAG, "UBX ACK: cls=0x%02X id=0x%02X",
                             s_ubx_parser.last_ack.clsID, s_ubx_parser.last_ack.msgID);
                } else if (res == UBX_PARSE_GOT_NAK) {
                    nak_cnt++;
                    uint8_t nak_prev[2] = { s_ubx_parser.last_ack.clsID, s_ubx_parser.last_ack.msgID };
                    portENTER_CRITICAL(&s_mon_spinlock);
                    s_rx_frames_total++;
                    s_nak_cnt++;
                    mon_push_frame_locked(APP_GNSS_DIR_RX, s_ubx_parser.msg_class, s_ubx_parser.msg_id,
                                          APP_GNSS_FRAME_NAK, s_ubx_parser.payload_len,
                                          nak_prev, sizeof(nak_prev), ev_now);
                    portEXIT_CRITICAL(&s_mon_spinlock);

                    ESP_LOGW(TAG, "UBX NAK: cls=0x%02X id=0x%02X",
                             s_ubx_parser.last_ack.clsID, s_ubx_parser.last_ack.msgID);
                } else if (res == UBX_PARSE_ERROR) {
                    err_cnt++;
                    portENTER_CRITICAL(&s_mon_spinlock);
                    s_err_cnt++;
                    /* Ограничиваем частоту записи ошибок в кольцо (не чаще 1 раза в 1000 мс) */
                    if (!s_has_err_log || (ev_now - s_last_err_log_tick) >= pdMS_TO_TICKS(1000)) {
                        s_last_err_log_tick = ev_now;
                        s_has_err_log = true;
                        mon_push_frame_locked(APP_GNSS_DIR_RX, s_ubx_parser.msg_class, s_ubx_parser.msg_id,
                                              APP_GNSS_FRAME_ERR, s_ubx_parser.payload_len,
                                              NULL, 0, ev_now);
                    }
                    portEXIT_CRITICAL(&s_mon_spinlock);
                } else if (res == UBX_PARSE_GOT_MON_VER) {
                    other_cnt++;
                    save_mon_ver_if_valid(s_ubx_parser.payload, s_ubx_parser.payload_len);
                    uint8_t pprev = (s_ubx_parser.payload_len > 16) ? 16 : (uint8_t)s_ubx_parser.payload_len;
                    portENTER_CRITICAL(&s_mon_spinlock);
                    s_rx_frames_total++;
                    s_mon_ver_cnt++;
                    mon_push_frame_locked(APP_GNSS_DIR_RX, s_ubx_parser.msg_class, s_ubx_parser.msg_id,
                                          APP_GNSS_FRAME_OK, s_ubx_parser.payload_len,
                                          s_ubx_parser.payload, pprev, ev_now);
                    portEXIT_CRITICAL(&s_mon_spinlock);
                } else if (res == UBX_PARSE_GOT_OTHER) {
                    other_cnt++;
                    uint8_t pprev = (s_ubx_parser.payload_len > 16) ? 16 : (uint8_t)s_ubx_parser.payload_len;
                    portENTER_CRITICAL(&s_mon_spinlock);
                    s_rx_frames_total++;
                    s_other_cnt++;
                    mon_push_frame_locked(APP_GNSS_DIR_RX, s_ubx_parser.msg_class, s_ubx_parser.msg_id,
                                          APP_GNSS_FRAME_OK, s_ubx_parser.payload_len,
                                          s_ubx_parser.payload, pprev, ev_now);
                    portEXIT_CRITICAL(&s_mon_spinlock);
                }
            }
        }

        TickType_t now_tick = xTaskGetTickCount();
        if ((now_tick - last_stat_tick) >= pdMS_TO_TICKS(30000)) {
            last_stat_tick = now_tick;
            if (pvt_cnt > 0) {
                ubx_nav_pvt_t snap;
                bool has_snap = false;
                xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);
                if (s_has_pvt) {
                    memcpy(&snap, &s_latest_pvt, sizeof(ubx_nav_pvt_t));
                    has_snap = true;
                }
                xSemaphoreGive(s_pvt_mutex);

                if (has_snap) {
                    ESP_LOGI(TAG, "GNSS 30s: pvt=%lu dop=%lu ack=%lu nak=%lu err=%lu | fixType=%u flags=0x%02X(fixOK=%u) valid=0x%02X numSV=%u pDOP=%.2f hAcc=%.2fm utc=%04u-%02u-%02u %02u:%02u:%02u",
                             (unsigned long)pvt_cnt, (unsigned long)dop_cnt,
                             (unsigned long)ack_cnt, (unsigned long)nak_cnt, (unsigned long)err_cnt,
                             snap.fixType, snap.flags, (snap.flags & 0x01), snap.valid,
                             snap.numSV, snap.pDOP * 0.01, snap.hAcc * 1e-3,
                             snap.year, snap.month, snap.day, snap.hour, snap.min, snap.sec);
                }
            } else {
                ESP_LOGW(TAG, "GNSS 30s: NO NAV-PVT (rx_bytes=%lu, err=%lu, other=%lu, ack=%lu, nak=%lu)",
                         (unsigned long)rx_bytes_win, (unsigned long)err_cnt,
                         (unsigned long)other_cnt, (unsigned long)ack_cnt, (unsigned long)nak_cnt);
            }
            rx_bytes_win = 0;
            pvt_cnt = 0;
            dop_cnt = 0;
            ack_cnt = 0;
            nak_cnt = 0;
            err_cnt = 0;
            other_cnt = 0;
        }
    }
}

esp_err_t app_gnss_init(void)
{
    ESP_LOGI(TAG, "Initializing GNSS UART driver...");

    s_pvt_mutex = xSemaphoreCreateMutex();
    if (s_pvt_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create GNSS PVT mutex!");
        return ESP_ERR_NO_MEM;
    }

    if (s_tx_mutex == NULL) {
        s_tx_mutex = xSemaphoreCreateMutex();
        if (s_tx_mutex == NULL) {
            ESP_LOGE(TAG, "Failed to create GNSS TX mutex!");
            return ESP_ERR_NO_MEM;
        }
    }

    uart_config_t default_uart_cfg = {
        .baud_rate  = GNSS_TARGET_BAUD,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_APB,
    };

    esp_err_t err = uart_driver_install(GNSS_UART_NUM, 1024 * 2, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART driver install failed: %s", esp_err_to_name(err));
        return err;
    }

    uart_param_config(GNSS_UART_NUM, &default_uart_cfg);
    uart_set_pin(GNSS_UART_NUM, GNSS_TX_GPIO_PIN, GNSS_RX_GPIO_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    // 1. Поиск текущей скорости UART модуля GNSS
    uint32_t detected_baud  = 0;
    bool     ubx_detected   = false;

    for (size_t i = 0; i < NUM_BAUD_RATES; i++) {
        if (app_gnss_probe_baud(s_baud_rates[i], &ubx_detected)) {
            detected_baud = s_baud_rates[i];
            break;
        }
    }

    if (detected_baud == 0) {
        ESP_LOGE(TAG, "Could not detect GNSS UART baudrate!");
        return ESP_ERR_NOT_FOUND;
    }

    portENTER_CRITICAL(&s_mon_spinlock);
    s_current_baud = detected_baud;
    s_ubx_mode = ubx_detected;
    portEXIT_CRITICAL(&s_mon_spinlock);

    // 2. Переключение скорости и/или вывода в UBX-режим через CFG-PRT.
    //
    // CFG-PRT отправляется ВСЕГДА в двух случаях:
    //   а) Скорость модуля отличается от целевой (115200) — меняем скорость + режим
    //   б) Скорость совпадает, но модуль ответил NMEA (не UBX) — переводим в UBX out-only
    //
    // Это гарантирует единую конфигурацию независимо от начального состояния модуля.
    if (detected_baud != GNSS_TARGET_BAUD) {
        ESP_LOGW(TAG, "GNSS is at %lu baud. Switching to %d baud with UBX output...",
                 detected_baud, GNSS_TARGET_BAUD);

        uint8_t cfg_prt_cmd[32];
        size_t  prt_len = ubx_build_cfg_prt_baud(cfg_prt_cmd, GNSS_TARGET_BAUD);
        gnss_uart_write_ubx(cfg_prt_cmd, prt_len, true);
        vTaskDelay(pdMS_TO_TICKS(100));

        // Переключаем скорость на стороне ESP32
        uart_set_baudrate(GNSS_UART_NUM, GNSS_TARGET_BAUD);
        vTaskDelay(pdMS_TO_TICKS(100));

        // Верификация: проверяем наличие именно UBX-ответа на новой скорости
        if (!app_gnss_probe_baud(GNSS_TARGET_BAUD, &ubx_detected) || !ubx_detected) {
            ESP_LOGE(TAG, "Failed to verify UBX connection at %d baud!", GNSS_TARGET_BAUD);
            return ESP_ERR_INVALID_RESPONSE;
        }
        portENTER_CRITICAL(&s_mon_spinlock);
        s_current_baud = GNSS_TARGET_BAUD;
        s_ubx_mode = true;
        portEXIT_CRITICAL(&s_mon_spinlock);
        ESP_LOGI(TAG, "GNSS UART baudrate successfully switched to %d!", GNSS_TARGET_BAUD);

    } else if (!ubx_detected) {
        // Модуль уже на 115200, но выводит NMEA — переключаем в UBX out-only режим
        ESP_LOGW(TAG, "GNSS at target baud but in NMEA mode. Switching to UBX output...");

        uint8_t cfg_prt_cmd[32];
        size_t  prt_len = ubx_build_cfg_prt_baud(cfg_prt_cmd, GNSS_TARGET_BAUD);
        gnss_uart_write_ubx(cfg_prt_cmd, prt_len, true);
        vTaskDelay(pdMS_TO_TICKS(150));

        // Повторная верификация: ожидаем UBX-ответ
        if (!app_gnss_probe_baud(GNSS_TARGET_BAUD, &ubx_detected) || !ubx_detected) {
            ESP_LOGE(TAG, "Failed to switch GNSS to UBX output mode!");
            return ESP_ERR_INVALID_RESPONSE;
        }
        portENTER_CRITICAL(&s_mon_spinlock);
        s_current_baud = GNSS_TARGET_BAUD;
        s_ubx_mode = true;
        portEXIT_CRITICAL(&s_mon_spinlock);
        ESP_LOGI(TAG, "GNSS successfully switched to UBX output mode.");

    } else {
        ESP_LOGI(TAG, "GNSS is at %d baud with UBX output. No reconfiguration needed.", GNSS_TARGET_BAUD);
    }

    // 3. Активация сообщений NAV-PVT и NAV-DOP через CFG-MSG.
    //
    // После перевода в UBX-режим модуль не отправляет навигационные сообщения
    // автоматически. Необходимо явно включить каждое нужное сообщение.
    uint8_t cfg_msg_cmd[16];
    size_t  msg_len;

    // Включаем NAV-PVT (0x01/0x07) — основной источник координат, времени и скорости
    msg_len = ubx_build_cfg_msg(cfg_msg_cmd, UBX_CLASS_NAV, UBX_NAV_PVT, 1);
    gnss_uart_write_ubx(cfg_msg_cmd, msg_len, true);
    ESP_LOGI(TAG, "Sent UBX-CFG-MSG: enable NAV-PVT (rate=1)");
    vTaskDelay(pdMS_TO_TICKS(50));

    // Включаем NAV-DOP (0x01/0x04) — коэффициенты точности (hDOP, vDOP, pDOP и др.)
    msg_len = ubx_build_cfg_msg(cfg_msg_cmd, UBX_CLASS_NAV, UBX_NAV_DOP, 1);
    gnss_uart_write_ubx(cfg_msg_cmd, msg_len, true);
    ESP_LOGI(TAG, "Sent UBX-CFG-MSG: enable NAV-DOP (rate=1)");
    vTaskDelay(pdMS_TO_TICKS(50));

    // 4. Конфигурация параметров навигации (маски PDOP/PACC, если заданы в конфиге)
    if (g_app_config.pdop_mask > 0 || g_app_config.pacc_mask > 0) {
        uint8_t cfg_nav5_cmd[48];
        size_t  nav5_len = ubx_build_cfg_nav5(cfg_nav5_cmd, g_app_config.pdop_mask, g_app_config.pacc_mask);
        gnss_uart_write_ubx(cfg_nav5_cmd, nav5_len, true);
        uint16_t pdop_pkt = (uint16_t)cfg_nav5_cmd[6 + 14] | ((uint16_t)cfg_nav5_cmd[6 + 15] << 8);
        uint16_t pacc_pkt = (uint16_t)cfg_nav5_cmd[6 + 18] | ((uint16_t)cfg_nav5_cmd[6 + 19] << 8);
        ESP_LOGI(TAG, "Sent UBX-CFG-NAV5: cfg(pdop=%u, pacc=%u) -> applyMask=0x%02X%02X, pDop=%u, pAcc=%u",
                 (unsigned)g_app_config.pdop_mask, (unsigned)g_app_config.pacc_mask,
                 cfg_nav5_cmd[6 + 1], cfg_nav5_cmd[6 + 0],
                 (unsigned)pdop_pkt, (unsigned)pacc_pkt);
        vTaskDelay(pdMS_TO_TICKS(50));
    } else {
        ESP_LOGI(TAG, "UBX-CFG-NAV5 skipped (pdop_mask=0, pacc_mask=0)");
    }

    // 5. Установка частоты навигационных решений: 1 Гц (1000 мс)
    uint8_t cfg_rate_cmd[16];
    size_t  rate_len = ubx_build_cfg_rate(cfg_rate_cmd, 1000);
    gnss_uart_write_ubx(cfg_rate_cmd, rate_len, true);
    ESP_LOGI(TAG, "Sent UBX-CFG-RATE: 1000 ms (1 Hz)");
    vTaskDelay(pdMS_TO_TICKS(50));

    // 6. Сброс парсера перед запуском задачи приёма — исключаем «грязное» состояние FSM
    ubx_parser_init(&s_ubx_parser);

    // 7. Запуск задачи постоянного приёма данных GNSS на ядре 1
    if (xTaskCreatePinnedToCore(app_gnss_rx_task, "gnss_rx_task", 4096, NULL, 5, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create GNSS RX task!");
        return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_mon_spinlock);
    s_gnss_initialized = true;
    portEXIT_CRITICAL(&s_mon_spinlock);

    ESP_LOGI(TAG, "GNSS initialization complete. Waiting for fix...");
    return ESP_OK;
}

bool app_gnss_get_latest_pvt(ubx_nav_pvt_t *pvt)
{
    if (pvt == NULL || s_pvt_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);
    if (!s_has_pvt) {
        xSemaphoreGive(s_pvt_mutex);
        return false;
    }
    memcpy(pvt, &s_latest_pvt, sizeof(ubx_nav_pvt_t));
    xSemaphoreGive(s_pvt_mutex);
    return true;
}

bool app_gnss_get_valid_pvt(ubx_nav_pvt_t *pvt, uint32_t max_age_ms)
{
    if (pvt == NULL || s_pvt_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);
    if (!s_has_pvt) {
        xSemaphoreGive(s_pvt_mutex);
        return false;
    }

    TickType_t age_ticks = xTaskGetTickCount() - s_last_pvt_tick;
    bool fresh = (max_age_ms == 0) || (age_ticks <= pdMS_TO_TICKS(max_age_ms));
    bool fix_ok = (s_latest_pvt.fixType == 3 && (s_latest_pvt.flags & 0x01));

    if (!fresh || !fix_ok) {
        xSemaphoreGive(s_pvt_mutex);
        return false;
    }

    memcpy(pvt, &s_latest_pvt, sizeof(ubx_nav_pvt_t));
    xSemaphoreGive(s_pvt_mutex);
    return true;
}

bool app_gnss_get_latest_dop(ubx_nav_dop_t *dop)
{
    if (dop == NULL || s_pvt_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);
    if (!s_has_dop) {
        xSemaphoreGive(s_pvt_mutex);
        return false;
    }
    memcpy(dop, &s_latest_dop, sizeof(ubx_nav_dop_t));
    xSemaphoreGive(s_pvt_mutex);
    return true;
}

bool app_gnss_is_fix_valid(void)
{
    if (s_pvt_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);
    if (!s_has_pvt) {
        xSemaphoreGive(s_pvt_mutex);
        return false;
    }
    bool valid = (s_latest_pvt.fixType == 3 && (s_latest_pvt.flags & 0x01));
    xSemaphoreGive(s_pvt_mutex);
    return valid;
}

void app_gnss_get_stats(app_gnss_stats_t *out)
{
    if (out == NULL) {
        return;
    }

    memset(out, 0, sizeof(*out));
    TickType_t now_tick = xTaskGetTickCount();

    portENTER_CRITICAL(&s_mon_spinlock);
    out->baudrate = s_current_baud;
    out->ubx_mode = s_ubx_mode;
    out->initialized = s_gnss_initialized;
    out->rx_bytes_total = s_rx_bytes_total;
    out->tx_bytes_total = s_tx_bytes_total;
    out->rx_frames_total = s_rx_frames_total;
    out->tx_frames_total = s_tx_frames_total;
    out->pvt_cnt = s_pvt_cnt;
    out->dop_cnt = s_dop_cnt;
    out->ack_cnt = s_ack_cnt;
    out->nak_cnt = s_nak_cnt;
    out->mon_ver_cnt = s_mon_ver_cnt;
    out->other_cnt = s_other_cnt;
    out->err_cnt = s_err_cnt;
    out->has_last_rx = s_has_last_rx;
    out->last_rx_age_ms = s_has_last_rx ? ticks_to_ms_u32(now_tick - s_last_rx_tick) : 0;
    out->has_last_tx = s_has_last_tx;
    out->last_tx_age_ms = s_has_last_tx ? ticks_to_ms_u32(now_tick - s_last_tx_tick) : 0;
    out->has_mon_ver = s_has_mon_ver;
    memcpy(out->sw_version, s_sw_version, sizeof(out->sw_version));
    memcpy(out->hw_version, s_hw_version, sizeof(out->hw_version));
    out->latest_seq = s_mon_seq;
    out->dropped_before_seq = (s_mon_count > 0) ? (s_mon_seq - (uint32_t)s_mon_count) : s_mon_seq;
    portEXIT_CRITICAL(&s_mon_spinlock);

    /* Возраст PVT читаем отдельно под s_pvt_mutex (без вложения мьютекса в spinlock) */
    if (s_pvt_mutex != NULL) {
        xSemaphoreTake(s_pvt_mutex, portMAX_DELAY);
        out->has_last_pvt = s_has_pvt;
        out->last_pvt_age_ms = s_has_pvt ? ticks_to_ms_u32(now_tick - s_last_pvt_tick) : 0;
        xSemaphoreGive(s_pvt_mutex);
    }
}

size_t app_gnss_get_monitor_frames(uint32_t since_seq, int dir_filter,
                                   app_gnss_frame_event_t *out_frames, size_t max_frames,
                                   uint32_t *out_latest_seq, uint32_t *out_dropped_before)
{
    size_t copied = 0;

    portENTER_CRITICAL(&s_mon_spinlock);
    uint32_t latest_seq = s_mon_seq;
    uint32_t oldest_seq = (s_mon_count > 0) ? (s_mon_seq - (uint32_t)s_mon_count + 1U) : (s_mon_seq + 1U);
    uint32_t dropped_before = (since_seq > 0 && since_seq < UINT32_MAX && oldest_seq > since_seq + 1U)
                                  ? (oldest_seq - 1U)
                                  : 0;

    if (out_frames != NULL && max_frames > 0 && s_mon_count > 0) {
        size_t start_idx = (s_mon_write_idx + APP_GNSS_MONITOR_RING_CAP - s_mon_count) % APP_GNSS_MONITOR_RING_CAP;
        for (size_t i = 0; i < s_mon_count && copied < max_frames; i++) {
            size_t idx = (start_idx + i) % APP_GNSS_MONITOR_RING_CAP;
            const app_gnss_frame_event_t *ev = &s_mon_ring[idx];
            if (ev->seq <= since_seq) {
                continue;
            }
            if (dir_filter >= 0 && ev->dir != (uint8_t)dir_filter) {
                continue;
            }
            out_frames[copied++] = *ev;
        }
    }
    portEXIT_CRITICAL(&s_mon_spinlock);

    if (out_latest_seq != NULL) {
        *out_latest_seq = latest_seq;
    }
    if (out_dropped_before != NULL) {
        *out_dropped_before = dropped_before;
    }

    return copied;
}

void app_gnss_clear_monitor(void)
{
    portENTER_CRITICAL(&s_mon_spinlock);
    s_mon_write_idx = 0;
    s_mon_count = 0;
    /* s_mon_seq не сбрасываем, чтобы внешние клиенты с since_seq не теряли монотонность */
    portEXIT_CRITICAL(&s_mon_spinlock);
}

esp_err_t app_gnss_poll_ubx(uint8_t msg_class, uint8_t msg_id)
{
    /* Разрешены только безопасные read-only Poll-запросы */
    bool allowed = (msg_class == UBX_CLASS_MON && msg_id == UBX_MON_VER) ||
                   (msg_class == UBX_CLASS_NAV && msg_id == UBX_NAV_PVT) ||
                   (msg_class == UBX_CLASS_NAV && msg_id == UBX_NAV_DOP);
    if (!allowed) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_mon_spinlock);
    bool initialized = s_gnss_initialized;
    portEXIT_CRITICAL(&s_mon_spinlock);

    if (!initialized || s_tx_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t frame[8] = {
        UBX_SYNC_CHAR1,
        UBX_SYNC_CHAR2,
        msg_class,
        msg_id,
        0x00,
        0x00,
        0x00,
        0x00
    };
    ubx_calc_checksum(&frame[2], 4, &frame[6], &frame[7]);

    int written = gnss_uart_write_ubx(frame, sizeof(frame), true);
    return (written == (int)sizeof(frame)) ? ESP_OK : ESP_FAIL;
}
