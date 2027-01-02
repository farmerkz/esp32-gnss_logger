/**
 * @file app_wigle.h
 * @brief Модуль сканирования WiFi эфира и сохранения результатов в формате Wigle CSV v1.4.
 */

#ifndef APP_WIGLE_H
#define APP_WIGLE_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Состояние конечного автомата сканирования Wi-Fi.
 */
typedef enum {
    WIGLE_SCAN_ACTIVE = 0, // Активное сканирование и запись CSV
    WIGLE_SCAN_PAUSED,     // Пауза при доступной целевой AP
    WIGLE_SCAN_BACKOFF     // Ожидание ухода целевой AP после сбоя Wi-Fi
} wigle_scan_state_t;

/**
 * @brief Снимок статистики сканера Wigle CSV.
 */
typedef struct {
    wigle_scan_state_t state;                   // Текущее состояние FSM
    bool               active_file_open;        // true, если открыт CSV-файл в wifi.wk
    char               active_file[64];         // Базовое имя активного файла
    uint32_t           current_file_lines;      // Записано строк в текущем файле
    int64_t            current_file_size_bytes; // Размер текущего файла в байтах (-1 если закрыт)
    uint32_t           total_lines;             // Всего записано строк данных с запуска
    uint32_t           last_ap_count;           // Число AP в последнем скане
    bool               last_target_seen;        // Видна ли целевая AP в последнем скане
    bool               last_fix_ok;             // Был ли валидный 3D-фикс при последней попытке записи
    uint32_t           no_fix_skips;            // Кумулятивно пропущено записей без фикса
    uint32_t           scan_cycles;             // Всего циклов задачи сканирования
    uint32_t           rotations;               // Количество успешных ротаций в wifi.rd
} app_wigle_stats_t;

/**
 * @brief Инициализация фоновой задачи сканирования WiFi и логирования Wigle CSV.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_wigle_init(void);

/**
 * @brief Возвращает потокобезопасный снимок статистики Wigle (без захвата g_sd_mutex).
 * @param out Выходной указатель на структуру статистики.
 */
void app_wigle_get_stats(app_wigle_stats_t *out);

/**
 * @brief Проверяет, совпадает ли имя файла (или basename пути) с текущим активным CSV-файлом.
 * @param filename Имя файла или полный путь.
 * @return true если файл сейчас открыт на запись в app_wigle.
 */
bool app_wigle_is_active_file(const char *filename);

/**
 * @brief Проверяет и восстанавливает последнюю строку Wigle CSV файла.
 *        Выполняет блочный обратный поиск по символу \n с проверкой формата (11 полей CSV).
 *        Должна вызываться под мьютексом g_sd_mutex.
 * @param filepath Полный путь к файлу CSV.
 * @return esp_err_t ESP_OK при успехе, ESP_FAIL при неустранимом повреждении.
 */
esp_err_t app_wigle_repair_csv(const char *filepath);

/**
 * @brief Остановка записи Wigle CSV, синхронизация fsync и закрытие текущего файла.
 */
void app_wigle_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif // APP_WIGLE_H
