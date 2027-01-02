/**
 * @file app_api.h
 * @brief Публичный интерфейс модульного REST API v1 и middleware аутентификации.
 */

#ifndef APP_API_H
#define APP_API_H

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Инициализация внутренних примитивов синхронизации REST API v1.
 * Безопасна при повторных вызовах и перезапусках httpd.
 * @return esp_err_t ESP_OK при успехе, ESP_ERR_NO_MEM при ошибке выделения семафоров.
 */
esp_err_t app_api_init(void);

/**
 * @brief Регистрация обработчиков маршрутов /api/v1 и всех вложенных путей на HTTP-сервере.
 * Занимает 7 слотов URI-обработчиков (требуется httpd_uri_match_wildcard).
 * @param server Дескриптор запущенного HTTP-сервера.
 * @return esp_err_t ESP_OK при успешной регистрации всех обработчиков.
 */
esp_err_t app_api_register_handlers(httpd_handle_t server);

/**
 * @brief Проверка, настроена ли хотя бы одна схема аутентификации
 * (пара Basic Auth логин/пароль или api_token).
 * @return true если авторизация сконфигурирована.
 */
bool app_api_is_auth_configured(void);

/**
 * @brief Проверка аутентификации входящего HTTP-запроса (Basic Auth / Bearer / X-API-Key).
 * Сравнение секретов выполняется за константное время.
 * @param req Дескриптор HTTP-запроса.
 * @return true если запрос авторизован.
 */
bool app_api_check_auth(httpd_req_t *req);

/**
 * @brief Отправка ответа 401 Unauthorized с заголовком WWW-Authenticate и JSON-телом ошибки.
 * @param req Дескриптор HTTP-запроса.
 * @return esp_err_t Результат отправки ответа.
 */
esp_err_t app_api_send_401(httpd_req_t *req);

/**
 * @brief Проверка, выполняется ли в данный момент HTTP OTA обновление прошивки.
 * @return true если процесс OTA активен.
 */
bool app_api_is_ota_in_progress(void);

#ifdef __cplusplus
}
#endif

#endif // APP_API_H
