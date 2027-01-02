/**
 * @file app_log_buffer.c
 * @brief Реализация кольцевого буфера системного лога в формате syslog RFC 5424 на базе esp_log_set_vprintf.
 */

#include "app_log_buffer.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <ctype.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "app_config.h"

static char s_log_buffer[LOG_BUFFER_SIZE];
static size_t s_head = 0;
static size_t s_tail = 0;
static bool s_full = false;
static uint64_t s_total_written = 0;

static size_t s_sd_tail = 0;
static bool s_sd_empty = true;

static SemaphoreHandle_t s_log_mutex = NULL;
static vprintf_like_t s_prev_vprintf = NULL;

/* Статические буферы форматирования под защитой s_log_mutex (экономия стека на задачу) */
static char s_fmt_temp[384];
static char s_line_accum[384];
static size_t s_line_accum_len = 0;
static char s_fmt_clean[384];
static char s_fmt_final[512];

static int call_prev_vprintf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = s_prev_vprintf ? s_prev_vprintf(fmt, args) : vprintf(fmt, args);
    va_end(args);
    return ret;
}

/* Удаляет ANSI escape-последовательности (например, "\x1b[0;32m") и хвостовые \r/\n */
static size_t strip_ansi_and_trim(const char *src, size_t src_len, char *dst, size_t dst_size)
{
    size_t i = 0;
    size_t j = 0;

    while (i < src_len && j + 1 < dst_size) {
        if ((unsigned char)src[i] == 0x1B && (i + 1) < src_len && src[i + 1] == '[') {
            i += 2;
            while (i < src_len) {
                unsigned char c = (unsigned char)src[i++];
                if (c >= 0x40 && c <= 0x7E) {
                    break;
                }
            }
            continue;
        }
        if (src[i] == '\r' || src[i] == '\n') {
            dst[j++] = ' ';
            i++;
            continue;
        }
        dst[j++] = src[i++];
    }

    while (j > 0 && (dst[j - 1] == ' ' || dst[j - 1] == '\t' || dst[j - 1] == '\r' || dst[j - 1] == '\n')) {
        j--;
    }
    dst[j] = '\0';
    return j;
}

/* Санитизация токена RFC 5424 (HOSTNAME / APP-NAME): печатные ASCII без пробелов */
static void sanitize_rfc5424_token(const char *src, char *dst, size_t dst_size, const char *fallback)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }
    if (src == NULL || src[0] == '\0') {
        strncpy(dst, fallback, dst_size - 1);
        dst[dst_size - 1] = '\0';
        return;
    }

    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_size; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 0x21 && c <= 0x7E) {
            dst[j++] = (char)c;
        } else {
            dst[j++] = '_';
        }
    }
    if (j == 0) {
        strncpy(dst, fallback, dst_size - 1);
        dst[dst_size - 1] = '\0';
    } else {
        dst[j] = '\0';
    }
}

/* Внутреннее формирование строки RFC 5424 с явно заданным PROCID */
static size_t format_rfc5424_internal(int severity, const char *app_name, unsigned long procid,
                                      const char *msg, char *out_buf, size_t out_size)
{
    if (out_buf == NULL || out_size < 16) {
        return 0;
    }

    if (severity < 0 || severity > 7) {
        severity = 6; // informational по умолчанию
    }

    /* facility = 1 (LOG_USER) => PRI = 8 + severity */
    int pri = 8 + severity;

    time_t now = 0;
    struct tm utc_tm;
    time(&now);
    gmtime_r(&now, &utc_tm);

    char ts_buf[32];
    if (utc_tm.tm_year >= (2020 - 1900)) {
        if (strftime(ts_buf, sizeof(ts_buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm) == 0) {
            strcpy(ts_buf, "-");
        }
    } else {
        strcpy(ts_buf, "-");
    }

    char host_buf[32];
    if (app_config_is_valid() && g_app_config.module_id[0] != '\0') {
        char raw_host[32];
        snprintf(raw_host, sizeof(raw_host), "esp32-%s", g_app_config.module_id);
        sanitize_rfc5424_token(raw_host, host_buf, sizeof(host_buf), "esp32");
    } else {
        strcpy(host_buf, "esp32");
    }

    char app_buf[49];
    sanitize_rfc5424_token(app_name, app_buf, sizeof(app_buf), "-");

    const char *safe_msg = (msg != NULL) ? msg : "";
    int written = snprintf(out_buf, out_size, "<%d>1 %s %s %s %lu - - %s\n",
                           pri, ts_buf, host_buf, app_buf, procid, safe_msg);
    if (written <= 0) {
        out_buf[0] = '\0';
        return 0;
    }

    if ((size_t)written >= out_size) {
        /* Гарантируем завершающий перевод строки при усечении */
        out_buf[out_size - 2] = '\n';
        out_buf[out_size - 1] = '\0';
        return out_size - 1;
    }

    return (size_t)written;
}

size_t app_log_buffer_format_rfc5424(int severity, const char *app_name, const char *msg,
                                     char *out_buf, size_t out_size)
{
    unsigned long procid = (unsigned long)(esp_timer_get_time() / 1000ULL);
    return format_rfc5424_internal(severity, app_name, procid, msg, out_buf, out_size);
}

/* Разбор стандартного префикса ESP-IDF: "<L> (<ms>) <TAG>: <MSG>" */
static bool parse_espidf_log_line(char *line, int *out_severity, unsigned long *out_procid,
                                  const char **out_tag, const char **out_msg)
{
    if (line == NULL || line[0] == '\0') {
        return false;
    }

    int sev = 6;
    switch (line[0]) {
        case 'E': sev = 3; break;
        case 'W': sev = 4; break;
        case 'I': sev = 6; break;
        case 'D': sev = 7; break;
        case 'V': sev = 7; break;
        default: return false;
    }

    if (line[1] != ' ' || line[2] != '(') {
        return false;
    }

    char *p = line + 3;
    if (!isdigit((unsigned char)*p)) {
        return false;
    }

    unsigned long ms = 0;
    while (isdigit((unsigned char)*p)) {
        ms = ms * 10UL + (unsigned long)(*p - '0');
        p++;
    }

    if (*p != ')' || p[1] != ' ') {
        return false;
    }
    p += 2;

    char *colon = strchr(p, ':');
    if (colon == NULL || colon == p) {
        return false;
    }

    /* Проверяем, что тег не содержит пробелов */
    for (char *q = p; q < colon; q++) {
        if (*q == ' ' || *q == '\t') {
            return false;
        }
    }

    *colon = '\0';
    char *msg = colon + 1;
    if (*msg == ' ') {
        msg++;
    }

    *out_severity = sev;
    *out_procid = ms;
    *out_tag = p;
    *out_msg = msg;
    return true;
}

static void ring_push_locked(const char *data, size_t len, bool track_sd)
{
    for (size_t i = 0; i < len; i++) {
        if (track_sd) {
            if (!s_sd_empty && s_head == s_sd_tail) {
                s_sd_tail = (s_sd_tail + 1) % LOG_BUFFER_SIZE;
            }
        }
        s_log_buffer[s_head] = data[i];
        s_head = (s_head + 1) % LOG_BUFFER_SIZE;
        s_total_written++;
        if (track_sd) {
            s_sd_empty = false;
        }
        if (s_full) {
            s_tail = (s_tail + 1) % LOG_BUFFER_SIZE;
        }
        if (s_head == s_tail) {
            s_full = true;
        }
    }
    if (!track_sd && s_sd_empty) {
        s_sd_tail = s_head;
    }
}

static void flush_accum_line_locked(void)
{
    if (s_line_accum_len == 0) {
        return;
    }

    s_line_accum[s_line_accum_len] = '\0';
    size_t clean_len = strip_ansi_and_trim(s_line_accum, s_line_accum_len, s_fmt_clean, sizeof(s_fmt_clean));
    s_line_accum_len = 0;
    if (clean_len == 0) {
        return;
    }

    int severity = 6;
    unsigned long procid = (unsigned long)(esp_timer_get_time() / 1000ULL);
    const char *tag = "SYSTEM";
    const char *msg = s_fmt_clean;

    parse_espidf_log_line(s_fmt_clean, &severity, &procid, &tag, &msg);

    size_t final_len = format_rfc5424_internal(severity, tag, procid, msg,
                                               s_fmt_final, sizeof(s_fmt_final));

    call_prev_vprintf("%s", s_fmt_final);

    if (final_len > 0) {
        ring_push_locked(s_fmt_final, final_len, true);
    }
}

static int custom_vprintf(const char *fmt, va_list args)
{
    /* Защита от вызова ESP_LOG из контекста прерывания (ISR) */
    if (xPortInIsrContext()) {
        return 0;
    }

    if (s_log_mutex == NULL || xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return s_prev_vprintf ? s_prev_vprintf(fmt, args) : vprintf(fmt, args);
    }

    int len = vsnprintf(s_fmt_temp, sizeof(s_fmt_temp), fmt, args);
    if (len <= 0) {
        xSemaphoreGive(s_log_mutex);
        return 0;
    }
    if (len >= (int)sizeof(s_fmt_temp)) {
        len = (int)sizeof(s_fmt_temp) - 1;
    }

    /* Аккумулируем фрагменты до '\n' — драйвер wifi в ESP-IDF пишет заголовок и текст отдельными вызовами vprintf */
    for (int i = 0; i < len; i++) {
        char c = s_fmt_temp[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            if (s_line_accum_len > 0) {
                flush_accum_line_locked();
            }
        } else {
            s_line_accum[s_line_accum_len++] = c;
            if (s_line_accum_len >= sizeof(s_line_accum) - 1) {
                flush_accum_line_locked();
            }
        }
    }

    xSemaphoreGive(s_log_mutex);
    return len;
}

void app_log_buffer_append_web_only(const char *data, size_t len)
{
    if (data == NULL || len == 0 || s_log_mutex == NULL) {
        return;
    }

    if (xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        ring_push_locked(data, len, false);
        xSemaphoreGive(s_log_mutex);
    }
}

void app_log_buffer_init(void)
{
    if (s_log_mutex == NULL) {
        s_log_mutex = xSemaphoreCreateMutex();
    }
    s_head = 0;
    s_tail = 0;
    s_full = false;
    s_total_written = 0;
    s_sd_tail = 0;
    s_sd_empty = true;
    s_line_accum_len = 0;
    memset(s_log_buffer, 0, sizeof(s_log_buffer));

    s_prev_vprintf = esp_log_set_vprintf(custom_vprintf);
}

size_t app_log_buffer_get(char *buffer, size_t max_len)
{
    if (buffer == NULL || max_len == 0) {
        return 0;
    }

    size_t bytes_copied = 0;
    if (s_log_mutex && xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        size_t count = s_full ? LOG_BUFFER_SIZE : ((s_head >= s_tail) ? (s_head - s_tail) : (LOG_BUFFER_SIZE - s_tail + s_head));
        size_t idx = s_full ? s_head : s_tail; // При переполнении начинаем с самого старого элемента

        /* Если буфер получателя меньше доступных данных — отдаём хвост (свежие записи) */
        if (count >= max_len) {
            size_t skip = count - (max_len - 1);
            idx = (idx + skip) % LOG_BUFFER_SIZE;
            count = max_len - 1;
        }

        for (size_t i = 0; i < count; i++) {
            buffer[i] = s_log_buffer[(idx + i) % LOG_BUFFER_SIZE];
        }
        buffer[count] = '\0';
        bytes_copied = count;

        xSemaphoreGive(s_log_mutex);
    }

    return bytes_copied;
}

size_t app_log_buffer_read_for_sd(char *buffer, size_t max_len)
{
    if (buffer == NULL || max_len == 0) {
        return 0;
    }

    size_t bytes_copied = 0;
    if (s_log_mutex && xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (!s_sd_empty) {
            size_t count = (s_head > s_sd_tail) ? (s_head - s_sd_tail) : (LOG_BUFFER_SIZE - s_sd_tail + s_head);
            if (count > max_len) {
                count = max_len;
            }

            for (size_t i = 0; i < count; i++) {
                buffer[i] = s_log_buffer[(s_sd_tail + i) % LOG_BUFFER_SIZE];
            }

            s_sd_tail = (s_sd_tail + count) % LOG_BUFFER_SIZE;
            if (s_sd_tail == s_head) {
                s_sd_empty = true;
            }
            bytes_copied = count;
        }
        xSemaphoreGive(s_log_mutex);
    }
    return bytes_copied;
}

size_t app_log_buffer_read_chunk(uint64_t *cursor, uint64_t *end_pos, char *out_buf, size_t max_len)
{
    if (cursor == NULL || end_pos == NULL || out_buf == NULL || max_len == 0) {
        return 0;
    }

    size_t copied = 0;
    if (s_log_mutex != NULL && xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        size_t avail = s_full ? LOG_BUFFER_SIZE
                              : ((s_head >= s_tail) ? (s_head - s_tail)
                                                    : (LOG_BUFFER_SIZE - s_tail + s_head));
        uint64_t oldest_seq = (s_total_written >= (uint64_t)avail)
                                  ? (s_total_written - (uint64_t)avail)
                                  : 0;

        if (*cursor == 0 && *end_pos == 0) {
            *cursor = oldest_seq;
            *end_pos = s_total_written;
        }

        /* Защита от перетирания: если буфер успел обернуться, сдвигаем курсор на хвост */
        if (*cursor < oldest_seq) {
            *cursor = oldest_seq;
        }

        if (*cursor < *end_pos) {
            uint64_t limit = (*end_pos <= s_total_written) ? *end_pos : s_total_written;
            if (*cursor < limit) {
                size_t to_copy = (size_t)(limit - *cursor);
                if (to_copy > max_len) {
                    to_copy = max_len;
                }

                /* При dist_from_head == LOG_BUFFER_SIZE остаток равен 0, и idx указывает на s_head */
                size_t dist_from_head = (size_t)(s_total_written - *cursor);
                size_t idx = (s_head + LOG_BUFFER_SIZE - (dist_from_head % LOG_BUFFER_SIZE)) % LOG_BUFFER_SIZE;
                size_t first_part = LOG_BUFFER_SIZE - idx;

                if (to_copy <= first_part) {
                    memcpy(out_buf, &s_log_buffer[idx], to_copy);
                } else {
                    memcpy(out_buf, &s_log_buffer[idx], first_part);
                    memcpy(out_buf + first_part, &s_log_buffer[0], to_copy - first_part);
                }

                *cursor += to_copy;
                copied = to_copy;
            }
        }

        xSemaphoreGive(s_log_mutex);
    }

    return copied;
}

void app_log_buffer_clear(void)
{
    /* Сбрасываем только веб-окно, не теряя несохранённые для SD-карты строки;
     * s_total_written не обнуляем, чтобы не нарушать монотонные курсоры чтения. */
    if (s_log_mutex && xSemaphoreTake(s_log_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_tail = s_head;
        s_full = false;
        xSemaphoreGive(s_log_mutex);
    }
}
