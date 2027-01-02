/**
 * @file app_sdcard.c
 * @brief Реализация работы с SD картой по SPI интерфейсу в ESP-IDF VFS FAT.
 */

#include "app_sdcard.h"
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/unistd.h>
#include <dirent.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_vfs_fat.h"
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#include "driver/gpio.h"
#include "sdmmc_cmd.h"
#include "esp_log.h"
#include "app_gpx.h"
#include "app_wigle.h"
#include "app_config.h"

static const char *TAG = "SDCARD";

SemaphoreHandle_t g_sd_mutex = NULL;

// Назначение пинов SPI по умолчанию для ESP32 DevKit (VSPI)
#define PIN_NUM_MISO 19
#define PIN_NUM_MOSI 23
#define PIN_NUM_CLK  18
#define PIN_NUM_CS   5

static sdmmc_card_t *s_card = NULL;
static volatile bool s_sd_mounted = false;

bool app_sdcard_is_mounted(void)
{
    return s_sd_mounted;
}

esp_err_t app_sdcard_safe_rename(const char *src, const char *dst)
{
    if (src == NULL || dst == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* В FatFs f_rename() не перезаписывает существующий файл и возвращает EEXIST */
    if (unlink(dst) != 0 && errno != ENOENT) {
        ESP_LOGW(TAG, "unlink('%s') before rename failed: errno=%d", dst, errno);
    }

    if (rename(src, dst) != 0) {
        ESP_LOGE(TAG, "rename('%s' -> '%s') failed: errno=%d", src, dst, errno);
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t app_sdcard_unmount(void)
{
    if (!s_sd_mounted) {
        return ESP_OK;
    }

    if (g_sd_mutex != NULL) {
        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    }

    s_sd_mounted = false;
    esp_err_t ret = ESP_OK;
    if (s_card != NULL) {
        ret = esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, s_card);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "esp_vfs_fat_sdcard_unmount failed: %s", esp_err_to_name(ret));
        }
        s_card = NULL;
    }

    esp_err_t bus_ret = spi_bus_free(SPI2_HOST);
    if (bus_ret != ESP_OK) {
        ESP_LOGW(TAG, "spi_bus_free failed: %s", esp_err_to_name(bus_ret));
    }

    if (g_sd_mutex != NULL) {
        xSemaphoreGive(g_sd_mutex);
    }

    ESP_LOGI(TAG, "SD card unmounted safely.");
    return ret;
}

esp_err_t app_sdcard_ensure_dir(const char *path)
{
    struct stat st;

    /* stat + mkdir выполняем в ОДНОМ захвате мьютекса, исключая гонку между проверкой и созданием */
    if (g_sd_mutex) xSemaphoreTake(g_sd_mutex, portMAX_DELAY);

    bool dir_exists = (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
    if (dir_exists) {
        if (g_sd_mutex) xSemaphoreGive(g_sd_mutex);
        return ESP_OK;
    }

    bool created = (mkdir(path, 0775) == 0);
    if (g_sd_mutex) xSemaphoreGive(g_sd_mutex);

    if (created) {
        ESP_LOGI(TAG, "Created directory: %s", path);
        return ESP_OK;
    }
    ESP_LOGE(TAG, "Failed to create directory: %s", path);
    return ESP_FAIL;
}

esp_err_t app_sdcard_init(void)
{
    ESP_LOGI(TAG, "Initializing SD card via SPI...");

    g_sd_mutex = xSemaphoreCreateMutex();
    if (g_sd_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create SD mutex!");
        return ESP_ERR_NO_MEM;
    }

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 8,   /* GPX + Wigle CSV + syslog + FTP read + config + webserver + запас */
        .allocation_unit_size = 16 * 1024
    };

    // Подтяжка MISO к питанию обязательна в SPI-режиме SD-карты:
    // без pull-up линия MISO флоатит при ответе карты — возникает ESP_ERR_TIMEOUT
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = PIN_NUM_CS;
    slot_config.host_id = SPI2_HOST;

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_NUM_MOSI,
        .miso_io_num = PIN_NUM_MISO,
        .sclk_io_num = PIN_NUM_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 16384, // 16 КБ — достаточно для SPI DMA с SD
    };

    esp_err_t ret = spi_bus_initialize(SPI2_HOST, &bus_cfg, SDSPI_DEFAULT_DMA);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize SPI bus: %s", esp_err_to_name(ret));
        return ret;
    }

    // Включаем внутренний pull-up на MISO после инициализации SPI-шины
    gpio_set_pull_mode(PIN_NUM_MISO, GPIO_PULLUP_ONLY);

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    // Снижаем частоту SPI: 20 МГц по умолчанию вызывает таймаут на ACMD51 (SCR).
    // 4 МГц — надёжное значение для большинства карт и схем с SPI
    host.max_freq_khz = 4000;

    // Несколько попыток монтирования на случай медленной стабилизации питания SD-карты
    const int max_attempts = 3;
    for (int attempt = 1; attempt <= max_attempts; attempt++) {
        ret = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot_config, &mount_config, &s_card);
        if (ret == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "SD mount attempt %d/%d failed: %s",
                 attempt, max_attempts, esp_err_to_name(ret));
        if (attempt < max_attempts) {
            vTaskDelay(pdMS_TO_TICKS(250));
        }
    }

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SD filesystem after %d attempts: %s",
                 max_attempts, esp_err_to_name(ret));
        spi_bus_free(SPI2_HOST);
        s_sd_mounted = false;
        return ret;
    }

    s_sd_mounted = true;
    ESP_LOGI(TAG, "SD Card mounted successfully!");
    sdmmc_card_print_info(stdout, s_card);

    // Подготовка всех небходимых директорий
    app_sdcard_ensure_dir(DIR_GPS_WK);
    app_sdcard_ensure_dir(DIR_GPS_RD);
    app_sdcard_ensure_dir(DIR_GPS_SD);
    app_sdcard_ensure_dir(DIR_WIFI_WK);
    app_sdcard_ensure_dir(DIR_WIFI_RD);
    app_sdcard_ensure_dir(DIR_WIFI_SD);

    return ESP_OK;
}

static int count_reg_files_locked(const char *path)
{
    int count = 0;
    DIR *dir = opendir(path);
    if (dir == NULL) {
        return -1;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type == DT_REG) {
            count++;
        }
    }
    closedir(dir);
    return count;
}

void app_sdcard_log_dir_summary(void)
{
    if (g_sd_mutex == NULL || !s_sd_mounted) {
        ESP_LOGW(TAG, "SD dirs summary skipped: SD not mounted");
        return;
    }

    int g_wk = -1, g_rd = -1, g_sd = -1;
    int w_wk = -1, w_rd = -1, w_sd = -1;

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (s_sd_mounted) {
        g_wk = count_reg_files_locked(DIR_GPS_WK);
        g_rd = count_reg_files_locked(DIR_GPS_RD);
        g_sd = count_reg_files_locked(DIR_GPS_SD);
        w_wk = count_reg_files_locked(DIR_WIFI_WK);
        w_rd = count_reg_files_locked(DIR_WIFI_RD);
        w_sd = count_reg_files_locked(DIR_WIFI_SD);
    }
    xSemaphoreGive(g_sd_mutex);

    ESP_LOGI(TAG, "SD dirs: gps[wk=%d rd=%d sd=%d] wifi[wk=%d rd=%d sd=%d]",
             g_wk, g_rd, g_sd, w_wk, w_rd, w_sd);
}

esp_err_t app_sdcard_get_info(app_sdcard_info_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));
    if (!s_sd_mounted || g_sd_mutex == NULL) {
        return ESP_OK;
    }

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (!s_sd_mounted) {
        xSemaphoreGive(g_sd_mutex);
        return ESP_OK;
    }

    out->mounted = true;

    uint64_t total = 0;
    uint64_t free_bytes = 0;
    esp_err_t info_ret = esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_bytes);
    if (info_ret == ESP_OK) {
        out->total_bytes = total;
        out->free_bytes = free_bytes;
    } else {
        ESP_LOGW(TAG, "esp_vfs_fat_info failed: %s", esp_err_to_name(info_ret));
    }

    if (s_card != NULL) {
        strncpy(out->card_name, s_card->cid.name, sizeof(out->card_name) - 1);
        out->card_name[sizeof(out->card_name) - 1] = '\0';
        out->sector_size_bytes = (uint32_t)s_card->csd.sector_size;
        out->card_capacity_bytes = (uint64_t)s_card->csd.capacity * (uint64_t)s_card->csd.sector_size;
        out->freq_khz = (uint32_t)s_card->real_freq_khz;
    }

    out->gps_wk_count = count_reg_files_locked(DIR_GPS_WK);
    out->gps_rd_count = count_reg_files_locked(DIR_GPS_RD);
    out->gps_sd_count = count_reg_files_locked(DIR_GPS_SD);
    out->wifi_wk_count = count_reg_files_locked(DIR_WIFI_WK);
    out->wifi_rd_count = count_reg_files_locked(DIR_WIFI_RD);
    out->wifi_sd_count = count_reg_files_locked(DIR_WIFI_SD);

    xSemaphoreGive(g_sd_mutex);
    return ESP_OK;
}

static void cleanup_work_dir(const char *wk_dir, const char *rd_dir, bool is_gpx)
{
    char filename[256];
    char src_path[512];
    char dst_path[512];
    int processed = 0;
    int moved = 0;
    int deleted_small = 0;
    int errors = 0;
    const int max_files_per_boot = 512;
    const char *kind = is_gpx ? "GPS" : "WiFi";
    uint32_t cfg_min_size = g_app_config.min_track_size;
    if (cfg_min_size == 0) {
        cfg_min_size = 1000;
    }

    ESP_LOGI(TAG, "Cleanup %s work dir '%s' (min_size=%lu B)",
             kind, wk_dir, (unsigned long)cfg_min_size);

    /* Паттерн "найти 1 файл -> closedir -> обработать -> повторить":
     * исключает сбой итератора readdir() в FatFs LFN при unlink/rename. */
    while (processed < max_files_per_boot) {
        bool found = false;

        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        DIR *dir = opendir(wk_dir);
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL) {
                if (entry->d_type == DT_REG) {
                    strncpy(filename, entry->d_name, sizeof(filename) - 1);
                    filename[sizeof(filename) - 1] = '\0';
                    found = true;
                    break;
                }
            }
            closedir(dir);
        }

        if (!found) {
            xSemaphoreGive(g_sd_mutex);
            break;
        }

        snprintf(src_path, sizeof(src_path), "%s/%s", wk_dir, filename);
        snprintf(dst_path, sizeof(dst_path), "%s/%s", rd_dir, filename);

        struct stat st;
        uint32_t min_size = cfg_min_size;
        int stat_rc = stat(src_path, &st);
        if (stat_rc != 0) {
            errors++;
            ESP_LOGW(TAG, "stat() failed for '%s': errno=%d", src_path, errno);
        }

        if (stat_rc == 0 && (uint32_t)st.st_size < min_size) {
            if (unlink(src_path) != 0) {
                errors++;
                ESP_LOGE(TAG, "Failed to delete small %s file '%s': errno=%d",
                         kind, filename, errno);
                xSemaphoreGive(g_sd_mutex);
                break;
            }
            deleted_small++;
            ESP_LOGI(TAG, "Deleted small %s file (%ld bytes < %lu): %s",
                     kind, (long)st.st_size, (unsigned long)min_size, filename);
        } else {
            if (is_gpx) {
                app_gpx_repair_and_close(src_path);
            } else {
                esp_err_t repair_ret = app_wigle_repair_csv(src_path);
                if (repair_ret != ESP_OK) {
                    errors++;
                    ESP_LOGW(TAG, "CSV repair failed for '%s', moving anyway", filename);
                }
            }

            /* Проверяем, существует ли файл после ремонта (пустой/битый мог быть удалён) */
            if (stat(src_path, &st) == 0) {
                if (app_sdcard_safe_rename(src_path, dst_path) != ESP_OK) {
                    errors++;
                    ESP_LOGE(TAG, "Failed to move leftover %s file '%s' to ready dir",
                             kind, filename);
                    xSemaphoreGive(g_sd_mutex);
                    break;
                }
                moved++;
                ESP_LOGI(TAG, "Moved leftover %s file to ready: %s", kind, filename);
            }
        }

        xSemaphoreGive(g_sd_mutex);
        processed++;
    }

    if (processed >= max_files_per_boot) {
        ESP_LOGW(TAG, "Reached cleanup limit (%d files) in %s", max_files_per_boot, wk_dir);
    }

    ESP_LOGI(TAG, "Cleanup %s done: processed=%d, moved=%d, deleted_small=%d, errors=%d",
             kind, processed, moved, deleted_small, errors);
}

void app_sdcard_cleanup_work_dirs(void)
{
    if (!g_sd_mutex || !s_sd_mounted) {
        return;
    }

    cleanup_work_dir(DIR_GPS_WK, DIR_GPS_RD, true);
    cleanup_work_dir(DIR_WIFI_WK, DIR_WIFI_RD, false);
}
