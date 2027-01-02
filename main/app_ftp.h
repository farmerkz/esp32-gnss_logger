/**
 * @file app_ftp.h
 * @brief Легковесный клиент FTP на сокетах BSD для отправки сохраненных файлов.
 */

#ifndef APP_FTP_H
#define APP_FTP_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Инициализация фоновой задачи проверки и отправки файлов из папок .rd на FTP сервер.
 * @return esp_err_t ESP_OK при успехе.
 */
esp_err_t app_ftp_init(void);

/**
 * @brief Статус и статистика сессий отправки файлов на FTP-сервер.
 */
typedef struct {
    bool busy;
    int64_t last_session_ts;
    int64_t last_session_uptime_sec;
    uint32_t last_uploaded_count;
    uint32_t last_failed_count;
    uint32_t total_uploaded_count;
    uint32_t total_failed_count;
    char last_error[64];
} app_ftp_status_t;

/**
 * @brief Безопасная остановка FTP-задачи и ожидание завершения активной операции с SD.
 */
void app_ftp_shutdown(void);

/**
 * @brief Получение снимка текущего состояния и статистики FTP-клиента.
 * @param out Указатель на выходную структуру.
 */
void app_ftp_get_status(app_ftp_status_t *out);

/**
 * @brief Принудительный запуск внеочередной проверки и отправки файлов из .rd на FTP.
 * @return esp_err_t ESP_OK при отправке уведомления задаче, ESP_ERR_INVALID_STATE при остановке/неинициализации.
 */
esp_err_t app_ftp_trigger_sync(void);

#ifdef __cplusplus
}
#endif

#endif // APP_FTP_H
