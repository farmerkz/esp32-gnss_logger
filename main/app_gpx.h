/**
 * @file app_gpx.h
 * @brief Модуль безопасной форматированной записи GPX трека и восстановления битых файлов при отключении питания.
 */

#ifndef APP_GPX_H
#define APP_GPX_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "ubx_parser.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Снимок статистики записи GPX-трека.
 */
typedef struct {
    bool     active_file_open;        // true, если сейчас открыт файл в gps.wk
    char     active_file[64];         // Базовое имя активного файла
    uint32_t current_file_points;     // Точек в текущем файле
    int64_t  current_file_size_bytes; // Размер текущего файла в байтах (-1 если закрыт)
    uint32_t total_points;            // Всего записано точек с момента старта
    uint32_t skipped_no_fix;          // Пропущено итераций без валидного 3D-фикса
    uint32_t skipped_dup_itow;        // Пропущено дубликатов по iTOW
    uint32_t io_errors;               // Счётчик ошибок ввода-вывода
    uint32_t rotations;               // Количество успешных ротаций в gps.rd
    bool     has_logged_itow;         // Была ли записана хотя бы одна эпоха
    uint32_t last_logged_itow;        // Последний записанный iTOW
} app_gpx_stats_t;

/**
 * @brief Инициализация задачи записи GPX треков.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_gpx_init(void);

/**
 * @brief Возвращает потокобезопасный снимок статистики GPX (без захвата g_sd_mutex).
 * @param out Выходной указатель на структуру статистики.
 */
void app_gpx_get_stats(app_gpx_stats_t *out);

/**
 * @brief Проверяет, совпадает ли имя файла (или basename пути) с текущим активным GPX-файлом.
 * @param filename Имя файла или полный путь.
 * @return true если файл сейчас открыт на запись в app_gpx.
 */
bool app_gpx_is_active_file(const char *filename);

/**
 * @brief Запрашивает асинхронную ротацию активного GPX-файла в каталог gps.rd.
 * @return ESP_OK если запрос принят, ESP_ERR_INVALID_STATE если файл не открыт или идёт завершение.
 */
esp_err_t app_gpx_request_rotate(void);

/**
 * @brief Безопасное восстановление формата GPX файла после внезапного сбоя питания
 * и корректная дозапись завершающих тегов GPX перед перегрузкой в готовность .rd.
 * @param filepath Полный путь к файлу трека.
 * @return esp_err_t ESP_OK при успешной валидации и закрытии.
 */
esp_err_t app_gpx_repair_and_close(const char *filepath);

/**
 * @brief Остановка задачи записи GPX, дозапись закрывающих тегов, fsync и закрытие файла.
 */
void app_gpx_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif // APP_GPX_H
