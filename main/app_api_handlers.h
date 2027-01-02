/**
 * @file app_api_handlers.h
 * @brief Внутренние контракты, блокировки и хелперы модулей REST API v1.
 */

#ifndef APP_API_HANDLERS_H
#define APP_API_HANDLERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "esp_http_server.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Битовая маска разрешённых HTTP-методов для формирования заголовка Allow (405).
 */
#define APP_API_METHOD_GET    (1U << 0)
#define APP_API_METHOD_POST   (1U << 1)
#define APP_API_METHOD_PATCH  (1U << 2)
#define APP_API_METHOD_DELETE (1U << 3)

/**
 * @brief Неблокирующий захват слота потоковой выгрузки файла с SD-карты.
 * @return true если слот успешно захвачен.
 */
bool app_api_try_acquire_sd_stream(void);

/**
 * @brief Освобождение слота потоковой выгрузки файла с SD-карты.
 */
void app_api_release_sd_stream(void);

/**
 * @brief Неблокирующий захват слота HTTP OTA обновления прошивки.
 * @return true если слот успешно захвачен.
 */
bool app_api_try_acquire_ota(void);

/**
 * @brief Освобождение слота HTTP OTA обновления прошивки.
 */
void app_api_release_ota(void);

/**
 * @brief Отправка JSON-ответа с заданным HTTP-статусом.
 * @note Функция ВСЕГДА освобождает переданный объект root через cJSON_Delete(root),
 *       включая ветки ошибок.
 * @param req Дескриптор HTTP-запроса.
 * @param status Строка HTTP-статуса (например, "200 OK", "202 Accepted").
 * @param root Корневой объект cJSON (владение передаётся функции).
 * @return esp_err_t ESP_OK при успешной отправке.
 */
esp_err_t app_api_send_json(httpd_req_t *req, const char *status, cJSON *root);

/**
 * @brief Отправка структурированной JSON-ошибки {"error":{"code":"...","message":"..."}}.
 * @param req Дескриптор HTTP-запроса.
 * @param status Строка HTTP-статуса (например, "400 Bad Request").
 * @param code Машиночитаемый код ошибки.
 * @param message Человекочитаемое описание ошибки.
 * @return esp_err_t ESP_OK при успешной отправке.
 */
esp_err_t app_api_send_error(httpd_req_t *req, const char *status, const char *code, const char *message);

/**
 * @brief Отправка ответа 204 No Content.
 * @param req Дескриптор HTTP-запроса.
 * @return esp_err_t ESP_OK при успешной отправке.
 */
esp_err_t app_api_send_no_content(httpd_req_t *req);

/**
 * @brief Чтение и парсинг JSON-тела запроса в heap-буфер.
 * При ошибках размера/формата отправляет клиенту 400 или 413 JSON-ошибку и возвращает ESP_FAIL.
 * @param req Дескриптор HTTP-запроса.
 * @param max_len Максимально допустимый размер тела запроса в байтах.
 * @param out_json Выходной указатель на распарсенный cJSON-объект (вызывающий должен вызвать cJSON_Delete).
 * @return esp_err_t ESP_OK при успехе, ESP_FAIL при ошибке (ответ 400/413/500 уже отправлен, если сокет жив).
 */
esp_err_t app_api_read_json_body(httpd_req_t *req, size_t max_len, cJSON **out_json);

/**
 * @brief Извлечение строкового query-параметра по ключу.
 * @param req Дескриптор HTTP-запроса.
 * @param key Имя параметра.
 * @param out Выходной буфер.
 * @param out_len Размер выходного буфера.
 * @return true если параметр найден и успешно скопирован.
 */
bool app_api_get_query_param(httpd_req_t *req, const char *key, char *out, size_t out_len);

/**
 * @brief Форматирование метки времени Unix UTC в строку ISO-8601 ("YYYY-MM-DDTHH:MM:SSZ").
 * @param ts Метка времени Unix (считается валидной при ts > 1577836800).
 * @param buf Выходной буфер (не менее 21 байта).
 * @param len Размер буфера.
 * @return true если метка времени валидна и отформатирована.
 */
bool app_api_format_iso8601(time_t ts, char *buf, size_t len);

/**
 * @brief Возвращает текстовое описание причины последней перезагрузки устройства.
 */
const char *app_api_reset_reason_str(void);

/**
 * @brief Планирование отложенной безопасной перезагрузки или отката OTA в отдельной FreeRTOS-задаче.
 * @param delay_ms Задержка перед перезагрузкой в мс.
 * @param is_rollback true для выполнения отката OTA.
 */
void app_api_schedule_reboot(uint32_t delay_ms, bool is_rollback);

/**
 * @brief Доменный роутер системных маршрутов, OTA и журналов.
 */
esp_err_t app_api_route_system(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled);

/**
 * @brief Доменный роутер маршрутов GNSS-мониторинга и GPX-писателя.
 */
esp_err_t app_api_route_gnss(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled);

/**
 * @brief Доменный роутер сетевых маршрутов (Wi-Fi, Wigle, FTP).
 */
esp_err_t app_api_route_network(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled);

/**
 * @brief Доменный роутер маршрутов SD-хранилища, файлов и конфигурации.
 */
esp_err_t app_api_route_storage(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled);

#ifdef __cplusplus
}
#endif

#endif // APP_API_HANDLERS_H
