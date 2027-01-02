/**
 * @file app_wigle.c
 * @brief Реализация фонового сканирования WiFi и форматирования Wigle CSV v1.4.
 */

#include "app_wigle.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "app_sdcard.h"
#include "app_gnss.h"
#include "app_config.h"
#include "app_buzzer.h"
#include "app_wifi.h"

static const char *TAG = "WIGLE";

static FILE *s_current_wifi_file = NULL;
static char s_current_wifi_path[256] = {0};
static volatile bool s_wigle_shutdown = false;

static SemaphoreHandle_t s_wigle_stats_mutex = NULL;
static app_wigle_stats_t s_wigle_stats = {
    .state = WIGLE_SCAN_ACTIVE,
    .current_file_size_bytes = -1
};

/** Счётчик записанных строк данных CSV для периодического fsync */
static uint32_t s_csv_lines_written = 0;

/**
 * @brief Возвращает базовое имя файла из пути (часть после последнего '/').
 */
static const char *wigle_basename(const char *path)
{
    if (path == NULL) {
        return "";
    }
    const char *base = strrchr(path, '/');
    return (base != NULL) ? (base + 1) : path;
}

/**
 * @brief Сбрасывает поля активного CSV-файла в статистике (не захватывая g_sd_mutex).
 */
static void wigle_stats_set_closed(bool inc_rotation)
{
    if (s_wigle_stats_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
    s_wigle_stats.active_file_open = false;
    s_wigle_stats.active_file[0] = '\0';
    s_wigle_stats.current_file_lines = 0;
    s_wigle_stats.current_file_size_bytes = -1;
    if (inc_rotation) {
        s_wigle_stats.rotations++;
    }
    xSemaphoreGive(s_wigle_stats_mutex);
}

/** Интервал вызова fsync (каждые N строк данных) */
#define CSV_FSYNC_INTERVAL    64
#define CSV_REPAIR_CHUNK_SIZE 1024
#define CSV_MAX_AP_RECORDS    128

/* Минимальная длина корректной строки данных CSV (приблизительно) */
#define CSV_MIN_LINE_LEN 40
/* Ожидаемое количество полей в строке данных Wigle CSV v1.4 */
#define CSV_FIELD_COUNT  11

static const char *app_wigle_auth_to_str(wifi_auth_mode_t auth)
{
    switch (auth) {
    case WIFI_AUTH_OPEN:            return "[Open]";
    case WIFI_AUTH_WEP:             return "[WEP][ESS]";
    case WIFI_AUTH_WPA_PSK:         return "[WPA-PSK-CCMP+TKIP][ESS]";
    case WIFI_AUTH_WPA2_PSK:        return "[WPA2-PSK-CCMP+TKIP][ESS]";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "[WPA-PSK-CCMP+TKIP][WPA2-PSK-CCMP+TKIP][ESS]";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "[WPA2-ENTERPRISE-CCMP+TKIP][ESS]";
    case WIFI_AUTH_WPA3_PSK:        return "[WPA3-PSK][ESS]";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "[WPA2+WPA3-PSK][ESS]";
    default:                        return "[UNKNOWN]";
    }
}

/**
 * @brief Санитизация SSID перед записью в CSV: замена разделителей и управляющих символов на пробел.
 */
static void sanitize_csv_ssid(const uint8_t *src_ssid, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }

    size_t max_len = (dst_size - 1 < 32) ? (dst_size - 1) : 32;
    size_t i = 0;
    for (; i < max_len && src_ssid[i] != '\0'; i++) {
        uint8_t c = src_ssid[i];
        if (c == ',' || c == '\r' || c == '\n' || c == '"' || c < 0x20 || c == 0x7F) {
            dst[i] = ' ';
        } else {
            dst[i] = (char)c;
        }
    }
    dst[i] = '\0';
}

/**
 * @brief Закрывает активный CSV-файл под защитой g_sd_mutex с fflush и fsync.
 */
static void close_active_wifi_locked(void)
{
    if (s_current_wifi_file == NULL) {
        return;
    }

    if (fflush(s_current_wifi_file) != 0) {
        ESP_LOGW(TAG, "CSV fflush failed on close: errno=%d", errno);
    }
    int fd = fileno(s_current_wifi_file);
    if (fd >= 0 && fsync(fd) != 0) {
        ESP_LOGW(TAG, "CSV fsync failed on close: errno=%d", errno);
    }
    if (fclose(s_current_wifi_file) != 0) {
        ESP_LOGW(TAG, "CSV fclose failed: errno=%d", errno);
    }

    s_current_wifi_file = NULL;
    s_csv_lines_written = 0;
    wigle_stats_set_closed(false);
}

void app_wigle_shutdown(void)
{
    s_wigle_shutdown = true;

    if (g_sd_mutex != NULL) {
        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        close_active_wifi_locked();
        s_current_wifi_path[0] = '\0';
        xSemaphoreGive(g_sd_mutex);
    }
}

/**
 * @brief Подсчитывает количество запятых в строке.
 */
static int count_commas(const char *line, size_t len)
{
    int count = 0;
    for (size_t i = 0; i < len; i++) {
        if (line[i] == ',') {
            count++;
        }
    }
    return count;
}

/**
 * @brief Блочный обратный поиск символа '\n' строго до позиции end_pos.
 */
static long find_prev_newline(FILE *f, char *chunk, size_t chunk_size, long end_pos)
{
    long block_end = end_pos;
    while (block_end > 0) {
        long block_start = (block_end > (long)chunk_size)
                               ? (block_end - (long)chunk_size)
                               : 0;
        size_t to_read = (size_t)(block_end - block_start);
        if (fseek(f, block_start, SEEK_SET) != 0) {
            return -1;
        }
        size_t rd = fread(chunk, 1, to_read, f);
        if (rd == 0) {
            return -1;
        }
        for (long i = (long)rd - 1; i >= 0; i--) {
            if (chunk[i] == '\n') {
                return block_start + i;
            }
        }
        block_end = block_start;
    }
    return -1;
}

/**
 * @brief Проверяет и восстанавливает последнюю строку Wigle CSV файла.
 *        Блочный поиск с конца; ftruncate вызывается один раз после поиска валидной строки.
 *        Должна вызываться под мьютексом g_sd_mutex.
 */
esp_err_t app_wigle_repair_csv(const char *filepath)
{
    if (filepath == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    FILE *f = fopen(filepath, "r+b");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open CSV for repair: %s (errno=%d)", filepath, errno);
        return ESP_ERR_NOT_FOUND;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return ESP_FAIL;
    }
    long size = ftell(f);
    if (size <= 0) {
        fclose(f);
        return ESP_OK;
    }

    char *chunk = (char *)malloc(CSV_REPAIR_CHUNK_SIZE);
    if (chunk == NULL) {
        ESP_LOGE(TAG, "Failed to allocate CSV repair chunk buffer");
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    int fd = fileno(f);
    long max_iter = size / CSV_MIN_LINE_LEN + 2;
    long search_pos = size;
    long valid_end = -1;
    char line_buf[512];

    for (long iter = 0; iter < max_iter && search_pos > 0; iter++) {
        long nl_pos = find_prev_newline(f, chunk, CSV_REPAIR_CHUNK_SIZE, search_pos);
        if (nl_pos < 0) {
            break;
        }

        long prev_nl = find_prev_newline(f, chunk, CSV_REPAIR_CHUNK_SIZE, nl_pos);
        long line_start = prev_nl + 1;
        long line_len = nl_pos - line_start;

        if (line_len > 0 && line_len < (long)(sizeof(line_buf) - 1)) {
            if (fseek(f, line_start, SEEK_SET) == 0) {
                size_t rd = fread(line_buf, 1, (size_t)line_len, f);
                line_buf[rd] = '\0';

                /* Убираем возможный \r в конце CRLF-строки */
                if (rd > 0 && line_buf[rd - 1] == '\r') {
                    line_buf[rd - 1] = '\0';
                    rd--;
                }

                if (strncmp(line_buf, "WigleWifi", 9) == 0 ||
                    strncmp(line_buf, "MAC,", 4) == 0) {
                    ESP_LOGI(TAG, "CSV '%s' contains only header lines, OK", filepath);
                    valid_end = nl_pos + 1;
                    break;
                }

                int commas = count_commas(line_buf, rd);
                if (commas == CSV_FIELD_COUNT - 1) {
                    ESP_LOGI(TAG, "CSV '%s' last valid line ends at %ld (%d fields)",
                             filepath, nl_pos + 1, CSV_FIELD_COUNT);
                    valid_end = nl_pos + 1;
                    break;
                }
            }
        }

        search_pos = nl_pos;
    }

    free(chunk);

    if (valid_end <= 0) {
        fclose(f);
        ESP_LOGW(TAG, "CSV '%s': no valid data line found after repair attempts", filepath);
        return ESP_FAIL;
    }

    if (valid_end < size) {
        fflush(f);
        if (fd < 0 || ftruncate(fd, valid_end) != 0) {
            ESP_LOGE(TAG, "ftruncate('%s', %ld) failed: errno=%d", filepath, valid_end, errno);
            fclose(f);
            return ESP_FAIL;
        }
        fflush(f);
        ESP_LOGW(TAG, "Truncated CSV '%s' to byte %ld (was %ld)", filepath, valid_end, size);
    }

    if (fd >= 0 && fsync(fd) != 0) {
        ESP_LOGW(TAG, "fsync failed during CSV repair '%s': errno=%d", filepath, errno);
    }
    fclose(f);
    return ESP_OK;
}

static const char *scan_state_to_str(wigle_scan_state_t st)
{
    switch (st) {
    case WIGLE_SCAN_ACTIVE:  return "ACTIVE";
    case WIGLE_SCAN_PAUSED:  return "PAUSED";
    case WIGLE_SCAN_BACKOFF: return "BACKOFF";
    default:                 return "UNKNOWN";
    }
}

static void app_wigle_task(void *pvParameters)
{
    ubx_nav_pvt_t pvt;
    wigle_scan_state_t state = WIGLE_SCAN_ACTIVE;
    int ap_found_count = 0;
    int ap_lost_count = 0;
    const int THRESHOLD = 3;
    uint32_t cycle_count = 0;
    uint16_t last_ap_count = 0;
    bool last_target_seen = false;
    bool last_fix_ok = false;
    uint32_t total_lines_in_file = 0;
    uint32_t no_fix_skips = 0;
    long last_file_size = -1;
    TickType_t last_scan_err_tick = 0;
    bool scan_err_logged = false;

    ESP_LOGI(TAG, "Wigle task started (target='%s', limit=%lu B)",
             g_app_config.wifi_ssid, (unsigned long)g_app_config.filesize_limit);

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000)); /* Сканирование раз в 5 секунд */
        cycle_count++;
        if (s_wigle_stats_mutex != NULL) {
            xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
            s_wigle_stats.scan_cycles = cycle_count;
            xSemaphoreGive(s_wigle_stats_mutex);
        }

        if ((cycle_count % 12) == 0) {
            const char *active_name = (s_current_wifi_file != NULL) ? s_current_wifi_path : "none";
            ESP_LOGI(TAG, "Wigle 60s: state=%s, last_aps=%u, target_seen=%d, fix_ok=%d, file='%s', lines=%lu, size=%ld B, no_fix=%lu",
                     scan_state_to_str(state), (unsigned)last_ap_count,
                     last_target_seen, last_fix_ok, active_name,
                     (unsigned long)total_lines_in_file, last_file_size,
                     (unsigned long)no_fix_skips);
            no_fix_skips = 0;
        }

        if (s_wigle_shutdown) {
            continue;
        }

        EventBits_t bits = xEventGroupGetBits(g_network_event_group);
        bool wifi_locked = (bits & BIT_WIFI_FAILED) != 0;

        if (state == WIGLE_SCAN_PAUSED) {
            if (wifi_locked) {
                ESP_LOGW(TAG, "FSM: PAUSED -> BACKOFF (BIT_WIFI_FAILED set)");
                state = WIGLE_SCAN_BACKOFF;
                ap_lost_count = 0;
                if (s_wigle_stats_mutex != NULL) {
                    xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                    s_wigle_stats.state = state;
                    xSemaphoreGive(s_wigle_stats_mutex);
                }
            }
            if (state == WIGLE_SCAN_PAUSED) {
                continue; // Полная пауза сканирования
            }
        }

        /* Запуск сканирования эфира */
        wifi_scan_config_t scan_config = {
            .ssid = NULL,
            .bssid = NULL,
            .channel = 0,
            .show_hidden = true,
            .scan_type = WIFI_SCAN_TYPE_ACTIVE,
            .scan_time = {
                .active = { .min = 100, .max = 300 }
            }
        };

        esp_err_t scan_err = esp_wifi_scan_start(&scan_config, true);
        if (scan_err != ESP_OK) {
            TickType_t now = xTaskGetTickCount();
            if (!scan_err_logged || (now - last_scan_err_tick) >= pdMS_TO_TICKS(60000)) {
                scan_err_logged = true;
                last_scan_err_tick = now;
                ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(scan_err));
            }
            continue;
        }
        scan_err_logged = false;

        uint16_t ap_count = 0;
        esp_wifi_scan_get_ap_num(&ap_count);
        if (ap_count > CSV_MAX_AP_RECORDS) {
            ap_count = CSV_MAX_AP_RECORDS;
        }
        last_ap_count = ap_count;
        if (s_wigle_stats_mutex != NULL) {
            xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
            s_wigle_stats.last_ap_count = ap_count;
            xSemaphoreGive(s_wigle_stats_mutex);
        }
        bool target_ap_found = false;

        wifi_ap_record_t *ap_records = NULL;
        if (ap_count > 0) {
            ap_records = (wifi_ap_record_t *)malloc(sizeof(wifi_ap_record_t) * ap_count);
            if (ap_records == NULL) {
                continue;
            }

            if (esp_wifi_scan_get_ap_records(&ap_count, ap_records) != ESP_OK) {
                free(ap_records);
                continue;
            }

            /* Ищем целевую точку доступа */
            for (uint16_t i = 0; i < ap_count; i++) {
                if (strcmp((char *)ap_records[i].ssid, g_app_config.wifi_ssid) == 0) {
                    target_ap_found = true;
                    break;
                }
            }
            last_target_seen = target_ap_found;
            if (s_wigle_stats_mutex != NULL) {
                xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                s_wigle_stats.last_target_seen = target_ap_found;
                xSemaphoreGive(s_wigle_stats_mutex);
            }

            /* Запись на SD только в состоянии WIGLE_SCAN_ACTIVE и при смонтированной карте */
            if (state == WIGLE_SCAN_ACTIVE && !s_wigle_shutdown &&
                g_sd_mutex != NULL && app_sdcard_is_mounted()) {
                if (app_gnss_get_valid_pvt(&pvt, 5000)) {
                    last_fix_ok = true;
                    if (s_wigle_stats_mutex != NULL) {
                        xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                        s_wigle_stats.last_fix_ok = true;
                        xSemaphoreGive(s_wigle_stats_mutex);
                    }
                    char date_str[32];
                    char time_str[32];
                    snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d", pvt.year, pvt.month, pvt.day);
                    snprintf(time_str, sizeof(time_str), "%02d%02d%02d", pvt.hour, pvt.min, pvt.sec);

                    bool play_rotate = false;
                    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);

                    if (!s_wigle_shutdown && app_sdcard_is_mounted()) {
                        if (s_current_wifi_file == NULL) {
                            snprintf(s_current_wifi_path, sizeof(s_current_wifi_path),
                                     "%s/wifi-%s_%s.csv", DIR_WIFI_WK, date_str, time_str);
                            struct stat st;
                            if (stat(s_current_wifi_path, &st) == 0) {
                                for (unsigned suffix = 1; suffix <= 99; suffix++) {
                                    snprintf(s_current_wifi_path, sizeof(s_current_wifi_path),
                                             "%s/wifi-%s_%s_%u.csv", DIR_WIFI_WK, date_str, time_str, suffix);
                                    if (stat(s_current_wifi_path, &st) != 0) {
                                        break;
                                    }
                                }
                            }

                            s_current_wifi_file = fopen(s_current_wifi_path, "w");
                            if (s_current_wifi_file != NULL) {
                                int hdr_ret = fprintf(s_current_wifi_file,
                                        "WigleWifi-1.4,appRelease=2.26,model=HomeModel,release=0.0.2,"
                                        "device=esp32Wardriving,display=none,board=esp32-based,brand=Espressif\n"
                                        "MAC,SSID,AuthMode,FirstSeen,Channel,RSSI,"
                                        "CurrentLatitude,CurrentLongitude,AltitudeMeters,AccuracyMeters,Type\n");
                                int fd = fileno(s_current_wifi_file);
                                int flush_rc = fflush(s_current_wifi_file);
                                int fsync_rc = (fd >= 0) ? fsync(fd) : -1;
                                if (hdr_ret <= 0 || flush_rc != 0 || (fd >= 0 && fsync_rc != 0)) {
                                    ESP_LOGE(TAG, "Failed to write CSV header to '%s': hdr_ret=%d, flush=%d, fsync=%d, errno=%d",
                                             s_current_wifi_path, hdr_ret, flush_rc, fsync_rc, errno);
                                    fclose(s_current_wifi_file);
                                    unlink(s_current_wifi_path);
                                    s_current_wifi_file = NULL;
                                    s_current_wifi_path[0] = '\0';
                                    total_lines_in_file = 0;
                                    last_file_size = -1;
                                    wigle_stats_set_closed(false);
                                } else {
                                    s_csv_lines_written = 0;
                                    total_lines_in_file = 0;
                                    last_file_size = ftell(s_current_wifi_file);
                                    if (s_wigle_stats_mutex != NULL) {
                                        xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                                        s_wigle_stats.active_file_open = true;
                                        snprintf(s_wigle_stats.active_file, sizeof(s_wigle_stats.active_file),
                                                 "%s", wigle_basename(s_current_wifi_path));
                                        s_wigle_stats.current_file_lines = 0;
                                        s_wigle_stats.current_file_size_bytes = (int64_t)last_file_size;
                                        xSemaphoreGive(s_wigle_stats_mutex);
                                    }
                                    ESP_LOGI(TAG, "Created new Wigle CSV file: %s", s_current_wifi_path);
                                }
                            } else {
                                ESP_LOGE(TAG, "Failed to open new CSV file '%s': errno=%d",
                                         s_current_wifi_path, errno);
                                s_current_wifi_path[0] = '\0';
                            }
                        }

                        if (s_current_wifi_file != NULL) {
                            double lat = pvt.lat    * 1e-7;
                            double lon = pvt.lon    * 1e-7;
                            double alt = pvt.height * 1e-3;
                            double acc = pvt.hAcc   * 1e-3;
                            bool io_ok = true;
                            uint32_t batch_lines = 0;

                            for (uint16_t i = 0; i < ap_count; i++) {
                                char bssid_str[20];
                                char safe_ssid[33];
                                snprintf(bssid_str, sizeof(bssid_str), "%02x:%02x:%02x:%02x:%02x:%02x",
                                         ap_records[i].bssid[0], ap_records[i].bssid[1], ap_records[i].bssid[2],
                                         ap_records[i].bssid[3], ap_records[i].bssid[4], ap_records[i].bssid[5]);
                                sanitize_csv_ssid(ap_records[i].ssid, safe_ssid, sizeof(safe_ssid));

                                int wr_ret = fprintf(s_current_wifi_file,
                                        "%s,%s,%s,%s %02d:%02d:%02d,%d,%d,%.8f,%.8f,%d,%.8f,WIFI\n",
                                        bssid_str,
                                        safe_ssid,
                                        app_wigle_auth_to_str(ap_records[i].authmode),
                                        date_str, pvt.hour, pvt.min, pvt.sec,
                                        ap_records[i].primary,
                                        ap_records[i].rssi,
                                        lat, lon, (int)alt, acc);
                                if (wr_ret <= 0) {
                                    io_ok = false;
                                    break;
                                }
                                s_csv_lines_written++;
                                total_lines_in_file++;
                                batch_lines++;
                            }

                            if (io_ok && fflush(s_current_wifi_file) != 0) {
                                io_ok = false;
                            }

                            /* Периодический fsync для гарантии физической записи на SD-карту */
                            if (io_ok && s_csv_lines_written >= CSV_FSYNC_INTERVAL) {
                                int fd = fileno(s_current_wifi_file);
                                if (fd >= 0 && fsync(fd) != 0) {
                                    io_ok = false;
                                } else {
                                    s_csv_lines_written = 0;
                                }
                            }

                            if (!io_ok) {
                                ESP_LOGE(TAG, "CSV write/sync error on '%s': errno=%d. Closing file.",
                                         s_current_wifi_path, errno);
                                fclose(s_current_wifi_file);
                                s_current_wifi_file = NULL;
                                s_current_wifi_path[0] = '\0';
                                s_csv_lines_written = 0;
                                total_lines_in_file = 0;
                                last_file_size = -1;
                                wigle_stats_set_closed(false);
                            } else {
                                long current_size = ftell(s_current_wifi_file);
                                last_file_size = current_size;
                                if (s_wigle_stats_mutex != NULL) {
                                    xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                                    s_wigle_stats.current_file_lines = total_lines_in_file;
                                    s_wigle_stats.current_file_size_bytes = (int64_t)current_size;
                                    s_wigle_stats.total_lines += batch_lines;
                                    xSemaphoreGive(s_wigle_stats_mutex);
                                }
                                if (current_size >= 0 &&
                                    (uint64_t)current_size >= (uint64_t)g_app_config.filesize_limit) {
                                    char src_path[sizeof(s_current_wifi_path)];
                                    memcpy(src_path, s_current_wifi_path, sizeof(src_path));
                                    src_path[sizeof(src_path) - 1] = '\0';

                                    close_active_wifi_locked();
                                    s_current_wifi_path[0] = '\0';
                                    total_lines_in_file = 0;
                                    last_file_size = -1;

                                    const char *base = wigle_basename(src_path);
                                    char ready_path[300];
                                    snprintf(ready_path, sizeof(ready_path), "%s/%s", DIR_WIFI_RD, base);
                                    if (app_sdcard_safe_rename(src_path, ready_path) == ESP_OK) {
                                        ESP_LOGI(TAG, "Wigle CSV reached size limit. Rotated to %s.", ready_path);
                                        if (s_wigle_stats_mutex != NULL) {
                                            xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                                            s_wigle_stats.rotations++;
                                            xSemaphoreGive(s_wigle_stats_mutex);
                                        }
                                        play_rotate = true;
                                    } else {
                                        ESP_LOGE(TAG, "Failed to rotate CSV '%s' -> '%s'",
                                                 src_path, ready_path);
                                    }
                                }
                            }
                        }
                    }
                    xSemaphoreGive(g_sd_mutex);

                    if (play_rotate) {
                        app_buzzer_play(APP_BUZZER_FILE_ROTATE);
                    }
                } else {
                    last_fix_ok = false;
                    no_fix_skips++;
                    if (s_wigle_stats_mutex != NULL) {
                        xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                        s_wigle_stats.last_fix_ok = false;
                        s_wigle_stats.no_fix_skips++;
                        xSemaphoreGive(s_wigle_stats_mutex);
                    }
                }
            }
            free(ap_records);
        } else {
            last_target_seen = false;
            if (s_wigle_stats_mutex != NULL) {
                xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                s_wigle_stats.last_target_seen = false;
                xSemaphoreGive(s_wigle_stats_mutex);
            }
        }

        /* Обработка переходов конечного автомата (FSM) */
        if (state == WIGLE_SCAN_ACTIVE) {
            if (target_ap_found) {
                ap_found_count++;
                if (ap_found_count >= THRESHOLD) {
                    ESP_LOGI(TAG, "FSM: ACTIVE -> PAUSED (Target AP stable, triggering WiFi)");
                    xEventGroupSetBits(g_network_event_group, BIT_AP_AVAILABLE);
                    state = WIGLE_SCAN_PAUSED;
                    if (s_wigle_stats_mutex != NULL) {
                        xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                        s_wigle_stats.state = state;
                        xSemaphoreGive(s_wigle_stats_mutex);
                    }
                }
            } else {
                ap_found_count = 0;
            }
        } else if (state == WIGLE_SCAN_BACKOFF) {
            if (!target_ap_found) {
                ap_lost_count++;
                if (ap_lost_count >= THRESHOLD) {
                    ESP_LOGI(TAG, "FSM: BACKOFF -> ACTIVE (Target AP cleared, resuming Wardriving)");
                    xEventGroupClearBits(g_network_event_group, BIT_AP_AVAILABLE);
                    state = WIGLE_SCAN_ACTIVE;
                    ap_found_count = 0;
                    if (s_wigle_stats_mutex != NULL) {
                        xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
                        s_wigle_stats.state = state;
                        xSemaphoreGive(s_wigle_stats_mutex);
                    }
                }
            } else {
                ap_lost_count = 0;
            }
        }
    }
}

esp_err_t app_wigle_init(void)
{
    static bool s_initialized = false;
    if (s_initialized) {
        ESP_LOGW(TAG, "app_wigle_init() called more than once — ignored");
        return ESP_OK;
    }

    s_wigle_stats_mutex = xSemaphoreCreateMutex();
    if (s_wigle_stats_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create Wigle stats mutex!");
        return ESP_ERR_NO_MEM;
    }

    memset(&s_wigle_stats, 0, sizeof(s_wigle_stats));
    s_wigle_stats.state = WIGLE_SCAN_ACTIVE;
    s_wigle_stats.current_file_size_bytes = -1;
    s_initialized = true;
    s_wigle_shutdown = false;

    xTaskCreatePinnedToCore(app_wigle_task, "wigle_task", 4096, NULL, 3, NULL, 1);
    return ESP_OK;
}

void app_wigle_get_stats(app_wigle_stats_t *out)
{
    if (out == NULL) {
        return;
    }

    memset(out, 0, sizeof(*out));
    out->state = WIGLE_SCAN_ACTIVE;
    out->current_file_size_bytes = -1;
    if (s_wigle_stats_mutex == NULL) {
        return;
    }

    xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
    *out = s_wigle_stats;
    xSemaphoreGive(s_wigle_stats_mutex);
}

bool app_wigle_is_active_file(const char *filename)
{
    if (filename == NULL || filename[0] == '\0' || s_wigle_stats_mutex == NULL) {
        return false;
    }

    const char *base = wigle_basename(filename);
    bool match = false;

    xSemaphoreTake(s_wigle_stats_mutex, portMAX_DELAY);
    if (s_wigle_stats.active_file_open && s_wigle_stats.active_file[0] != '\0') {
        match = (strcmp(s_wigle_stats.active_file, base) == 0);
    }
    xSemaphoreGive(s_wigle_stats_mutex);
    return match;
}
