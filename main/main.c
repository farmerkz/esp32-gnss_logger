/**
 * @file main.c
 * @brief Главная точка входа приложения ESP32 GNSS Logger & Wardriving на ESP-IDF.
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_system.h"
#include "esp_log.h"
#include "app_buzzer.h"
#include "app_config.h"
#include "app_sdcard.h"
#include "app_gnss.h"
#include "app_gpx.h"
#include "app_wigle.h"
#include "app_wifi.h"
#include "app_ftp.h"
#include "app_ota.h"
#include "app_log_buffer.h"
#include "app_webserver.h"
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

static const char *TAG = "MAIN";

#define SYSLOG_FILE_PATH "/sdcard/syslog.txt"
#define SYSLOG_FILE_BAK  "/sdcard/syslog.bak.txt"
#define SYSLOG_MAX_SIZE  (10 * 1024 * 1024)

static volatile bool s_syslog_shutdown = false;
static volatile bool s_reboot_prepared = false;

static void flush_syslog_to_sd(char *temp_buf, size_t bytes, bool force_sync)
{
    if (bytes == 0 || g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        return;
    }

    temp_buf[bytes] = '\0';

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (!app_sdcard_is_mounted()) {
        xSemaphoreGive(g_sd_mutex);
        return;
    }

    struct stat st;
    if (stat(SYSLOG_FILE_PATH, &st) == 0 && st.st_size > SYSLOG_MAX_SIZE) {
        if (app_sdcard_safe_rename(SYSLOG_FILE_PATH, SYSLOG_FILE_BAK) != ESP_OK) {
            ESP_LOGW(TAG, "Failed to rotate syslog file");
        }
    }

    FILE *f = fopen(SYSLOG_FILE_PATH, "a");
    if (f) {
        size_t written = fwrite(temp_buf, 1, bytes, f);
        if (written != bytes) {
            ESP_LOGW(TAG, "syslog fwrite short write: %zu/%zu errno=%d", written, bytes, errno);
        }
        if (fflush(f) != 0) {
            ESP_LOGW(TAG, "syslog fflush failed: errno=%d", errno);
        }
        if (force_sync) {
            int fd = fileno(f);
            if (fd >= 0 && fsync(fd) != 0) {
                ESP_LOGW(TAG, "syslog fsync failed: errno=%d", errno);
            }
        }
        if (fclose(f) != 0) {
            ESP_LOGW(TAG, "syslog fclose failed: errno=%d", errno);
        }
    }
    xSemaphoreGive(g_sd_mutex);
}

void app_system_prepare_reboot(void)
{
    if (s_reboot_prepared) {
        return;
    }
    s_reboot_prepared = true;

    ESP_LOGI(TAG, "Preparing system for safe reboot...");
    s_syslog_shutdown = true;

    app_gpx_shutdown();
    app_wigle_shutdown();

    /* Даём фоновым задачам время завершить текущие операции с SD */
    vTaskDelay(pdMS_TO_TICKS(50));

    if (g_sd_mutex != NULL && app_sdcard_is_mounted()) {
        char *flush_buf = malloc(2048);
        if (flush_buf != NULL) {
            size_t bytes = app_log_buffer_read_for_sd(flush_buf, 2047);
            if (bytes > 0) {
                flush_syslog_to_sd(flush_buf, bytes, true);
            }
            free(flush_buf);
        }
        app_sdcard_unmount();
    }
}

void app_system_safe_reboot(void)
{
    app_system_prepare_reboot();
    esp_restart();
}

static void app_syslog_task(void *pvParameters)
{
    char *temp_buf = malloc(2048);
    if (!temp_buf) {
        ESP_LOGE(TAG, "Failed to allocate syslog temp buffer");
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));

        if (s_syslog_shutdown || g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
            continue;
        }

        size_t bytes = app_log_buffer_read_for_sd(temp_buf, 2047);
        if (bytes > 0) {
            flush_syslog_to_sd(temp_buf, bytes, false);
        }
    }
}

void app_main(void)
{
    // 1. Инициализация буфера логов в DRAM
    app_log_buffer_init();

    ESP_LOGI(TAG, "=============================================");
    ESP_LOGI(TAG, "Starting ESP32 GNSS Logger & Wardriving (ESP-IDF)");
    ESP_LOGI(TAG, "Firmware Version: %s", FIRMWARE_VERSION);
    ESP_LOGI(TAG, "=============================================");

    // Определение и вывод причины перезагрузки
    esp_reset_reason_t reason = esp_reset_reason();
    const char *reason_str = "Unknown";
    switch (reason) {
        case ESP_RST_POWERON: reason_str = "Power-on"; break;
        case ESP_RST_EXT: reason_str = "External pin"; break;
        case ESP_RST_SW: reason_str = "Software reset"; break;
        case ESP_RST_PANIC: reason_str = "Hardware exception / Panic"; break;
        case ESP_RST_INT_WDT: reason_str = "Interrupt Watchdog"; break;
        case ESP_RST_TASK_WDT: reason_str = "Task Watchdog"; break;
        case ESP_RST_WDT: reason_str = "Other Watchdog"; break;
        case ESP_RST_DEEPSLEEP: reason_str = "Deep sleep wake-up"; break;
        case ESP_RST_BROWNOUT: reason_str = "Brownout"; break;
        case ESP_RST_SDIO: reason_str = "SDIO reset"; break;
        default: reason_str = "Unknown"; break;
    }
    ESP_LOGI(TAG, "Reset reason: %s (%d)", reason_str, reason);

    // 2. Инициализация звуковой сигнализации (Buzzer)
    if (app_buzzer_init() == ESP_OK) {
        app_buzzer_play(APP_BUZZER_STARTUP);
    }

    // 3. Инициализация энергонезависимой памяти NVS Flash
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Инициализация OTA модуля и проверка Rollback
    app_ota_init();

    // 4. Инициализация драйверов WiFi
    app_wifi_init();

    // 5. Пробуем смонтировать SD карту для возможного чтения config.json
    bool sd_mounted = (app_sdcard_init() == ESP_OK);
    g_system_checklist.sd_card_ok = sd_mounted;

    if (sd_mounted) {
        xTaskCreatePinnedToCore(app_syslog_task, "syslog_task", 4096, NULL, 2, NULL, 1);
        ESP_LOGI(TAG, "Syslog SD task started");
    }

    // 6. Гибридная загрузка конфигурации (NVS primary + SD file sync)
    esp_err_t cfg_err = app_config_load();
    if (cfg_err != ESP_OK) {
        g_system_checklist.nvs_config_ok = false;
        ESP_LOGE(TAG, "FATAL: No valid configuration in NVS and failed to load config.json from SD card!");
        app_buzzer_play(APP_BUZZER_FATAL);
        vTaskDelay(pdMS_TO_TICKS(5000));
        app_system_safe_reboot();
        return;
    }
    g_system_checklist.nvs_config_ok = true;

    // 7. Проверка наличия файла обновления прошивки на SD-карте (firmware.bin или esp32-gnss_logger.bin)
    if (sd_mounted) {
        app_ota_check_and_update();
    }

    // 7. Проверка условий активации Web-сервера (для логов)
    bool web_active = app_webserver_is_enabled_in_config();

    // 8. Инициализация и проверка GNSS модуля
    bool gnss_ok = (app_gnss_init() == ESP_OK);
    g_system_checklist.gnss_ok = gnss_ok;

    // Запуск фоновых задач FSM
    app_webserver_init();
    app_ftp_init();

    // 9. Запуск подсистем и управление ошибками оборудования
    if (!sd_mounted || !gnss_ok) {
        ESP_LOGE(TAG, "Hardware error detected (SD: %s, GNSS: %s).",
                 sd_mounted ? "OK" : "FAIL", gnss_ok ? "OK" : "FAIL");
        
        if (web_active) {
            ESP_LOGI(TAG, "Webserver enabled. Diagnostics mode active.");
            // Сканер нужен для обнаружения AP и активации WiFi
            app_wigle_init();
            app_ota_mark_valid();
        } else {
            ESP_LOGE(TAG, "FATAL: Hardware failure with Webserver disabled! Rebooting...");
            app_buzzer_play(APP_BUZZER_FATAL);
            app_ota_mark_invalid_and_reboot();
            return;
        }
    } else {
        ESP_LOGI(TAG, "All hardware checks passed. Launching GPX tracker and Wigle scanner...");
        app_sdcard_cleanup_work_dirs();
        app_gpx_init();
        app_wigle_init();
        app_ota_mark_valid();
    }

    ESP_LOGI(TAG, "System initialization complete. Entering monitoring loop.");

    // Главный цикл мониторинга ресурсов
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(600000));
        ESP_LOGI(TAG, "System Health Check - Free Internal Heap: %lu bytes",
                 (unsigned long)esp_get_free_internal_heap_size());
    }
}
