/**
 * @file app_ftp.c
 * @brief Легковесная реализация FTP клиента на чистых BSD сокетах с обработкой ошибок.
 *
 * Логика управления подключением к Wi-Fi:
 *  - Как только модуль сканирования app_wigle обнаруживает целевую AP, app_wifi
 *    устанавливает и удерживает соединение, пока точка доступа остаётся в зоне
 *    видимости (или до превышения числа неудачных попыток с переходом в BACKOFF).
 *  - При активном веб-сервере (webserver_enable=true + логин/пароль заданы)
 *    HTTP-сервер автоматически запускается на время активного Wi-Fi соединения.
 *  - Каждые 30 секунд задача FTP проверяет наличие файлов в папках .rd и при
 *    активном соединении Wi-Fi выполняет их отгрузку (веб-сервер не блокирует FTP).
 *
 * Совместимость: ProFTPD (поддерживает многострочные ответы 220-, PASV, RNFR/RNTO).
 */

#include "app_ftp.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "app_config.h"
#include "app_sdcard.h"
#include "app_wifi.h"
#include "app_buzzer.h"
#include "app_webserver.h"

static const char *TAG = "FTP";

static volatile bool s_ftp_shutdown = false;
static volatile bool s_ftp_busy = false;
static TaskHandle_t s_ftp_task_handle = NULL;
static SemaphoreHandle_t s_ftp_stat_mutex = NULL;
static volatile bool s_ftp_force_sync = false;
static app_ftp_status_t s_ftp_status = {0};

/* Запись короткого текста ошибки FTP-сессии в выходной буфер */
static void set_ftp_err(char *err_buf, size_t err_len, const char *fmt, ...)
{
    if (err_buf == NULL || err_len == 0) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    vsnprintf(err_buf, err_len, fmt, args);
    va_end(args);
}

/* =========================================================================
 * Вспомогательные функции FTP протокола
 * ========================================================================= */

/**
 * @brief Чтение одного полного FTP-ответа из сокета.
 *
 * Протокол FTP допускает многострочные ответы (RFC 959):
 *   - Промежуточные строки: "NNN-текст\r\n"
 *   - Финальная строка:     "NNN текст\r\n"  (пробел после кода вместо '-')
 *
 * ProFTPD использует многострочное приветствие 220-, поэтому необходимо
 * читать в цикле до получения финальной строки "NNN ".
 *
 * @param sock    Дескриптор управляющего сокета.
 * @param buf     Буфер для ответа.
 * @param buf_len Размер буфера.
 * @return Числовой код FTP-ответа (например 220, 331, 230) или -1 при ошибке.
 */
/* Контекст передачи файла, выделяемый в heap для разгрузки стека ftp_task */
typedef struct {
    char buf[1024];
    char cmd[1024];
    char file_buf[2048];
    char name_without_ext[300];
    char partial_name[512];
    char final_name[512];
} ftp_transfer_ctx_t;

/**
 * @brief Надёжная отправка всех байт буфера в сокет (обработка частичных write).
 */
static bool send_all(int sock, const void *data, size_t len)
{
    const uint8_t *ptr = (const uint8_t *)data;
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = write(sock, ptr + sent, len - sent);
        if (n <= 0) {
            ESP_LOGE(TAG, "send_all write error: n=%d errno=%d", (int)n, errno);
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static int ftp_read_response(int sock, char *buf, size_t buf_len)
{
    memset(buf, 0, buf_len);
    size_t total = 0;
    int    multiline_code = -1;
    size_t scan_offset = 0;

    while (true) {
        if (total >= buf_len - 1) {
            /* Буфер заполнен при очень длинном баннере — сохраняем хвост незавершённой строки */
            char *last_nl = NULL;
            for (size_t i = total; i > 0; i--) {
                if (buf[i - 1] == '\n') {
                    last_nl = buf + i - 1;
                    break;
                }
            }
            if (last_nl != NULL) {
                size_t rem = (buf + total) - (last_nl + 1);
                memmove(buf, last_nl + 1, rem);
                total = rem;
            } else {
                total = 0;
            }
            scan_offset = 0;
            buf[total] = '\0';
        }

        int n = read(sock, buf + total, buf_len - 1 - total);
        if (n <= 0) {
            ESP_LOGE(TAG, "ftp_read_response: read error n=%d errno=%d", n, errno);
            return -1;
        }
        total += (size_t)n;
        buf[total] = '\0';

        /* Анализируем завершённые строки по RFC 959:
         *  - "NNN-..." открывает многострочный ответ
         *  - "NNN ..." завершает ответ (код должен совпадать со стартовым) */
        char *line = buf + scan_offset;
        while (line < buf + total) {
            char *eol = memchr(line, '\n', (buf + total) - line);
            if (!eol) {
                break;
            }

            if ((eol - line) >= 4 &&
                line[0] >= '0' && line[0] <= '9' &&
                line[1] >= '0' && line[1] <= '9' &&
                line[2] >= '0' && line[2] <= '9') {
                int parsed = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
                if (line[3] == '-' && multiline_code < 0) {
                    multiline_code = parsed;
                } else if (line[3] == ' ') {
                    if (multiline_code < 0 || parsed == multiline_code) {
                        return parsed;
                    }
                }
            }
            line = eol + 1;
        }
        scan_offset = (size_t)(line - buf);
    }
}

/**
 * @brief Отправка FTP-команды и чтение ответа сервера.
 */
static int send_cmd(int sock, const char *cmd, char *buf, size_t buf_len)
{
    if (!send_all(sock, cmd, strlen(cmd))) {
        return -1;
    }
    return ftp_read_response(sock, buf, buf_len);
}

/**
 * @brief Парсинг адреса и порта из ответа PASV (формат RFC 959).
 * @param resp     Строка ответа 227 от сервера.
 * @param ip_out   Буфер для IPv4 адреса (минимум 16 байт).
 * @param port_out Указатель для записи номера порта.
 * @return true при успешном разборе.
 */
static bool parse_pasv_response(const char *resp, char *ip_out, int *port_out)
{
    const char *start = strchr(resp, '(');
    if (!start) return false;
    start++;
    int h1, h2, h3, h4, p1, p2;
    if (sscanf(start, "%d,%d,%d,%d,%d,%d", &h1, &h2, &h3, &h4, &p1, &p2) == 6) {
        snprintf(ip_out, 16, "%d.%d.%d.%d", h1, h2, h3, h4);
        *port_out = p1 * 256 + p2;
        return true;
    }
    return false;
}

/**
 * @brief Отправка одного файла на FTP сервер с атомарной загрузкой через .partial.
 *
 * Алгоритм:
 *  1. TCP-соединение с управляющим сокетом → приветствие 220.
 *  2. Аутентификация USER/PASS.
 *  3. TYPE I (бинарный режим).
 *  4. PASV → разбор адреса/порта → TCP-соединение с сокетом данных.
 *  5. STOR <имя>.partial → ожидание 125/150 → передача данных файла.
 *  6. Закрытие сокета данных → ожидание 226 Transfer complete.
 *  7. RNFR / RNTO — переименование из .partial в финальное имя.
 *  8. QUIT.
 *
 * fopen выполняется под мьютексом g_sd_mutex; fread — без (файл в .rd только читается).
 *
 * @param local_path      Полный путь к файлу на SD-карте.
 * @param remote_filename Имя файла на FTP сервере (без пути).
 * @return true при успешной отправке.
 */
static bool app_ftp_send_file(const char *local_path, const char *remote_filename,
                              char *err_buf, size_t err_len)
{
    if (err_buf != NULL && err_len > 0) {
        err_buf[0] = '\0';
    }
    if (s_ftp_shutdown || g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        set_ftp_err(err_buf, err_len, "SD unavailable or shutdown");
        return false;
    }

    ftp_transfer_ctx_t *ctx = (ftp_transfer_ctx_t *)malloc(sizeof(ftp_transfer_ctx_t));
    if (ctx == NULL) {
        ESP_LOGE(TAG, "Failed to allocate FTP transfer context");
        set_ftp_err(err_buf, err_len, "Out of memory");
        return false;
    }

    s_ftp_busy = true;
    int ctrl_sock = -1;
    int data_sock = -1;
    FILE *f = NULL;
    bool send_ok = false;
    int code = -1;

    ESP_LOGI(TAG, "FTP: Connecting to %s:%u for '%s' -> '%s'",
             g_app_config.ftp_address, (unsigned)g_app_config.ftp_port,
             local_path, remote_filename);

    /* ----------------------------------------------------------------
     * Шаг 1: Резолвинг хоста (IP или DNS) и подключение управляющего сокета
     * ---------------------------------------------------------------- */
    char port_str[12];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)g_app_config.ftp_port);

    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int gai_err = getaddrinfo(g_app_config.ftp_address, port_str, &hints, &res);
    if (gai_err != 0 || res == NULL) {
        ESP_LOGE(TAG, "getaddrinfo('%s':%s) failed: err=%d",
                 g_app_config.ftp_address, port_str, gai_err);
        set_ftp_err(err_buf, err_len, "DNS failed (err=%d)", gai_err);
        goto cleanup;
    }

    ctrl_sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (ctrl_sock < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        set_ftp_err(err_buf, err_len, "Socket failed (errno=%d)", errno);
        freeaddrinfo(res);
        goto cleanup;
    }

    /* Таймаут 10 сек — достаточно для медленных сетей */
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(ctrl_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(ctrl_sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(ctrl_sock, res->ai_addr, res->ai_addrlen) < 0) {
        ESP_LOGE(TAG, "connect() to %s:%d failed: errno=%d",
                 g_app_config.ftp_address, g_app_config.ftp_port, errno);
        set_ftp_err(err_buf, err_len, "Connect failed (errno=%d)", errno);
        freeaddrinfo(res);
        goto cleanup;
    }
    freeaddrinfo(res);

    /* ----------------------------------------------------------------
     * Шаг 2: Читаем приветствие сервера (220 / 220-)
     * ---------------------------------------------------------------- */
    code = ftp_read_response(ctrl_sock, ctx->buf, sizeof(ctx->buf));
    if (code != 220) {
        ESP_LOGE(TAG, "FTP greeting failed, code=%d, resp='%.120s'", code, ctx->buf);
        set_ftp_err(err_buf, err_len, "Greeting failed (code=%d)", code);
        goto cleanup;
    }
    ESP_LOGI(TAG, "FTP: Greeting 220 received");

    /* ----------------------------------------------------------------
     * Шаг 3: Аутентификация USER / PASS
     * ---------------------------------------------------------------- */
    snprintf(ctx->cmd, sizeof(ctx->cmd), "USER %s\r\n", g_app_config.ftp_user);
    code = send_cmd(ctrl_sock, ctx->cmd, ctx->buf, sizeof(ctx->buf));
    if (code != 331) {
        ESP_LOGE(TAG, "USER '%s' rejected, code=%d, resp='%.80s'",
                 g_app_config.ftp_user, code, ctx->buf);
        set_ftp_err(err_buf, err_len, "Auth USER failed (code=%d)", code);
        goto cleanup;
    }

    snprintf(ctx->cmd, sizeof(ctx->cmd), "PASS %s\r\n", g_app_config.ftp_passwd);
    code = send_cmd(ctrl_sock, ctx->cmd, ctx->buf, sizeof(ctx->buf));
    if (code != 230) {
        ESP_LOGE(TAG, "PASS rejected (wrong credentials?), code=%d, resp='%.80s'",
                 code, ctx->buf);
        set_ftp_err(err_buf, err_len, "Auth PASS failed (code=%d)", code);
        goto cleanup;
    }
    ESP_LOGI(TAG, "FTP: Logged in (220/230)");

    /* ----------------------------------------------------------------
     * Шаг 4: Бинарный режим TYPE I
     * ---------------------------------------------------------------- */
    code = send_cmd(ctrl_sock, "TYPE I\r\n", ctx->buf, sizeof(ctx->buf));
    if (code != 200) {
        ESP_LOGW(TAG, "TYPE I: unexpected code=%d (продолжаем)", code);
    }

    /* ----------------------------------------------------------------
     * Шаг 5: Пассивный режим PASV → подключение к сокету данных
     * ---------------------------------------------------------------- */
    code = send_cmd(ctrl_sock, "PASV\r\n", ctx->buf, sizeof(ctx->buf));
    if (code != 227) {
        ESP_LOGE(TAG, "PASV failed, code=%d, resp='%.80s'", code, ctx->buf);
        set_ftp_err(err_buf, err_len, "PASV failed (code=%d)", code);
        goto cleanup;
    }

    char data_ip[16];
    int  data_port = 0;
    if (!parse_pasv_response(ctx->buf, data_ip, &data_port)) {
        ESP_LOGE(TAG, "PASV parse failed, resp='%.80s'", ctx->buf);
        set_ftp_err(err_buf, err_len, "PASV parse failed");
        goto cleanup;
    }
    ESP_LOGI(TAG, "FTP: PASV %s:%d", data_ip, data_port);

    data_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (data_sock < 0) {
        ESP_LOGE(TAG, "data socket() failed: errno=%d", errno);
        set_ftp_err(err_buf, err_len, "Data socket failed (errno=%d)", errno);
        goto cleanup;
    }
    setsockopt(data_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(data_sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in data_addr;
    memset(&data_addr, 0, sizeof(data_addr));
    data_addr.sin_family = AF_INET;
    data_addr.sin_port   = htons(data_port);
    if (inet_pton(AF_INET, data_ip, &data_addr.sin_addr) != 1) {
        ESP_LOGE(TAG, "Invalid PASV IP address: '%s'", data_ip);
        set_ftp_err(err_buf, err_len, "Invalid PASV IP");
        goto cleanup;
    }

    if (connect(data_sock, (struct sockaddr *)&data_addr, sizeof(data_addr)) < 0) {
        ESP_LOGE(TAG, "data connect() to %s:%d failed: errno=%d",
                 data_ip, data_port, errno);
        set_ftp_err(err_buf, err_len, "Data connect failed (errno=%d)", errno);
        goto cleanup;
    }

    /* ----------------------------------------------------------------
     * Шаг 6: STOR — загрузка во временный .partial файл
     * ---------------------------------------------------------------- */
    const char *ext = strrchr(remote_filename, '.');
    ctx->name_without_ext[0] = '\0';
    if (ext != NULL) {
        size_t name_len = (size_t)(ext - remote_filename);
        if (name_len >= sizeof(ctx->name_without_ext)) {
            name_len = sizeof(ctx->name_without_ext) - 1;
        }
        memcpy(ctx->name_without_ext, remote_filename, name_len);
        ctx->name_without_ext[name_len] = '\0';
    } else {
        strncpy(ctx->name_without_ext, remote_filename, sizeof(ctx->name_without_ext) - 1);
        ctx->name_without_ext[sizeof(ctx->name_without_ext) - 1] = '\0';
        ext = "";
    }

    snprintf(ctx->partial_name, sizeof(ctx->partial_name), "%s-%s%s.partial",
             ctx->name_without_ext, g_app_config.module_id, ext);

    snprintf(ctx->cmd, sizeof(ctx->cmd), "STOR %s\r\n", ctx->partial_name);
    code = send_cmd(ctrl_sock, ctx->cmd, ctx->buf, sizeof(ctx->buf));
    if (code != 125 && code != 150) {
        ESP_LOGE(TAG, "STOR '%s' rejected, code=%d, resp='%.80s'",
                 ctx->partial_name, code, ctx->buf);
        set_ftp_err(err_buf, err_len, "STOR rejected (code=%d)", code);
        goto cleanup;
    }
    ESP_LOGI(TAG, "FTP: STOR '%s' accepted (%d)", ctx->partial_name, code);

    /* ----------------------------------------------------------------
     * Шаг 7: Открытие файла и чтение чанками строго под g_sd_mutex
     * ---------------------------------------------------------------- */
    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (!s_ftp_shutdown && app_sdcard_is_mounted()) {
        f = fopen(local_path, "rb");
    }
    xSemaphoreGive(g_sd_mutex);

    if (f == NULL) {
        ESP_LOGE(TAG, "fopen('%s') failed: errno=%d", local_path, errno);
        set_ftp_err(err_buf, err_len, "File open failed (errno=%d)", errno);
        goto cleanup;
    }

    ESP_LOGI(TAG, "FTP: Opened file '%s' for uploading", local_path);
    send_ok = true;
    size_t total_bytes_sent = 0;

    while (true) {
        size_t r = 0;
        bool read_err = false;
        bool aborted = false;

        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        if (s_ftp_shutdown || !app_sdcard_is_mounted()) {
            aborted = true;
        } else {
            r = fread(ctx->file_buf, 1, sizeof(ctx->file_buf), f);
            if (r == 0) {
                read_err = (ferror(f) != 0);
            }
        }
        xSemaphoreGive(g_sd_mutex);

        if (aborted) {
            ESP_LOGW(TAG, "FTP: Read aborted due to shutdown/unmount on '%s'", local_path);
            set_ftp_err(err_buf, err_len, "Read aborted (shutdown/unmount)");
            send_ok = false;
            break;
        }

        if (r == 0) {
            if (read_err) {
                ESP_LOGE(TAG, "fread error on '%s'", local_path);
                set_ftp_err(err_buf, err_len, "File read error");
                send_ok = false;
            }
            break;
        }

        if (!send_all(data_sock, ctx->file_buf, r)) {
            set_ftp_err(err_buf, err_len, "Data send failed (errno=%d)", errno);
            send_ok = false;
            break;
        }
        total_bytes_sent += r;
    }

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (app_sdcard_is_mounted()) {
        if (ferror(f) != 0) {
            if (send_ok) {
                set_ftp_err(err_buf, err_len, "File read error on close");
            }
            send_ok = false;
        }
        fclose(f);
    } else {
        if (send_ok) {
            set_ftp_err(err_buf, err_len, "SD unmounted on close");
        }
        send_ok = false;
    }
    f = NULL;
    xSemaphoreGive(g_sd_mutex);

    ESP_LOGI(TAG, "FTP: Sent %zu bytes for '%s', awaiting 226/250", total_bytes_sent, local_path);

    close(data_sock);
    data_sock = -1;

    /* ----------------------------------------------------------------
     * Шаг 8: Ожидаем ответ 226 (или 250) Transfer complete
     * ---------------------------------------------------------------- */
    code = ftp_read_response(ctrl_sock, ctx->buf, sizeof(ctx->buf));
    ESP_LOGI(TAG, "FTP: Transfer response code=%d", code);
    if (code != 226 && code != 250) {
        ESP_LOGE(TAG, "After data transfer: expected 226/250, got code=%d, resp='%.80s'",
                 code, ctx->buf);
        if (send_ok) {
            set_ftp_err(err_buf, err_len, "Bad 226 response (code=%d)", code);
        }
        send_ok = false;
    }

    /* ----------------------------------------------------------------
     * Шаг 9: Переименовываем .partial → финальное имя
     * ---------------------------------------------------------------- */
    if (send_ok) {
        snprintf(ctx->final_name, sizeof(ctx->final_name), "%s-%s%s",
                 ctx->name_without_ext, g_app_config.module_id, ext);

        snprintf(ctx->cmd, sizeof(ctx->cmd), "RNFR %s\r\n", ctx->partial_name);
        code = send_cmd(ctrl_sock, ctx->cmd, ctx->buf, sizeof(ctx->buf));
        if (code != 350) {
            ESP_LOGW(TAG, "RNFR '%s' failed, code=%d", ctx->partial_name, code);
            set_ftp_err(err_buf, err_len, "RNFR failed (code=%d)", code);
            send_ok = false;
        } else {
            snprintf(ctx->cmd, sizeof(ctx->cmd), "RNTO %s\r\n", ctx->final_name);
            code = send_cmd(ctrl_sock, ctx->cmd, ctx->buf, sizeof(ctx->buf));
            if (code != 250) {
                ESP_LOGW(TAG, "RNTO '%s' failed, code=%d", ctx->final_name, code);
                set_ftp_err(err_buf, err_len, "RNTO failed (code=%d)", code);
                send_ok = false;
            } else {
                ESP_LOGI(TAG, "Remote rename: '%s' -> '%s'", ctx->partial_name, ctx->final_name);
            }
        }
    }

    /* ----------------------------------------------------------------
     * Шаг 10: Завершение сессии
     * ---------------------------------------------------------------- */
    send_cmd(ctrl_sock, "QUIT\r\n", ctx->buf, sizeof(ctx->buf));

cleanup:
    if (f != NULL) {
        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        if (app_sdcard_is_mounted()) {
            fclose(f);
        }
        f = NULL;
        xSemaphoreGive(g_sd_mutex);
    }
    if (data_sock >= 0) {
        close(data_sock);
    }
    if (ctrl_sock >= 0) {
        close(ctrl_sock);
    }
    free(ctx);
    s_ftp_busy = false;
    return send_ok;
}

/* =========================================================================
 * Вспомогательные функции работы с директориями
 * ========================================================================= */

/**
 * @brief Проверяет наличие файлов в указанной директории.
 *        Полный цикл opendir/readdir/closedir выполняется под мьютексом (§3.5).
 * @param dir_path Путь к директории.
 * @return true если в директории есть хотя бы один файл.
 */
static bool has_files_in_dir(const char *dir_path)
{
    if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        return false;
    }

    bool found = false;
    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (app_sdcard_is_mounted()) {
        DIR *dir = opendir(dir_path);
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL) {
                if (entry->d_type == DT_REG) {
                    found = true;
                    break;
                }
            }
            closedir(dir);
        }
    }
    xSemaphoreGive(g_sd_mutex);
    return found;
}

/**
 * @brief Проверяет наличие файлов, готовых к FTP-отгрузке (в папках .rd).
 *        Учитывает флаги gps_send / wifi_send из конфигурации.
 * @return true если хотя бы один файл ожидает отправки.
 */
static bool has_files_for_upload(void)
{
    if (g_app_config.gps_send && has_files_in_dir(DIR_GPS_RD)) {
        return true;
    }
    if (g_app_config.wifi_send && has_files_in_dir(DIR_WIFI_RD)) {
        return true;
    }
    return false;
}

/**
 * @brief Последовательная отправка всех файлов из директории src_dir на FTP
 *        с перемещением в dst_dir после успешной отправки.
 *
 * Паттерн "по одному файлу за итерацию":
 *   1. Взять мьютекс → найти имя одного файла → closedir → отдать мьютекс
 *   2. Отправить файл по FTP (без мьютекса — долгая сетевая операция)
 *   3. При успехе: взять мьютекс → rename в dst_dir → отдать мьютекс
 *   4. При ошибке: прерываем — сетевая проблема, следующие файлы тоже не уйдут
 *   5. Повторить с шага 1 до исчерпания файлов или первой сетевой ошибки
 *
 * @param src_dir  Источник (папка .rd).
 * @param dst_dir  Назначение (папка .sd).
 * @return true если был загружен хотя бы один файл.
 */
static bool app_ftp_upload_dir(const char *src_dir, const char *dst_dir,
                               uint32_t *out_uploaded, uint32_t *out_failed,
                               char *err_buf, size_t err_len)
{
    if (out_uploaded != NULL) {
        *out_uploaded = 0;
    }
    if (out_failed != NULL) {
        *out_failed = 0;
    }
    if (err_buf != NULL && err_len > 0) {
        err_buf[0] = '\0';
    }

    if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        return false;
    }

    bool any_uploaded = false;
    char filename[256];
    char src_path[512];
    char dst_path[512];

    while (true) {
        if (s_ftp_shutdown) {
            break;
        }

        /* Шаг 1: под мьютексом находим имя следующего файла для отправки */
        bool found = false;
        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        if (app_sdcard_is_mounted()) {
            DIR *dir = opendir(src_dir);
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
        }
        xSemaphoreGive(g_sd_mutex);

        if (!found) {
            break; /* Все файлы обработаны */
        }

        snprintf(src_path, sizeof(src_path), "%s/%s", src_dir, filename);
        snprintf(dst_path, sizeof(dst_path), "%s/%s", dst_dir, filename);

        /* Определяем целевую папку на FTP сервере на основе пути источника */
        char remote_path[300];
        const char *remote_dir = "";
        if (strstr(src_dir, "gps.rd") != NULL) {
            remote_dir = "gps.rd/";
        } else if (strstr(src_dir, "wifi.rd") != NULL) {
            remote_dir = "wifi.rd/";
        }
        snprintf(remote_path, sizeof(remote_path), "%s%s", remote_dir, filename);

        /* Шаг 2: отправка по FTP (без удержания мьютекса на сетевых операциях) */
        if (app_ftp_send_file(src_path, remote_path, err_buf, err_len)) {
            /* Шаг 3: под мьютексом безопасно перемещаем файл в папку .sd (с unlink в FatFs) */
            esp_err_t ren_err = ESP_FAIL;
            xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
            if (!s_ftp_shutdown && app_sdcard_is_mounted()) {
                ren_err = app_sdcard_safe_rename(src_path, dst_path);
            }
            xSemaphoreGive(g_sd_mutex);

            if (ren_err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to move uploaded file '%s' -> '%s'", src_path, dst_path);
                if (out_failed != NULL) {
                    (*out_failed)++;
                }
                set_ftp_err(err_buf, err_len, "Local move to .sd failed");
                break;
            }
            ESP_LOGI(TAG, "Uploaded & moved: %s", filename);
            if (out_uploaded != NULL) {
                (*out_uploaded)++;
            }
            any_uploaded = true;
        } else {
            ESP_LOGW(TAG, "FTP send failed for: %s. Aborting upload session.", filename);
            if (out_failed != NULL) {
                (*out_failed)++;
            }
            break;
        }
    }

    return any_uploaded;
}

/* =========================================================================
 * Задача FTP / Wi-Fi менеджера
 * ========================================================================= */

static void app_ftp_task(void *pvParameters)
{
    TickType_t last_ftp_check = xTaskGetTickCount() - pdMS_TO_TICKS(30000);
    TickType_t last_wait_log = 0;
    TickType_t last_idle_log = 0;
    bool disabled_logged = false;
    bool prev_connected = false;

    ESP_LOGI(TAG, "FTP task started (server=%s:%u, gps_send=%d, wifi_send=%d)",
             g_app_config.ftp_address, (unsigned)g_app_config.ftp_port,
             g_app_config.gps_send, g_app_config.wifi_send);

    for (;;) {
        uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));

        if (s_ftp_shutdown) {
            continue;
        }

        bool force_sync = (notified > 0 || s_ftp_force_sync);
        if (force_sync) {
            s_ftp_force_sync = false;
        }

        EventBits_t bits = xEventGroupGetBits(g_network_event_group);
        bool is_connected = (bits & BIT_WIFI_CONNECTED) != 0;
        bool just_connected = (is_connected && !prev_connected);
        prev_connected = is_connected;

        TickType_t now = xTaskGetTickCount();

        if (!just_connected && !force_sync && (now - last_ftp_check < pdMS_TO_TICKS(30000))) {
            continue;
        }

        if (!g_app_config.gps_send && !g_app_config.wifi_send) {
            if (!disabled_logged) {
                disabled_logged = true;
                ESP_LOGI(TAG, "FTP disabled: gps_send=0 and wifi_send=0");
            }
            last_ftp_check = now;
            continue;
        }

        if (!has_files_for_upload()) {
            if (is_connected && (just_connected || last_idle_log == 0 || (now - last_idle_log) >= pdMS_TO_TICKS(300000))) {
                last_idle_log = now;
                ESP_LOGI(TAG, "FTP idle: WiFi connected, no files in .rd");
            }
            last_ftp_check = now;
            continue;
        }

        if (!is_connected) {
            if (last_wait_log == 0 || (now - last_wait_log) >= pdMS_TO_TICKS(60000)) {
                last_wait_log = now;
                ESP_LOGI(TAG, "FTP waiting: ready files in .rd, WiFi not connected");
            }
            continue; /* Ожидаем подключения от модуля WiFi */
        }

        last_ftp_check = now;

        app_sdcard_log_dir_summary();
        ESP_LOGI(TAG, "Starting FTP upload session to %s:%d",
                 g_app_config.ftp_address, g_app_config.ftp_port);

        if (s_ftp_stat_mutex != NULL) {
            xSemaphoreTake(s_ftp_stat_mutex, portMAX_DELAY);
            s_ftp_status.busy = true;
            xSemaphoreGive(s_ftp_stat_mutex);
        }

        uint32_t session_uploaded = 0;
        uint32_t session_failed = 0;
        char session_error[sizeof(s_ftp_status.last_error)] = "";
        bool any_uploaded = false;

        if (g_app_config.gps_send) {
            uint32_t up = 0;
            uint32_t fail = 0;
            char dir_err[sizeof(s_ftp_status.last_error)] = "";
            if (app_ftp_upload_dir(DIR_GPS_RD, DIR_GPS_SD, &up, &fail, dir_err, sizeof(dir_err))) {
                any_uploaded = true;
            }
            session_uploaded += up;
            session_failed += fail;
            if (fail > 0 && dir_err[0] != '\0') {
                strncpy(session_error, dir_err, sizeof(session_error) - 1);
                session_error[sizeof(session_error) - 1] = '\0';
            }
        }

        if (g_app_config.wifi_send) {
            uint32_t up = 0;
            uint32_t fail = 0;
            char dir_err[sizeof(s_ftp_status.last_error)] = "";
            if (app_ftp_upload_dir(DIR_WIFI_RD, DIR_WIFI_SD, &up, &fail, dir_err, sizeof(dir_err))) {
                any_uploaded = true;
            }
            session_uploaded += up;
            session_failed += fail;
            if (fail > 0 && dir_err[0] != '\0') {
                strncpy(session_error, dir_err, sizeof(session_error) - 1);
                session_error[sizeof(session_error) - 1] = '\0';
            }
        }

        time_t wall_now = time(NULL);
        int64_t uptime_sec = esp_timer_get_time() / 1000000LL;

        if (s_ftp_stat_mutex != NULL) {
            xSemaphoreTake(s_ftp_stat_mutex, portMAX_DELAY);
            s_ftp_status.busy = false;
            s_ftp_status.last_session_ts = (int64_t)wall_now;
            s_ftp_status.last_session_uptime_sec = uptime_sec;
            s_ftp_status.last_uploaded_count = session_uploaded;
            s_ftp_status.last_failed_count = session_failed;
            s_ftp_status.total_uploaded_count += session_uploaded;
            s_ftp_status.total_failed_count += session_failed;
            if (session_failed == 0) {
                s_ftp_status.last_error[0] = '\0';
            } else if (session_error[0] != '\0') {
                strncpy(s_ftp_status.last_error, session_error, sizeof(s_ftp_status.last_error) - 1);
                s_ftp_status.last_error[sizeof(s_ftp_status.last_error) - 1] = '\0';
            } else {
                strncpy(s_ftp_status.last_error, "Upload failed", sizeof(s_ftp_status.last_error) - 1);
                s_ftp_status.last_error[sizeof(s_ftp_status.last_error) - 1] = '\0';
            }
            xSemaphoreGive(s_ftp_stat_mutex);
        }

        if (any_uploaded && g_app_config.ftp_beep) {
            app_buzzer_play(APP_BUZZER_FTP_SUCCESS);
        }
    }
}

void app_ftp_get_status(app_ftp_status_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_ftp_stat_mutex == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    if (xSemaphoreTake(s_ftp_stat_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        *out = s_ftp_status;
        xSemaphoreGive(s_ftp_stat_mutex);
    } else {
        memset(out, 0, sizeof(*out));
    }
}

esp_err_t app_ftp_trigger_sync(void)
{
    if (s_ftp_shutdown || s_ftp_task_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_ftp_force_sync = true;
    xTaskNotifyGive(s_ftp_task_handle);
    return ESP_OK;
}

void app_ftp_shutdown(void)
{
    s_ftp_shutdown = true;

    int waited = 0;
    while (s_ftp_busy && waited < 2000) {
        vTaskDelay(pdMS_TO_TICKS(20));
        waited += 20;
    }
    if (s_ftp_busy) {
        ESP_LOGW(TAG, "FTP shutdown wait timed out after %d ms", waited);
    }
}

esp_err_t app_ftp_init(void)
{
    s_ftp_shutdown = false;
    s_ftp_busy = false;
    s_ftp_force_sync = false;
    memset(&s_ftp_status, 0, sizeof(s_ftp_status));

    if (s_ftp_stat_mutex == NULL) {
        s_ftp_stat_mutex = xSemaphoreCreateMutex();
        if (s_ftp_stat_mutex == NULL) {
            ESP_LOGE(TAG, "Failed to create FTP status mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    BaseType_t rc = xTaskCreatePinnedToCore(app_ftp_task, "ftp_task", 8192, NULL, 2, &s_ftp_task_handle, 0);
    if (rc != pdPASS) {
        s_ftp_task_handle = NULL;
        ESP_LOGE(TAG, "Failed to create FTP task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
