/**
 * @file app_log_buffer.h
 * @brief Модуль перехвата и кольцевого буферизованного хранения системных логов в DRAM.
 */

#ifndef APP_LOG_BUFFER_H
#define APP_LOG_BUFFER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOG_BUFFER_SIZE (24 * 1024) // 24 КБ кольцевой буфер логов

/**
 * @brief Инициализация перехватчика сообщений ESP_LOG в кольцевой буфер.
 */
void app_log_buffer_init(void);

/**
 * @brief Форматирование одиночной записи в стандарт syslog RFC 5424 (без захвата s_log_mutex).
 * @param severity Уровень важности syslog (3=err, 4=warning, 6=info, 7=debug).
 * @param app_name Имя подсистемы / тег (APP-NAME).
 * @param msg Текст сообщения (MSG).
 * @param out_buf Выходной буфер для сформированной строки.
 * @param out_size Размер выходного буфера.
 * @return Количество записанных байт (без завершающего '\0').
 */
size_t app_log_buffer_format_rfc5424(int severity, const char *app_name, const char *msg,
                                     char *out_buf, size_t out_size);

/**
 * @brief Добавление готовой RFC 5424 строки в DRAM-буфер только для веб-интерфейса
 *        (без повторной постановки в очередь записи на SD, если очередь на SD пуста).
 * @param data Указатель на буфер строки.
 * @param len Длина строки в байтах.
 */
void app_log_buffer_append_web_only(const char *data, size_t len);

/**
 * @brief Чтение накопленного системного лога (при переполнении буфера возвращается хвост).
 * @param buffer Выходной буфер для сохранения логов.
 * @param max_len Максимальный размер выходного буфера.
 * @return Фактическое количество скопированных байт лога.
 */
size_t app_log_buffer_get(char *buffer, size_t max_len);

/**
 * @brief Потоковое чтение части системного лога по монотонным курсорам.
 *        При *cursor == 0 && *end_pos == 0 курсор инициализируется старейшей
 *        доступной записью, а end_pos фиксируется текущим концом буфера.
 *        При отставании курсора из-за переполнения он автоматически смещается
 *        к самой старой доступной позиции.
 * @param cursor Вход/выход: текущий курсор чтения.
 * @param end_pos Вход/выход: верхняя граница чтения (снимок).
 * @param out_buf Выходной буфер.
 * @param max_len Максимальное количество байт для копирования за один вызов.
 * @return Количество фактически скопированных байт (0 при окончании или ошибке).
 */
size_t app_log_buffer_read_chunk(uint64_t *cursor, uint64_t *end_pos, char *out_buf, size_t max_len);

/**
 * @brief Чтение накопленного лога для сохранения на SD-карту.
 * Продвигает внутренний указатель s_sd_tail.
 * @param buffer Выходной буфер для сохранения логов.
 * @param max_len Максимальный размер выходного буфера.
 * @return Фактическое количество прочитанных байт лога.
 */
size_t app_log_buffer_read_for_sd(char *buffer, size_t max_len);

/**
 * @brief Очистка веб-окна системного лога (не затрагивает несохранённую очередь для SD).
 */
void app_log_buffer_clear(void);

/**
 * @brief Подготовка файла syslog на SD к выгрузке: сброс буфера, ротация в снимок
 *        и создание нового syslog.txt с первой записью о событии выгрузки.
 * @param out_snapshot_path Буфер для пути к временному снимку файла.
 * @param path_len Размер буфера out_snapshot_path.
 * @param out_file_size Размер подготовленного снимка в байтах.
 * @return ESP_OK при успехе, ESP_ERR_INVALID_STATE если SD недоступна,
 *         ESP_ERR_NOT_FOUND если syslog.txt отсутствует или пуст.
 */
esp_err_t app_syslog_prepare_download(char *out_snapshot_path, size_t path_len, long *out_file_size);

/**
 * @brief Завершение выгрузки снимка syslog: удаление временного файла и запись итога в лог.
 * @param snapshot_path Путь к временному снимку файла.
 * @param transfer_ok true если передача завершилась полностью.
 * @param bytes_sent Количество фактически отправленных байт.
 */
void app_syslog_finish_download(const char *snapshot_path, bool transfer_ok, size_t bytes_sent);

#ifdef __cplusplus
}
#endif

#endif // APP_LOG_BUFFER_H
