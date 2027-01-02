/**
 * @file app_sdcard.h
 * @brief Модуль монтирования SD-карты, управления структурой папок и мьютексом VFS.
 */

#ifndef APP_SDCARD_H
#define APP_SDCARD_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SD_MOUNT_POINT "/sdcard"

#define DIR_GPS_WK  "/sdcard/gps.wk"
#define DIR_GPS_RD  "/sdcard/gps.rd"
#define DIR_GPS_SD  "/sdcard/gps.sd"

#define DIR_WIFI_WK "/sdcard/wifi.wk"
#define DIR_WIFI_RD "/sdcard/wifi.rd"
#define DIR_WIFI_SD "/sdcard/wifi.sd"

/**
 * @brief Мьютекс потокобезопасного доступа к VFS файловой системы SD-карты
 */
extern SemaphoreHandle_t g_sd_mutex;

/**
 * @brief Инициализация и монтирование SD-карты по VFS SPI протоколу.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_sdcard_init(void);

/**
 * @brief Проверка существования каталога и его создание при отсутствии.
 * @param path Полный путь к папке.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_sdcard_ensure_dir(const char *path);

/**
 * @brief Проверка, смонтирована ли SD-карта в данный момент.
 * @return true если файловая система SD-карты смонтирована и доступна.
 */
bool app_sdcard_is_mounted(void);

/**
 * @brief Безопасное размонтирование SD-карты и освобождение шины SPI.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_sdcard_unmount(void);

/**
 * @brief Безопасное переименование файла в FatFs (удаляет целевой файл перед rename).
 * @note Должна вызываться только при уже захваченном мьютексе g_sd_mutex.
 * @param src Исходный путь.
 * @param dst Целевой путь.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_sdcard_safe_rename(const char *src, const char *dst);

/**
 * @brief Проверка рабочих каталогов .wk и перемещение оставшихся файлов в .rd при старте.
 */
void app_sdcard_cleanup_work_dirs(void);

/**
 * @brief Сводная информация о состоянии SD-карты и файловых каталогов.
 */
typedef struct {
    bool mounted;
    uint64_t total_bytes;
    uint64_t free_bytes;
    char card_name[8];
    uint64_t card_capacity_bytes;
    uint32_t sector_size_bytes;
    uint32_t freq_khz;
    int gps_wk_count;
    int gps_rd_count;
    int gps_sd_count;
    int wifi_wk_count;
    int wifi_rd_count;
    int wifi_sd_count;
} app_sdcard_info_t;

/**
 * @brief Вывод в лог сводного количества файлов в каталогах gps/wifi (.wk/.rd/.sd).
 */
void app_sdcard_log_dir_summary(void);

/**
 * @brief Получение информации о смонтированной SD-карте, свободном месте и числе файлов.
 * @param out Указатель на выходную структуру.
 * @return esp_err_t ESP_OK при успехе, ESP_ERR_INVALID_ARG если out == NULL.
 */
esp_err_t app_sdcard_get_info(app_sdcard_info_t *out);

/**
 * @brief Подготовка системы к безопасной перезагрузке (остановка записи, сброс буферов, размонтирование SD).
 */
void app_system_prepare_reboot(void);

/**
 * @brief Безопасная перезагрузка устройства с предварительным закрытием файлов и размонтированием SD.
 */
void app_system_safe_reboot(void);

#ifdef __cplusplus
}
#endif

#endif // APP_SDCARD_H
