/**
 * @file app_gpx.c
 * @brief Реализация инкрементального сохранения GPX трека и восстановления
 *        незакрытых файлов после отключения питания.
 */

#include "app_gpx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "app_sdcard.h"
#include "app_gnss.h"
#include "app_config.h"
#include "app_buzzer.h"
#include "esp_system.h"

static const char *TAG = "GPX";

static FILE *s_current_gpx_file = NULL;
static char s_current_gpx_path[256] = {0};
static volatile bool s_gpx_shutdown = false;
static volatile bool s_gpx_rotate_requested = false;

static SemaphoreHandle_t s_gpx_stats_mutex = NULL;
static app_gpx_stats_t s_gpx_stats = {
    .current_file_size_bytes = -1
};

/* Счётчик точек с последнего физического fsync (раз в 30 точек/секунд) */
#define GPX_FSYNC_INTERVAL 30
static uint32_t s_gpx_points_since_sync = 0;

/* Дедупликация навигационных эпох по iTOW */
static bool s_has_logged_itow = false;
static uint32_t s_last_logged_itow = 0;

#define GPX_REPAIR_CHUNK_SIZE 1024
#define GPX_REPAIR_OVERLAP    16
#define GPX_MAX_FILE_SIZE     52428800L
#define GPX_EPILOGUE          "\n</trkseg>\n</trk>\n</gpx>\n"
#define GPX_EPILOGUE_COMPACT  "</trkseg>\n</trk>\n</gpx>\n"

/**
 * @brief Возвращает базовое имя файла из пути (часть после последнего '/').
 */
static const char *gpx_basename(const char *path)
{
    if (path == NULL) {
        return "";
    }
    const char *base = strrchr(path, '/');
    return (base != NULL) ? (base + 1) : path;
}

/**
 * @brief Сбрасывает поля активного файла в статистике (не захватывая g_sd_mutex).
 */
static void gpx_stats_set_closed(bool inc_rotation)
{
    if (s_gpx_stats_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
    s_gpx_stats.active_file_open = false;
    s_gpx_stats.active_file[0] = '\0';
    s_gpx_stats.current_file_points = 0;
    s_gpx_stats.current_file_size_bytes = -1;
    if (inc_rotation) {
        s_gpx_stats.rotations++;
    }
    xSemaphoreGive(s_gpx_stats_mutex);
}

/**
 * @brief Закрывает текущий открытый GPX-файл с записью эпилога, fsync и обнулением дескриптора.
 *        Должна вызываться под мьютексом g_sd_mutex.
 */
static void close_active_gpx_locked(bool write_epilogue)
{
    if (s_current_gpx_file == NULL) {
        return;
    }

    if (write_epilogue) {
        if (fprintf(s_current_gpx_file, "%s", GPX_EPILOGUE_COMPACT) < 0) {
            ESP_LOGW(TAG, "Failed to write GPX epilogue: errno=%d", errno);
        }
    }

    if (fflush(s_current_gpx_file) != 0) {
        ESP_LOGW(TAG, "GPX fflush failed on close: errno=%d", errno);
    }

    int fd = fileno(s_current_gpx_file);
    if (fd >= 0 && fsync(fd) != 0) {
        ESP_LOGW(TAG, "GPX fsync failed on close: errno=%d", errno);
    }

    if (fclose(s_current_gpx_file) != 0) {
        ESP_LOGW(TAG, "GPX fclose failed: errno=%d", errno);
    }

    s_current_gpx_file = NULL;
    s_gpx_points_since_sync = 0;
    gpx_stats_set_closed(false);
}

/**
 * @brief Выполняет ротацию активного GPX-файла: эпилог, закрытие и перенос в gps.rd.
 *        Должна вызываться под мьютексом g_sd_mutex.
 */
static bool rotate_active_gpx_locked(bool *out_play_rotate)
{
    if (out_play_rotate != NULL) {
        *out_play_rotate = false;
    }
    if (s_current_gpx_file == NULL) {
        return false;
    }

    char src_path[sizeof(s_current_gpx_path)];
    memcpy(src_path, s_current_gpx_path, sizeof(src_path));
    src_path[sizeof(src_path) - 1] = '\0';

    close_active_gpx_locked(true);
    s_current_gpx_path[0] = '\0';

    if (src_path[0] == '\0') {
        return false;
    }

    const char *base = gpx_basename(src_path);
    char ready_path[300];
    snprintf(ready_path, sizeof(ready_path), "%s/%s", DIR_GPS_RD, base);

    if (app_sdcard_safe_rename(src_path, ready_path) == ESP_OK) {
        ESP_LOGI(TAG, "GPX file rotated to ready: %s", ready_path);
        if (s_gpx_stats_mutex != NULL) {
            xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
            s_gpx_stats.rotations++;
            xSemaphoreGive(s_gpx_stats_mutex);
        }
        if (out_play_rotate != NULL) {
            *out_play_rotate = true;
        }
        return true;
    }

    ESP_LOGE(TAG, "Failed to rotate GPX file '%s' -> '%s'", src_path, ready_path);
    if (s_gpx_stats_mutex != NULL) {
        xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
        s_gpx_stats.io_errors++;
        xSemaphoreGive(s_gpx_stats_mutex);
    }
    return false;
}

void app_gpx_shutdown(void)
{
    s_gpx_shutdown = true;

    if (g_sd_mutex != NULL) {
        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        close_active_gpx_locked(true);
        s_current_gpx_path[0] = '\0';
        xSemaphoreGive(g_sd_mutex);
    }
}

/**
 * @brief Восстанавливает структуру незакрытого GPX трека.
 *        Использует блочное чтение с конца файла (без побайтового fseek/fgetc).
 *        Должна вызываться только когда мьютекс g_sd_mutex уже захвачен.
 */
esp_err_t app_gpx_repair_and_close(const char *filepath)
{
    if (filepath == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    FILE *f = fopen(filepath, "r+b");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open GPX file for repair: %s (errno=%d)", filepath, errno);
        return ESP_ERR_NOT_FOUND;
    }

    /* 1. Получаем размер файла */
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return ESP_FAIL;
    }
    long size = ftell(f);
    if (size <= 0) {
        fclose(f);
        unlink(filepath);
        return ESP_OK;
    }

    /* 2. Быстрая проверка: не был ли файл уже корректно закрыт тегом </gpx> */
    {
        long check_len = (size < 32) ? size : 32;
        char tail[33] = {0};
        if (fseek(f, size - check_len, SEEK_SET) == 0) {
            size_t rd = fread(tail, 1, (size_t)check_len, f);
            tail[rd] = '\0';
            if (strstr(tail, "</gpx>") != NULL) {
                fclose(f);
                ESP_LOGI(TAG, "GPX file '%s' is already properly closed", filepath);
                return ESP_OK;
            }
        }
    }

    char *chunk = (char *)malloc(GPX_REPAIR_CHUNK_SIZE + 1);
    if (chunk == NULL) {
        ESP_LOGE(TAG, "Failed to allocate GPX repair chunk buffer");
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    int fd = fileno(f);
    const char *end_tag = "</trkpt>";
    const size_t tag_len = strlen(end_tag);

    /* 3. Блочный поиск последнего вхождения </trkpt> с конца файла */
    long valid_end = -1;
    long block_end = size;

    while (block_end > 0 && valid_end < 0) {
        long block_start = (block_end > GPX_REPAIR_CHUNK_SIZE)
                               ? (block_end - GPX_REPAIR_CHUNK_SIZE)
                               : 0;
        size_t to_read = (size_t)(block_end - block_start);

        if (fseek(f, block_start, SEEK_SET) != 0) {
            break;
        }
        size_t rd = fread(chunk, 1, to_read, f);
        if (rd == 0) {
            break;
        }
        chunk[rd] = '\0';

        if (rd >= tag_len) {
            for (long i = (long)(rd - tag_len); i >= 0; i--) {
                if (memcmp(chunk + i, end_tag, tag_len) == 0) {
                    size_t after = (size_t)i + tag_len;
                    /* Включаем перевод строки сразу после </trkpt>, если он уже в буфере */
                    if (after < rd && chunk[after] == '\r') {
                        after++;
                    }
                    if (after < rd && chunk[after] == '\n') {
                        after++;
                    }
                    valid_end = block_start + (long)after;
                    break;
                }
            }
        }

        if (block_start == 0) {
            break;
        }
        long next_end = block_start + GPX_REPAIR_OVERLAP;
        block_end = (next_end < block_end) ? next_end : block_start;
    }

    /* 4. Определяем позицию усечения */
    long trunc_pos = 0;
    if (valid_end > 0) {
        trunc_pos = valid_end;
        ESP_LOGW(TAG, "Truncating GPX '%s' to last valid </trkpt> at byte %ld (was %ld)",
                 filepath, trunc_pos, size);
    } else {
        /* Корректных точек нет — проверяем, сохранился ли заголовок <trkseg> */
        size_t head_read = (size > GPX_REPAIR_CHUNK_SIZE) ? GPX_REPAIR_CHUNK_SIZE : (size_t)size;
        if (fseek(f, 0, SEEK_SET) == 0) {
            size_t hr = fread(chunk, 1, head_read, f);
            chunk[hr] = '\0';
            const char *seg_tag = "<trkseg>";
            char *seg_ptr = strstr(chunk, seg_tag);
            if (seg_ptr != NULL) {
                trunc_pos = (long)(seg_ptr - chunk) + (long)strlen(seg_tag);
            }
        }

        if (trunc_pos == 0) {
            /* Повреждён даже заголовок — удаляем файл вместо дозаписи эпилога поверх мусора */
            ESP_LOGW(TAG, "Corrupted GPX header in '%s' — deleting file", filepath);
            free(chunk);
            fclose(f);
            unlink(filepath);
            return ESP_OK;
        }

        ESP_LOGW(TAG, "No valid trkpt found in GPX '%s'. Keeping header up to byte %ld",
                 filepath, trunc_pos);
    }

    free(chunk);

    /* 5. Усекаем файл и синхронизируем позицию FILE через SEEK_SET */
    if (trunc_pos < size) {
        fflush(f);
        if (fd < 0 || ftruncate(fd, trunc_pos) != 0) {
            ESP_LOGE(TAG, "ftruncate('%s', %ld) failed: errno=%d", filepath, trunc_pos, errno);
            fclose(f);
            return ESP_FAIL;
        }
        fflush(f);
        if (fseek(f, trunc_pos, SEEK_SET) != 0) {
            ESP_LOGE(TAG, "fseek after ftruncate failed on '%s': errno=%d", filepath, errno);
            fclose(f);
            return ESP_FAIL;
        }
    } else {
        fseek(f, 0, SEEK_END);
    }

    /* 6. Дописываем корректный эпилог GPX */
    if (fprintf(f, "%s", GPX_EPILOGUE) < 0 || fflush(f) != 0) {
        ESP_LOGE(TAG, "Failed to write GPX epilogue to '%s': errno=%d", filepath, errno);
        fclose(f);
        return ESP_FAIL;
    }

    if (fd >= 0 && fsync(fd) != 0) {
        ESP_LOGW(TAG, "fsync failed during GPX repair '%s': errno=%d", filepath, errno);
    }
    fclose(f);

    ESP_LOGI(TAG, "GPX file successfully repaired and closed: %s", filepath);
    return ESP_OK;
}

static void app_gpx_task(void *pvParameters)
{
    ubx_nav_pvt_t pvt;
    char date_str[32];
    char time_str[32];
    uint32_t total_points_in_file = 0;
    uint32_t skipped_no_fix = 0;
    uint32_t skipped_dup_itow = 0;
    uint32_t io_errors = 0;
    long last_file_size = -1;
    TickType_t last_stat_tick = xTaskGetTickCount();

    ESP_LOGI(TAG, "GPX task started");

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));

        TickType_t now_tick = xTaskGetTickCount();
        if ((now_tick - last_stat_tick) >= pdMS_TO_TICKS(60000)) {
            last_stat_tick = now_tick;
            const char *active_name = (s_current_gpx_file != NULL) ? s_current_gpx_path : "none";
            ESP_LOGI(TAG, "GPX 60s: file='%s', pts=%lu, size=%ld B, no_fix=%lu, dup_itow=%lu, io_err=%lu",
                     active_name, (unsigned long)total_points_in_file, last_file_size,
                     (unsigned long)skipped_no_fix, (unsigned long)skipped_dup_itow,
                     (unsigned long)io_errors);
            skipped_no_fix = 0;
            skipped_dup_itow = 0;
            io_errors = 0;
        }

        if (s_gpx_shutdown) {
            continue;
        }

        /* Обрабатываем запрос ручной ротации в самом начале итерации, даже без 3D-фикса */
        if (s_gpx_rotate_requested) {
            s_gpx_rotate_requested = false;
            if (g_sd_mutex != NULL && app_sdcard_is_mounted()) {
                bool play_rotate = false;
                xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
                if (!s_gpx_shutdown && app_sdcard_is_mounted() && s_current_gpx_file != NULL) {
                    ESP_LOGI(TAG, "Manual GPX rotation requested for '%s'", s_current_gpx_path);
                    if (rotate_active_gpx_locked(&play_rotate)) {
                        total_points_in_file = 0;
                        last_file_size = -1;
                    } else {
                        io_errors++;
                        total_points_in_file = 0;
                        last_file_size = -1;
                    }
                }
                xSemaphoreGive(g_sd_mutex);
                if (play_rotate) {
                    app_buzzer_play(APP_BUZZER_FILE_ROTATE);
                }
            }
        }

        if (!app_gnss_get_valid_pvt(&pvt, 5000)) {
            skipped_no_fix++;
            if (s_gpx_stats_mutex != NULL) {
                xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
                s_gpx_stats.skipped_no_fix++;
                xSemaphoreGive(s_gpx_stats_mutex);
            }
            continue;
        }

        /* Дедупликация по iTOW: не пишем одну и ту же эпоху дважды */
        if (s_has_logged_itow && pvt.iTOW == s_last_logged_itow) {
            skipped_dup_itow++;
            if (s_gpx_stats_mutex != NULL) {
                xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
                s_gpx_stats.skipped_dup_itow++;
                xSemaphoreGive(s_gpx_stats_mutex);
            }
            continue;
        }

        if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
            continue;
        }

        snprintf(date_str, sizeof(date_str), "%04d-%02d-%02d", pvt.year, pvt.month, pvt.day);
        snprintf(time_str, sizeof(time_str), "%02d%02d%02d", pvt.hour, pvt.min, pvt.sec);

        bool play_rotate = false;

        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);

        if (s_gpx_shutdown || !app_sdcard_is_mounted()) {
            xSemaphoreGive(g_sd_mutex);
            continue;
        }

        /* Если файл не открыт — создаём новый трек в папке gps.wk (без перезаписи существующего) */
        if (s_current_gpx_file == NULL) {
            snprintf(s_current_gpx_path, sizeof(s_current_gpx_path),
                     "%s/gps-%s_%s.gpx", DIR_GPS_WK, date_str, time_str);
            struct stat st;
            if (stat(s_current_gpx_path, &st) == 0) {
                for (unsigned suffix = 1; suffix <= 99; suffix++) {
                    snprintf(s_current_gpx_path, sizeof(s_current_gpx_path),
                             "%s/gps-%s_%s_%u.gpx", DIR_GPS_WK, date_str, time_str, suffix);
                    if (stat(s_current_gpx_path, &st) != 0) {
                        break;
                    }
                }
            }

            s_current_gpx_file = fopen(s_current_gpx_path, "w");
            if (s_current_gpx_file != NULL) {
                int hdr_ret = fprintf(s_current_gpx_file,
                        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                        "<gpx version=\"1.0\" creator=\"ESP32 GNSS Logger\" xmlns=\"http://www.topografix.com/GPX/1/0\">\n"
                        "<name>GPS-%s</name>\n"
                        "<trk><name>TRK-%sT%02d:%02d:%02d-%s</name>\n<trkseg>\n",
                        date_str, date_str, pvt.hour, pvt.min, pvt.sec, g_app_config.module_id);
                int fd = fileno(s_current_gpx_file);
                int flush_rc = fflush(s_current_gpx_file);
                int fsync_rc = (fd >= 0) ? fsync(fd) : -1;
                if (hdr_ret <= 0 || flush_rc != 0 || (fd >= 0 && fsync_rc != 0)) {
                    io_errors++;
                    ESP_LOGE(TAG, "Failed to write GPX header to '%s': hdr_ret=%d, flush=%d, fsync=%d, errno=%d",
                             s_current_gpx_path, hdr_ret, flush_rc, fsync_rc, errno);
                    fclose(s_current_gpx_file);
                    unlink(s_current_gpx_path);
                    s_current_gpx_file = NULL;
                    s_current_gpx_path[0] = '\0';
                    total_points_in_file = 0;
                    last_file_size = -1;
                    if (s_gpx_stats_mutex != NULL) {
                        xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
                        s_gpx_stats.io_errors++;
                        s_gpx_stats.active_file_open = false;
                        s_gpx_stats.active_file[0] = '\0';
                        s_gpx_stats.current_file_points = 0;
                        s_gpx_stats.current_file_size_bytes = -1;
                        xSemaphoreGive(s_gpx_stats_mutex);
                    }
                } else {
                    s_gpx_points_since_sync = 0;
                    total_points_in_file = 0;
                    last_file_size = ftell(s_current_gpx_file);
                    if (s_gpx_stats_mutex != NULL) {
                        xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
                        s_gpx_stats.active_file_open = true;
                        snprintf(s_gpx_stats.active_file, sizeof(s_gpx_stats.active_file),
                                 "%s", gpx_basename(s_current_gpx_path));
                        s_gpx_stats.current_file_points = 0;
                        s_gpx_stats.current_file_size_bytes = (int64_t)last_file_size;
                        xSemaphoreGive(s_gpx_stats_mutex);
                    }
                    ESP_LOGI(TAG, "Created new GPX file: %s", s_current_gpx_path);
                    play_rotate = true;
                }
            } else {
                io_errors++;
                if (s_gpx_stats_mutex != NULL) {
                    xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
                    s_gpx_stats.io_errors++;
                    xSemaphoreGive(s_gpx_stats_mutex);
                }
                ESP_LOGE(TAG, "Failed to open new GPX file '%s': errno=%d",
                         s_current_gpx_path, errno);
                s_current_gpx_path[0] = '\0';
            }
        }

        if (s_current_gpx_file != NULL) {
            double lat    = pvt.lat     * 1e-7;
            double lon    = pvt.lon     * 1e-7;
            double height = pvt.height  * 1e-3;
            double speed  = pvt.gSpeed  * 1e-3;
            double course = pvt.headMot * 1e-5;
            double pdop   = pvt.pDOP    * 0.01;
            double hmsl   = pvt.hMSL    * 1e-3;
            double hacc   = pvt.hAcc    * 1e-3;
            double vacc   = pvt.vAcc    * 1e-3;

            int wr_ret = fprintf(s_current_gpx_file,
                    "<trkpt lat=\"%.7f\" lon=\"%.7f\">"
                    "<time>%04d-%02d-%02dT%02d:%02d:%02dZ</time>"
                    "<ele>%.2f</ele>"
                    "<speed>%.2f</speed>"
                    "<course>%.2f</course>"
                    "<sat>%d</sat>"
                    "<pdop>%.2f</pdop>"
                    "<hmsl>%.2f</hmsl>"
                    "<fix>3d</fix>"
                    "<hacc>%.2f</hacc>"
                    "<vacc>%.2f</vacc>"
                    "<extensions><heap>%lu</heap></extensions>"
                    "</trkpt>\n",
                    lat, lon,
                    pvt.year, pvt.month, pvt.day, pvt.hour, pvt.min, pvt.sec,
                    height, speed, course, pvt.numSV, pdop, hmsl, hacc, vacc,
                    (unsigned long)esp_get_free_internal_heap_size());

            bool io_ok = (wr_ret > 0) && (fflush(s_current_gpx_file) == 0);
            if (io_ok) {
                s_gpx_points_since_sync++;
                /* Физическая синхронизация FAT и сектора данных раз в 30 точек/секунд */
                if (s_gpx_points_since_sync >= GPX_FSYNC_INTERVAL) {
                    int fd = fileno(s_current_gpx_file);
                    if (fd >= 0 && fsync(fd) != 0) {
                        io_ok = false;
                    } else {
                        s_gpx_points_since_sync = 0;
                    }
                }
            }

            if (!io_ok) {
                io_errors++;
                ESP_LOGE(TAG, "GPX write/sync error on '%s': errno=%d. Closing file for recovery.",
                         s_current_gpx_path, errno);
                fclose(s_current_gpx_file);
                s_current_gpx_file = NULL;
                s_current_gpx_path[0] = '\0';
                s_gpx_points_since_sync = 0;
                total_points_in_file = 0;
                last_file_size = -1;
                if (s_gpx_stats_mutex != NULL) {
                    xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
                    s_gpx_stats.io_errors++;
                    s_gpx_stats.active_file_open = false;
                    s_gpx_stats.active_file[0] = '\0';
                    s_gpx_stats.current_file_points = 0;
                    s_gpx_stats.current_file_size_bytes = -1;
                    xSemaphoreGive(s_gpx_stats_mutex);
                }
            } else {
                s_has_logged_itow = true;
                s_last_logged_itow = pvt.iTOW;
                total_points_in_file++;
                ESP_LOGD(TAG, "Written GPX point at lat=%.7f, lon=%.7f", lat, lon);

                long current_size = ftell(s_current_gpx_file);
                last_file_size = current_size;
                if (s_gpx_stats_mutex != NULL) {
                    xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
                    s_gpx_stats.current_file_points = total_points_in_file;
                    s_gpx_stats.current_file_size_bytes = (int64_t)current_size;
                    s_gpx_stats.total_points++;
                    s_gpx_stats.has_logged_itow = true;
                    s_gpx_stats.last_logged_itow = pvt.iTOW;
                    xSemaphoreGive(s_gpx_stats_mutex);
                }

                /* Ротация при превышении 50 МБ без повторного открытия файла */
                if (current_size >= GPX_MAX_FILE_SIZE) {
                    bool rotated = rotate_active_gpx_locked(&play_rotate);
                    total_points_in_file = 0;
                    last_file_size = -1;
                    if (!rotated) {
                        io_errors++;
                    }
                }
            }
        }

        xSemaphoreGive(g_sd_mutex);

        /* Воспроизводим звук ПОСЛЕ освобождения g_sd_mutex */
        if (play_rotate) {
            app_buzzer_play(APP_BUZZER_FILE_ROTATE);
        }
    }
}

esp_err_t app_gpx_init(void)
{
    static bool s_initialized = false;
    if (s_initialized) {
        ESP_LOGW(TAG, "app_gpx_init() called more than once — ignored");
        return ESP_OK;
    }

    s_gpx_stats_mutex = xSemaphoreCreateMutex();
    if (s_gpx_stats_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create GPX stats mutex!");
        return ESP_ERR_NO_MEM;
    }

    memset(&s_gpx_stats, 0, sizeof(s_gpx_stats));
    s_gpx_stats.current_file_size_bytes = -1;
    s_gpx_rotate_requested = false;
    s_gpx_shutdown = false;
    s_initialized = true;

    xTaskCreatePinnedToCore(app_gpx_task, "gpx_task", 4096, NULL, 4, NULL, 1);
    return ESP_OK;
}

void app_gpx_get_stats(app_gpx_stats_t *out)
{
    if (out == NULL) {
        return;
    }

    memset(out, 0, sizeof(*out));
    out->current_file_size_bytes = -1;
    if (s_gpx_stats_mutex == NULL) {
        return;
    }

    xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
    *out = s_gpx_stats;
    xSemaphoreGive(s_gpx_stats_mutex);
}

bool app_gpx_is_active_file(const char *filename)
{
    if (filename == NULL || filename[0] == '\0' || s_gpx_stats_mutex == NULL) {
        return false;
    }

    const char *base = gpx_basename(filename);
    bool match = false;

    xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
    if (s_gpx_stats.active_file_open && s_gpx_stats.active_file[0] != '\0') {
        match = (strcmp(s_gpx_stats.active_file, base) == 0);
    }
    xSemaphoreGive(s_gpx_stats_mutex);
    return match;
}

esp_err_t app_gpx_request_rotate(void)
{
    if (s_gpx_shutdown || s_gpx_stats_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_gpx_stats_mutex, portMAX_DELAY);
    bool is_open = s_gpx_stats.active_file_open;
    xSemaphoreGive(s_gpx_stats_mutex);

    if (!is_open) {
        return ESP_ERR_INVALID_STATE;
    }

    s_gpx_rotate_requested = true;
    return ESP_OK;
}
