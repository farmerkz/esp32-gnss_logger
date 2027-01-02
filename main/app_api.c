/**
 * @file app_api.c
 * @brief Маршрутизатор REST API v1, middleware аутентификации, CORS и общие хелперы.
 */

#include "app_api.h"
#include "app_api_handlers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_ota.h"
#include "app_sdcard.h"

static const char *TAG = "API_V1";

/* Семафоры конкурентных блокировок и защиты от повторного планирования перезагрузки */
static SemaphoreHandle_t s_sd_stream_sem = NULL;
static SemaphoreHandle_t s_ota_sem = NULL;
static SemaphoreHandle_t s_reboot_sem = NULL;

typedef struct {
    uint32_t delay_ms;
    bool is_rollback;
} reboot_params_t;

static reboot_params_t s_reboot_params = { 0 };

// ====================================================================================
// Вспомогательные функции безопасности и заголовков
// ====================================================================================

/**
 * @brief Сравнение строк за константное время (защита от атак по времени).
 */
static bool ct_streq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }

    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t max_len = (la > lb) ? la : lb;
    unsigned char diff = (unsigned char)((la != lb) ? 1 : 0);

    for (size_t i = 0; i < max_len; i++) {
        unsigned char ca = (i < la) ? (unsigned char)a[i] : 0;
        unsigned char cb = (i < lb) ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return (diff == 0);
}

/**
 * @brief Установка общих заголовков для всех ответов /api/v1 (кеш, версия, CORS).
 */
static void set_common_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-API-Version", "1");

    if (g_app_config.cors_origin[0] != '\0') {
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", g_app_config.cors_origin);
        httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, PATCH, DELETE, OPTIONS");
        httpd_resp_set_hdr(req, "Access-Control-Allow-Headers",
                           "Authorization, Content-Type, X-API-Key, X-Requested-With");
        httpd_resp_set_hdr(req, "Access-Control-Expose-Headers",
                           "Content-Disposition, X-Log-Source, X-API-Version");
        if (strcmp(g_app_config.cors_origin, "*") != 0) {
            httpd_resp_set_hdr(req, "Vary", "Origin");
        }
    }
}

/**
 * @brief Нормализация пути запроса: удаление query-строки и завершающего '/' (кроме "/api/v1").
 */
static bool normalize_path(const char *uri, char *out, size_t out_size)
{
    if (uri == NULL || out == NULL || out_size < 8) {
        return false;
    }

    const char *q = strchr(uri, '?');
    size_t len = (q != NULL) ? (size_t)(q - uri) : strlen(uri);
    if (len == 0 || len >= out_size) {
        return false;
    }

    memcpy(out, uri, len);
    out[len] = '\0';

    while (len > 7 && out[len - 1] == '/') {
        out[--len] = '\0';
    }
    return true;
}

/**
 * @brief Построение строки заголовка Allow по битовой маске методов.
 */
static void build_allow_header(uint32_t mask, char *out, size_t out_size)
{
    size_t pos = 0;
    out[0] = '\0';

    const struct {
        uint32_t bit;
        const char *name;
    } methods[] = {
        { APP_API_METHOD_GET,    "GET" },
        { APP_API_METHOD_POST,   "POST" },
        { APP_API_METHOD_PATCH,  "PATCH" },
        { APP_API_METHOD_DELETE, "DELETE" },
    };

    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        if (mask & methods[i].bit) {
            int n = snprintf(out + pos, out_size - pos, "%s%s", (pos > 0) ? ", " : "", methods[i].name);
            if (n > 0 && (size_t)n < out_size - pos) {
                pos += (size_t)n;
            }
        }
    }
    snprintf(out + pos, out_size - pos, "%sOPTIONS", (pos > 0) ? ", " : "");
}

// ====================================================================================
// Инициализация и конкурентные блокировки
// ====================================================================================

esp_err_t app_api_init(void)
{
    if (s_sd_stream_sem == NULL) {
        s_sd_stream_sem = xSemaphoreCreateBinary();
        if (s_sd_stream_sem == NULL) {
            ESP_LOGE(TAG, "Failed to create SD stream semaphore");
            return ESP_ERR_NO_MEM;
        }
        xSemaphoreGive(s_sd_stream_sem);
    }

    if (s_ota_sem == NULL) {
        s_ota_sem = xSemaphoreCreateBinary();
        if (s_ota_sem == NULL) {
            ESP_LOGE(TAG, "Failed to create OTA semaphore");
            return ESP_ERR_NO_MEM;
        }
        xSemaphoreGive(s_ota_sem);
    }

    if (s_reboot_sem == NULL) {
        s_reboot_sem = xSemaphoreCreateBinary();
        if (s_reboot_sem == NULL) {
            ESP_LOGE(TAG, "Failed to create reboot guard semaphore");
            return ESP_ERR_NO_MEM;
        }
        xSemaphoreGive(s_reboot_sem);
    }

    return ESP_OK;
}

bool app_api_try_acquire_sd_stream(void)
{
    return (s_sd_stream_sem != NULL) && (xSemaphoreTake(s_sd_stream_sem, 0) == pdTRUE);
}

void app_api_release_sd_stream(void)
{
    if (s_sd_stream_sem != NULL) {
        xSemaphoreGive(s_sd_stream_sem);
    }
}

bool app_api_try_acquire_ota(void)
{
    return (s_ota_sem != NULL) && (xSemaphoreTake(s_ota_sem, 0) == pdTRUE);
}

void app_api_release_ota(void)
{
    if (s_ota_sem != NULL) {
        xSemaphoreGive(s_ota_sem);
    }
}

bool app_api_is_ota_in_progress(void)
{
    return (s_ota_sem != NULL) && (uxSemaphoreGetCount(s_ota_sem) == 0);
}

// ====================================================================================
// Аутентификация
// ====================================================================================

bool app_api_is_auth_configured(void)
{
    bool basic_ok = (g_app_config.webserver_user[0] != '\0') &&
                    (g_app_config.webserver_passwd[0] != '\0');
    bool token_ok = (g_app_config.api_token[0] != '\0');
    return basic_ok || token_ok;
}

bool app_api_check_auth(httpd_req_t *req)
{
    bool basic_configured = (g_app_config.webserver_user[0] != '\0') &&
                            (g_app_config.webserver_passwd[0] != '\0');
    bool token_configured = (g_app_config.api_token[0] != '\0');

    if (!basic_configured && !token_configured) {
        return false;
    }

    /* Проверяем заголовок Authorization без усечения буфера */
    size_t auth_len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (auth_len > 0 && auth_len < 256) {
        char auth_hdr[256] = { 0 };
        if (httpd_req_get_hdr_value_str(req, "Authorization", auth_hdr, sizeof(auth_hdr)) == ESP_OK) {
            if (basic_configured && strncmp(auth_hdr, "Basic ", 6) == 0) {
                char user_pass[128] = { 0 };
                int up_len = snprintf(user_pass, sizeof(user_pass), "%s:%s",
                                      g_app_config.webserver_user, g_app_config.webserver_passwd);
                if (up_len > 0 && (size_t)up_len < sizeof(user_pass)) {
                    unsigned char expected_b64[192] = { 0 };
                    size_t olen = 0;
                    if (mbedtls_base64_encode(expected_b64, sizeof(expected_b64) - 1, &olen,
                                              (const unsigned char *)user_pass, (size_t)up_len) == 0) {
                        expected_b64[olen] = '\0';
                        if (ct_streq(auth_hdr + 6, (const char *)expected_b64)) {
                            return true;
                        }
                    }
                }
            }

            if (token_configured && strncmp(auth_hdr, "Bearer ", 7) == 0) {
                if (ct_streq(auth_hdr + 7, g_app_config.api_token)) {
                    return true;
                }
            }
        }
    }

    /* Альтернативная передача API-токена через заголовок X-API-Key */
    if (token_configured) {
        size_t key_len = httpd_req_get_hdr_value_len(req, "X-API-Key");
        if (key_len > 0 && key_len < 128) {
            char api_key[128] = { 0 };
            if (httpd_req_get_hdr_value_str(req, "X-API-Key", api_key, sizeof(api_key)) == ESP_OK) {
                if (ct_streq(api_key, g_app_config.api_token)) {
                    return true;
                }
            }
        }
    }

    return false;
}

esp_err_t app_api_send_401(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32 GNSS Logger\"");
    return app_api_send_error(req, "401 Unauthorized", "UNAUTHORIZED", "Authentication required");
}

// ====================================================================================
// Общие хелперы ответов, чтения тела, query, времени и перезагрузки
// ====================================================================================

esp_err_t app_api_send_json(httpd_req_t *req, const char *status, cJSON *root)
{
    if (root == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "{\"error\":{\"code\":\"INTERNAL_ERROR\",\"message\":\"Out of memory\"}}");
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (body == NULL) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "{\"error\":{\"code\":\"INTERNAL_ERROR\",\"message\":\"JSON serialization failed\"}}");
    }

    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_send(req, body, (ssize_t)strlen(body));
    cJSON_free(body);
    return err;
}

esp_err_t app_api_send_error(httpd_req_t *req, const char *status, const char *code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *err_obj = (root != NULL) ? cJSON_CreateObject() : NULL;
    if (root == NULL || err_obj == NULL) {
        if (root != NULL) {
            cJSON_Delete(root);
        }
        httpd_resp_set_status(req, status);
        httpd_resp_set_type(req, "application/json; charset=utf-8");
        return httpd_resp_sendstr(req, "{\"error\":{\"code\":\"INTERNAL_ERROR\",\"message\":\"Out of memory\"}}");
    }

    cJSON_AddStringToObject(err_obj, "code", code ? code : "ERROR");
    cJSON_AddStringToObject(err_obj, "message", message ? message : "Request failed");
    cJSON_AddItemToObject(root, "error", err_obj);
    return app_api_send_json(req, status, root);
}

esp_err_t app_api_send_no_content(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t app_api_read_json_body(httpd_req_t *req, size_t max_len, cJSON **out_json)
{
    if (out_json == NULL) {
        return ESP_FAIL;
    }
    *out_json = NULL;

    if (req->content_len <= 0) {
        app_api_send_error(req, "400 Bad Request", "EMPTY_BODY", "Request body must not be empty");
        return ESP_FAIL;
    }
    if ((size_t)req->content_len > max_len) {
        app_api_send_error(req, "413 Payload Too Large", "PAYLOAD_TOO_LARGE", "Request body exceeds limit");
        return ESP_FAIL;
    }

    size_t total_len = (size_t)req->content_len;
    char *buf = (char *)malloc(total_len + 1);
    if (buf == NULL) {
        app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
        return ESP_FAIL;
    }

    size_t cur_len = 0;
    int timeout_retries = 0;
    while (cur_len < total_len) {
        int received = httpd_req_recv(req, buf + cur_len, total_len - cur_len);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeout_retries <= 5) {
                continue;
            }
            free(buf);
            app_api_send_error(req, "408 Request Timeout", "TIMEOUT", "Timed out reading request body");
            return ESP_FAIL;
        }
        if (received <= 0) {
            free(buf);
            app_api_send_error(req, "400 Bad Request", "RECV_ERROR", "Failed to read request body");
            return ESP_FAIL;
        }
        timeout_retries = 0;
        cur_len += (size_t)received;
    }
    buf[total_len] = '\0';

    cJSON *parsed = cJSON_Parse(buf);
    free(buf);

    if (parsed == NULL || !cJSON_IsObject(parsed)) {
        if (parsed != NULL) {
            cJSON_Delete(parsed);
        }
        app_api_send_error(req, "400 Bad Request", "INVALID_JSON", "Body must be a valid JSON object");
        return ESP_FAIL;
    }

    *out_json = parsed;
    return ESP_OK;
}

bool app_api_get_query_param(httpd_req_t *req, const char *key, char *out, size_t out_len)
{
    if (req == NULL || key == NULL || out == NULL || out_len == 0) {
        return false;
    }
    out[0] = '\0';

    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0) {
        return false;
    }

    char stack_buf[192];
    char *qbuf = stack_buf;
    bool heap_alloc = false;

    if (qlen >= sizeof(stack_buf)) {
        if (qlen >= 1024) {
            return false;
        }
        qbuf = (char *)malloc(qlen + 1);
        if (qbuf == NULL) {
            return false;
        }
        heap_alloc = true;
    }

    bool ok = false;
    if (httpd_req_get_url_query_str(req, qbuf, qlen + 1) == ESP_OK) {
        if (httpd_query_key_value(qbuf, key, out, out_len) == ESP_OK) {
            ok = true;
        }
    }

    if (heap_alloc) {
        free(qbuf);
    }
    return ok;
}

bool app_api_format_iso8601(time_t ts, char *buf, size_t len)
{
    if (buf == NULL || len < 21 || ts <= 1577836800) {
        if (buf != NULL && len > 0) {
            buf[0] = '\0';
        }
        return false;
    }

    struct tm utc_tm;
    if (gmtime_r(&ts, &utc_tm) == NULL) {
        buf[0] = '\0';
        return false;
    }
    return (strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &utc_tm) > 0);
}

const char *app_api_reset_reason_str(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    switch (reason) {
        case ESP_RST_POWERON:   return "Включение питания";
        case ESP_RST_EXT:       return "Внешний сброс (Reset)";
        case ESP_RST_SW:        return "Программная перезагрузка";
        case ESP_RST_PANIC:     return "Аппаратное исключение (Паника)";
        case ESP_RST_INT_WDT:   return "Watchdog прерывания";
        case ESP_RST_TASK_WDT:  return "Watchdog задачи";
        case ESP_RST_WDT:       return "Watchdog таймер";
        case ESP_RST_DEEPSLEEP: return "Выход из Deep Sleep";
        case ESP_RST_BROWNOUT:  return "Просадка напряжения (Brownout)";
        case ESP_RST_SDIO:      return "Перезагрузка по SDIO";
        case ESP_RST_UNKNOWN:
        default:                return "Неизвестно";
    }
}

static void reboot_task(void *pvParameters)
{
    reboot_params_t params = *(const reboot_params_t *)pvParameters;
    uint32_t delay_ms = (params.delay_ms > 0) ? params.delay_ms : 1000;
    vTaskDelay(pdMS_TO_TICKS(delay_ms));

    if (params.is_rollback) {
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;

        /* Закрываем файлы и размонтируем SD до начала процедуры отката */
        app_system_prepare_reboot();
        if (running != NULL &&
            esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
            ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            app_ota_mark_invalid_and_reboot();
        } else {
            const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
            if (next != NULL && esp_ota_set_boot_partition(next) == ESP_OK) {
                app_system_safe_reboot();
            }
            app_ota_mark_invalid_and_reboot();
        }
    }

    app_system_safe_reboot();
}

void app_api_schedule_reboot(uint32_t delay_ms, bool is_rollback)
{
    if (s_reboot_sem != NULL && xSemaphoreTake(s_reboot_sem, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Reboot/rollback task already scheduled");
        return;
    }

    s_reboot_params.delay_ms = (delay_ms > 0) ? delay_ms : 1000;
    s_reboot_params.is_rollback = is_rollback;

    const char *task_name = is_rollback ? "rollback_task" : "reboot_task";
    if (xTaskCreate(reboot_task, task_name, 3072, &s_reboot_params, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create %s", task_name);
        if (s_reboot_sem != NULL) {
            xSemaphoreGive(s_reboot_sem);
        }
    }
}

// ====================================================================================
// Единый диспетчер /api/v1 и /api/v1/*
// ====================================================================================

static esp_err_t api_v1_dispatch_handler(httpd_req_t *req)
{
    set_common_headers(req);

    if (req->method == HTTP_OPTIONS) {
        return app_api_send_no_content(req);
    }

    if (!app_api_check_auth(req)) {
        return app_api_send_401(req);
    }

    char path[192];
    if (!normalize_path(req->uri, path, sizeof(path))) {
        return app_api_send_error(req, "404 Not Found", "NOT_FOUND", "Endpoint not found");
    }

    uint32_t allowed_mask = 0;
    bool handled = false;
    esp_err_t err = ESP_OK;

    typedef esp_err_t (*route_fn_t)(httpd_req_t *, const char *, uint32_t *, bool *);
    static const route_fn_t routers[] = {
        app_api_route_system,
        app_api_route_gnss,
        app_api_route_network,
        app_api_route_storage,
    };

    for (size_t i = 0; i < sizeof(routers) / sizeof(routers[0]); i++) {
        err = routers[i](req, path, &allowed_mask, &handled);
        if (handled) {
            return err;
        }
    }

    if (allowed_mask != 0) {
        char allow_hdr[64];
        build_allow_header(allowed_mask, allow_hdr, sizeof(allow_hdr));
        httpd_resp_set_hdr(req, "Allow", allow_hdr);
        return app_api_send_error(req, "405 Method Not Allowed", "METHOD_NOT_ALLOWED",
                                  "HTTP method is not allowed for this endpoint");
    }

    return app_api_send_error(req, "404 Not Found", "NOT_FOUND", "Endpoint not found");
}

esp_err_t app_api_register_handlers(httpd_handle_t server)
{
    if (server == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    // Явная регистрация /api/v1 (wildcard не совпадает с путём без слэша)
    const httpd_uri_t uris[] = {
        { .uri = "/api/v1",   .method = HTTP_GET,     .handler = api_v1_dispatch_handler, .user_ctx = NULL },
        { .uri = "/api/v1",   .method = HTTP_OPTIONS, .handler = api_v1_dispatch_handler, .user_ctx = NULL },
        { .uri = "/api/v1/*", .method = HTTP_GET,     .handler = api_v1_dispatch_handler, .user_ctx = NULL },
        { .uri = "/api/v1/*", .method = HTTP_POST,    .handler = api_v1_dispatch_handler, .user_ctx = NULL },
        { .uri = "/api/v1/*", .method = HTTP_PATCH,   .handler = api_v1_dispatch_handler, .user_ctx = NULL },
        { .uri = "/api/v1/*", .method = HTTP_DELETE,  .handler = api_v1_dispatch_handler, .user_ctx = NULL },
        { .uri = "/api/v1/*", .method = HTTP_OPTIONS, .handler = api_v1_dispatch_handler, .user_ctx = NULL },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        esp_err_t err = httpd_register_uri_handler(server, &uris[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register URI %s (method=%d): %s",
                     uris[i].uri, uris[i].method, esp_err_to_name(err));
            return err;
        }
    }

    return ESP_OK;
}
