/**
 * @file app_api_system.c
 * @brief Доменный роутер системных эндпоинтов, статуса, OTA и журналов REST API v1.
 */

#include "app_api.h"
#include "app_api_handlers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/param.h>
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app_buzzer.h"
#include "app_config.h"
#include "app_ftp.h"
#include "app_gnss.h"
#include "app_log_buffer.h"
#include "app_ota.h"
#include "app_sdcard.h"
#include "app_webserver.h"
#include "app_wifi.h"

static const char *TAG = "API_SYS";
static const char *BUILD_DATETIME = __DATE__ " " __TIME__;

#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "unknown"
#endif

// ====================================================================================
// Вспомогательные функции сериализации
// ====================================================================================

static const char *ota_state_str(esp_ota_img_states_t state)
{
    switch (state) {
        case ESP_OTA_IMG_NEW:            return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
        case ESP_OTA_IMG_VALID:          return "valid";
        case ESP_OTA_IMG_INVALID:        return "invalid";
        case ESP_OTA_IMG_ABORTED:        return "aborted";
        case ESP_OTA_IMG_UNDEFINED:
        default:                         return "undefined";
    }
}

static const char *ota_source_str(uint8_t src)
{
    if (src == APP_OTA_SRC_SD) {
        return "sd";
    }
    if (src == APP_OTA_SRC_WEB) {
        return "web";
    }
    return "none";
}

static const char *chip_model_str(esp_chip_model_t model)
{
    switch (model) {
        case CHIP_ESP32:   return "ESP32";
        case CHIP_ESP32S2: return "ESP32-S2";
        case CHIP_ESP32S3: return "ESP32-S3";
        case CHIP_ESP32C3: return "ESP32-C3";
        default:           return "unknown";
    }
}

static cJSON *build_partition_json(const esp_partition_t *part, bool include_ota_state, bool include_desc)
{
    if (part == NULL) {
        return cJSON_CreateNull();
    }

    cJSON *obj = cJSON_CreateObject();
    if (obj == NULL) {
        return NULL;
    }

    cJSON_AddStringToObject(obj, "label", part->label);
    cJSON_AddNumberToObject(obj, "address", (double)part->address);
    cJSON_AddNumberToObject(obj, "size", (double)part->size);

    if (include_ota_state) {
        esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(part, &state) != ESP_OK) {
            state = ESP_OTA_IMG_UNDEFINED;
        }
        cJSON_AddStringToObject(obj, "ota_state", ota_state_str(state));
    }

    if (include_desc) {
        esp_app_desc_t desc;
        if (esp_ota_get_partition_description(part, &desc) == ESP_OK) {
            cJSON_AddStringToObject(obj, "version", desc.version);
            cJSON_AddStringToObject(obj, "date", desc.date);
            cJSON_AddStringToObject(obj, "time", desc.time);
            cJSON_AddStringToObject(obj, "project_name", desc.project_name);
        }
    }

    return obj;
}

static bool json_get_exact_int(const cJSON *item, int64_t min_v, int64_t max_v, int64_t *out)
{
    if (!cJSON_IsNumber(item)) {
        return false;
    }
    double d = item->valuedouble;
    if (d < (double)min_v || d > (double)max_v) {
        return false;
    }
    int64_t v = (int64_t)d;
    if ((double)v != d) {
        return false;
    }
    *out = v;
    return true;
}

static void build_syslog_filename(bool from_ram, char *out_name, size_t out_size)
{
    char mod_id[16] = "00";
    if (app_config_is_valid() && g_app_config.module_id[0] != '\0') {
        size_t j = 0;
        for (size_t i = 0; g_app_config.module_id[i] != '\0' && j + 1 < sizeof(mod_id); i++) {
            unsigned char c = (unsigned char)g_app_config.module_id[i];
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                (c >= 'a' && c <= 'z') || c == '-' || c == '_') {
                mod_id[j++] = (char)c;
            }
        }
        if (j > 0) {
            mod_id[j] = '\0';
        }
    }

    time_t now = 0;
    struct tm utc_tm;
    time(&now);
    gmtime_r(&now, &utc_tm);

    if (utc_tm.tm_year >= (2020 - 1900)) {
        snprintf(out_name, out_size, "syslog%s-%s-%04d%02d%02d_%02d%02d%02d.log",
                 from_ram ? "-ram" : "", mod_id,
                 utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                 utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec);
    } else {
        snprintf(out_name, out_size, "syslog%s-%s.log",
                 from_ram ? "-ram" : "", mod_id);
    }
}

static esp_err_t stream_dram_logs(httpd_req_t *req)
{
    char *chunk = (char *)malloc(1024);
    if (chunk == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    httpd_resp_set_type(req, "text/plain; charset=utf-8");

    uint64_t cursor = 0;
    uint64_t end_pos = 0;
    while (true) {
        size_t n = app_log_buffer_read_chunk(&cursor, &end_pos, chunk, 1024);
        if (n == 0) {
            break;
        }
        if (httpd_resp_send_chunk(req, chunk, (ssize_t)n) != ESP_OK) {
            free(chunk);
            return ESP_FAIL;
        }
    }

    free(chunk);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// ====================================================================================
// Обработчики системных эндпоинтов
// ====================================================================================

static esp_err_t handle_index(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddStringToObject(root, "api_version", "1");
    cJSON_AddStringToObject(root, "fw_version", FIRMWARE_VERSION);
    cJSON_AddStringToObject(root, "build_date", BUILD_DATETIME);
    cJSON_AddStringToObject(root, "module_id", g_app_config.module_id);

    cJSON *eps = cJSON_CreateObject();
    if (eps != NULL) {
        const char *sys_eps[] = {
            "GET /api/v1",
            "GET /api/v1/health",
            "GET /api/v1/status",
            "GET /api/v1/system/info",
            "POST /api/v1/system/reboot",
            "POST /api/v1/system/buzzer",
            "GET /api/v1/ota",
            "POST /api/v1/ota/upload",
            "POST /api/v1/ota/confirm",
            "POST /api/v1/ota/rollback",
            "GET /api/v1/logs/live",
            "DELETE /api/v1/logs/live",
            "GET /api/v1/logs/syslog"
        };
        const char *gnss_eps[] = {
            "GET /api/v1/gnss",
            "GET /api/v1/gnss/monitor",
            "DELETE /api/v1/gnss/monitor",
            "POST /api/v1/gnss/poll",
            "GET /api/v1/gpx",
            "POST /api/v1/gpx/rotate"
        };
        const char *net_eps[] = {
            "GET /api/v1/wifi",
            "GET /api/v1/wigle",
            "GET /api/v1/ftp",
            "POST /api/v1/ftp/sync"
        };
        const char *store_eps[] = {
            "GET /api/v1/storage",
            "GET /api/v1/files",
            "GET /api/v1/files/{dir}/{filename}",
            "DELETE /api/v1/files/{dir}/{filename}",
            "GET /api/v1/config",
            "PATCH /api/v1/config",
            "POST /api/v1/config/reset"
        };

        cJSON_AddItemToObject(eps, "system", cJSON_CreateStringArray(sys_eps, sizeof(sys_eps) / sizeof(sys_eps[0])));
        cJSON_AddItemToObject(eps, "gnss", cJSON_CreateStringArray(gnss_eps, sizeof(gnss_eps) / sizeof(gnss_eps[0])));
        cJSON_AddItemToObject(eps, "network", cJSON_CreateStringArray(net_eps, sizeof(net_eps) / sizeof(net_eps[0])));
        cJSON_AddItemToObject(eps, "storage", cJSON_CreateStringArray(store_eps, sizeof(store_eps) / sizeof(store_eps[0])));
        cJSON_AddItemToObject(root, "endpoints", eps);
    }

    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_health(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddStringToObject(root, "fw_version", FIRMWARE_VERSION);
    cJSON_AddNumberToObject(root, "uptime_sec", (double)(esp_timer_get_time() / 1000000ULL));
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_status(httpd_req_t *req)
{
    ubx_nav_pvt_t valid_pvt = { 0 };
    ubx_nav_pvt_t latest_pvt = { 0 };
    bool fix_valid = app_gnss_get_valid_pvt(&valid_pvt, 5000);
    bool has_latest = app_gnss_get_latest_pvt(&latest_pvt);

    app_gnss_stats_t gnss_st;
    app_gnss_get_stats(&gnss_st);

    app_wifi_status_t wifi_st;
    app_wifi_get_status(&wifi_st);

    app_sdcard_info_t sd_info;
    memset(&sd_info, 0, sizeof(sd_info));
    app_sdcard_get_info(&sd_info);

    app_ftp_status_t ftp_st;
    app_ftp_get_status(&ftp_st);

    app_ota_status_t ota_st;
    bool has_ota = (app_ota_get_status(&ota_st) == ESP_OK);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddStringToObject(root, "fw_version", FIRMWARE_VERSION);
    cJSON_AddStringToObject(root, "build_date", BUILD_DATETIME);
    cJSON_AddStringToObject(root, "module_id", g_app_config.module_id);
    cJSON_AddNumberToObject(root, "uptime_sec", (double)(esp_timer_get_time() / 1000000ULL));
    cJSON_AddNumberToObject(root, "heap_free_bytes", (double)esp_get_free_internal_heap_size());
    cJSON_AddNumberToObject(root, "heap_min_free_bytes", (double)esp_get_minimum_free_heap_size());
    cJSON_AddStringToObject(root, "reset_reason", app_api_reset_reason_str());

    cJSON *chk = cJSON_CreateObject();
    if (chk != NULL) {
        cJSON_AddBoolToObject(chk, "nvs_ok", g_system_checklist.nvs_config_ok);
        cJSON_AddBoolToObject(chk, "wifi_ok", g_system_checklist.wifi_ok);
        cJSON_AddBoolToObject(chk, "sd_ok", g_system_checklist.sd_card_ok);
        cJSON_AddBoolToObject(chk, "gnss_ok", g_system_checklist.gnss_ok);
        cJSON_AddItemToObject(root, "checklist", chk);
    }

    cJSON *gnss = cJSON_CreateObject();
    if (gnss != NULL) {
        uint8_t num_sv = fix_valid ? valid_pvt.numSV : (has_latest ? latest_pvt.numSV : 0);
        cJSON_AddBoolToObject(gnss, "fix_valid", fix_valid);
        cJSON_AddNumberToObject(gnss, "lat", fix_valid ? (valid_pvt.lat * 1e-7) : 0.0);
        cJSON_AddNumberToObject(gnss, "lon", fix_valid ? (valid_pvt.lon * 1e-7) : 0.0);
        cJSON_AddNumberToObject(gnss, "sats", num_sv);
        cJSON_AddNumberToObject(gnss, "num_sv", num_sv);
        cJSON_AddNumberToObject(gnss, "baudrate", gnss_st.baudrate);
        if (gnss_st.has_last_pvt) {
            cJSON_AddNumberToObject(gnss, "last_pvt_age_ms", gnss_st.last_pvt_age_ms);
        } else {
            cJSON_AddNullToObject(gnss, "last_pvt_age_ms");
        }
        cJSON_AddItemToObject(root, "gnss", gnss);
    }

    cJSON *wifi = cJSON_CreateObject();
    if (wifi != NULL) {
        cJSON_AddBoolToObject(wifi, "connected", wifi_st.connected);
        cJSON_AddNumberToObject(wifi, "rssi_dbm", wifi_st.rssi_dbm);
        cJSON_AddStringToObject(wifi, "ip", wifi_st.ip);
        cJSON_AddItemToObject(root, "wifi", wifi);
    }

    cJSON *storage = cJSON_CreateObject();
    if (storage != NULL) {
        cJSON_AddBoolToObject(storage, "mounted", sd_info.mounted);
        cJSON_AddNumberToObject(storage, "free_bytes", (double)sd_info.free_bytes);
        cJSON_AddNumberToObject(storage, "total_bytes", (double)sd_info.total_bytes);
        cJSON_AddNumberToObject(storage, "gps_rd_count", sd_info.gps_rd_count);
        cJSON_AddNumberToObject(storage, "wifi_rd_count", sd_info.wifi_rd_count);
        cJSON_AddItemToObject(root, "storage", storage);
    }

    cJSON *ftp = cJSON_CreateObject();
    if (ftp != NULL) {
        cJSON_AddBoolToObject(ftp, "busy", ftp_st.busy);
        cJSON_AddNumberToObject(ftp, "last_uploaded_count", ftp_st.last_uploaded_count);
        cJSON_AddNumberToObject(ftp, "last_failed_count", ftp_st.last_failed_count);
        cJSON_AddStringToObject(ftp, "last_error", ftp_st.last_error);
        cJSON_AddItemToObject(root, "ftp", ftp);
    }

    cJSON *ota = cJSON_CreateObject();
    if (ota != NULL) {
        cJSON_AddStringToObject(ota, "source", has_ota ? ota_source_str(ota_st.source) : "none");
        cJSON_AddBoolToObject(ota, "download_ok", has_ota ? ota_st.download_ok : false);
        cJSON_AddBoolToObject(ota, "first_boot_ok", has_ota ? ota_st.first_boot_ok : false);
        cJSON_AddBoolToObject(ota, "pending_verify", has_ota ? ota_st.pending_verify : false);
        cJSON_AddBoolToObject(ota, "rollback_possible", esp_ota_check_rollback_is_possible());
        cJSON_AddStringToObject(ota, "error_msg", has_ota ? ota_st.error_msg : "");
        cJSON_AddBoolToObject(ota, "in_progress", app_api_is_ota_in_progress());
        cJSON_AddItemToObject(root, "ota", ota);
    }

    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_system_info(httpd_req_t *req)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON *chip_obj = cJSON_CreateObject();
    if (chip_obj != NULL) {
        cJSON_AddStringToObject(chip_obj, "model", chip_model_str(chip.model));
        cJSON_AddNumberToObject(chip_obj, "cores", chip.cores);
        cJSON_AddNumberToObject(chip_obj, "revision", chip.revision);
        cJSON_AddNumberToObject(chip_obj, "features", (double)chip.features);
        cJSON_AddItemToObject(root, "chip", chip_obj);
    }

    cJSON_AddStringToObject(root, "idf_version", esp_get_idf_version());
    cJSON_AddStringToObject(root, "fw_version", FIRMWARE_VERSION);
    cJSON_AddStringToObject(root, "build_date", BUILD_DATETIME);
    cJSON_AddStringToObject(root, "module_id", g_app_config.module_id);
    cJSON_AddStringToObject(root, "reset_reason", app_api_reset_reason_str());
    cJSON_AddNumberToObject(root, "uptime_sec", (double)(esp_timer_get_time() / 1000000ULL));
    cJSON_AddNumberToObject(root, "heap_free_bytes", (double)esp_get_free_internal_heap_size());
    cJSON_AddNumberToObject(root, "heap_min_free_bytes", (double)esp_get_minimum_free_heap_size());

    cJSON *parts = cJSON_CreateObject();
    if (parts != NULL) {
        cJSON_AddItemToObject(parts, "running",
                              build_partition_json(esp_ota_get_running_partition(), true, false));
        cJSON_AddItemToObject(parts, "next",
                              build_partition_json(esp_ota_get_next_update_partition(NULL), false, false));
        cJSON_AddBoolToObject(parts, "rollback_possible", esp_ota_check_rollback_is_possible());
        cJSON_AddItemToObject(root, "partitions", parts);
    }

    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_reboot(httpd_req_t *req)
{
    ESP_LOGI(TAG, "System reboot requested via REST API v1");
    app_api_schedule_reboot(1000, false);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "accepted");
    cJSON_AddNumberToObject(root, "delay_ms", 1000);
    cJSON_AddStringToObject(root, "message", "Reboot scheduled");
    return app_api_send_json(req, "202 Accepted", root);
}

static esp_err_t handle_buzzer(httpd_req_t *req)
{
    cJSON *json = NULL;
    if (app_api_read_json_body(req, 512, &json) != ESP_OK) {
        return ESP_OK;
    }

    esp_err_t err = ESP_ERR_INVALID_ARG;
    cJSON *sound_item = cJSON_GetObjectItem(json, "sound");
    cJSON *freq_item = cJSON_GetObjectItem(json, "freq_hz");
    cJSON *dur_item = cJSON_GetObjectItem(json, "duration_ms");

    if (sound_item != NULL) {
        if (!cJSON_IsString(sound_item) || sound_item->valuestring == NULL) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "INVALID_ARG", "Field 'sound' must be a string");
        }

        app_buzzer_sound_t sound;
        if (strcmp(sound_item->valuestring, "startup") == 0) {
            sound = APP_BUZZER_STARTUP;
        } else if (strcmp(sound_item->valuestring, "file_rotate") == 0) {
            sound = APP_BUZZER_FILE_ROTATE;
        } else if (strcmp(sound_item->valuestring, "ftp_success") == 0) {
            sound = APP_BUZZER_FTP_SUCCESS;
        } else {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "INVALID_ARG",
                                      "Unknown sound (expected: startup, file_rotate, ftp_success)");
        }
        err = app_buzzer_play_async(sound);
    } else if (freq_item != NULL || dur_item != NULL) {
        int64_t freq_hz = 0;
        int64_t duration_ms = 0;
        if (!json_get_exact_int(freq_item, 0, 10000, &freq_hz) ||
            (freq_hz != 0 && freq_hz < 100) ||
            !json_get_exact_int(dur_item, 1, 2000, &duration_ms)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "INVALID_ARG",
                                      "Expected freq_hz (0 or 100..10000) and duration_ms (1..2000)");
        }
        err = app_buzzer_play_tone_async((uint32_t)freq_hz, (uint32_t)duration_ms);
    } else {
        cJSON_Delete(json);
        return app_api_send_error(req, "400 Bad Request", "INVALID_ARG",
                                  "Provide 'sound' or both 'freq_hz' and 'duration_ms'");
    }

    cJSON_Delete(json);

    if (err == ESP_ERR_TIMEOUT) {
        return app_api_send_error(req, "429 Too Many Requests", "BUZZER_BUSY", "Buzzer queue is full");
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return app_api_send_error(req, "503 Service Unavailable", "BUZZER_UNAVAILABLE", "Buzzer is not initialized");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return app_api_send_error(req, "400 Bad Request", "INVALID_ARG", "Invalid buzzer parameters");
    }
    if (err != ESP_OK) {
        return app_api_send_error(req, "500 Internal Server Error", "BUZZER_ERROR", "Failed to schedule buzzer");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "accepted");
    return app_api_send_json(req, "202 Accepted", root);
}

static esp_err_t handle_ota_get(httpd_req_t *req)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);

    esp_ota_img_states_t run_state = ESP_OTA_IMG_UNDEFINED;
    if (running != NULL) {
        esp_ota_get_state_partition(running, &run_state);
    }

    app_ota_status_t ota_st;
    bool has_ota = (app_ota_get_status(&ota_st) == ESP_OK);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddItemToObject(root, "running", build_partition_json(running, true, true));
    cJSON_AddItemToObject(root, "next", build_partition_json(next, false, true));
    cJSON_AddBoolToObject(root, "rollback_possible", esp_ota_check_rollback_is_possible());
    cJSON_AddBoolToObject(root, "pending_verify",
                          (run_state == ESP_OTA_IMG_PENDING_VERIFY) || (has_ota && ota_st.pending_verify));
    cJSON_AddBoolToObject(root, "in_progress", app_api_is_ota_in_progress());

    cJSON *last = cJSON_CreateObject();
    if (last != NULL) {
        cJSON_AddStringToObject(last, "source", has_ota ? ota_source_str(ota_st.source) : "none");
        cJSON_AddBoolToObject(last, "download_ok", has_ota ? ota_st.download_ok : false);
        cJSON_AddBoolToObject(last, "first_boot_ok", has_ota ? ota_st.first_boot_ok : false);
        cJSON_AddStringToObject(last, "error_msg", has_ota ? ota_st.error_msg : "");
        cJSON_AddItemToObject(root, "last_update", last);
    }

    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_ota_upload(httpd_req_t *req)
{
    if (!app_api_try_acquire_ota()) {
        return app_api_send_error(req, "409 Conflict", "OTA_IN_PROGRESS", "OTA update already in progress");
    }

    bool do_reboot = true;
    char reboot_param[16];
    if (app_api_get_query_param(req, "reboot", reboot_param, sizeof(reboot_param))) {
        if (strcasecmp(reboot_param, "false") == 0 || strcmp(reboot_param, "0") == 0) {
            do_reboot = false;
        }
    }

    if (req->content_len <= 0) {
        app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Пустой файл прошивки");
        app_api_release_ota();
        return app_api_send_error(req, "400 Bad Request", "EMPTY_IMAGE", "Empty firmware image");
    }

    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Раздел OTA не найден");
        app_api_release_ota();
        return app_api_send_error(req, "500 Internal Server Error", "NO_OTA_PARTITION", "No OTA partition found");
    }

    size_t expected_len = (size_t)req->content_len;
    if (expected_len > update_partition->size) {
        app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Размер прошивки превышает раздел OTA");
        app_api_release_ota();
        return app_api_send_error(req, "413 Payload Too Large", "IMAGE_TOO_LARGE",
                                  "Firmware image exceeds OTA partition size");
    }

    char *buf = (char *)malloc(1024);
    if (buf == NULL) {
        app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Нехватка памяти для OTA");
        app_api_release_ota();
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    ESP_LOGI(TAG, "Starting HTTP OTA update (size=%zu, reboot=%d)...", expected_len, do_reboot);

    esp_ota_handle_t ota_handle = 0;
    bool ota_started = false;
    bool first_chunk = true;
    int received = 0;
    int timeout_retries = 0;
    size_t total_received = 0;

    while (total_received < expected_len) {
        size_t to_read = MIN((size_t)1024, expected_len - total_received);
        received = httpd_req_recv(req, buf, to_read);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeout_retries <= 5) {
                continue;
            }
            ESP_LOGE(TAG, "HTTP OTA receive timed out after retries");
            break;
        }
        if (received <= 0) {
            break;
        }
        timeout_retries = 0;

        if (first_chunk) {
            first_chunk = false;
            if ((uint8_t)buf[0] != 0xE9) {
                ESP_LOGE(TAG, "Invalid OTA magic byte: 0x%02X", (uint8_t)buf[0]);
                free(buf);
                app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Неверный заголовок файла (0xE9)");
                app_api_release_ota();
                return app_api_send_error(req, "400 Bad Request", "INVALID_IMAGE_HEADER",
                                          "Invalid ESP32 image header (0xE9 expected)");
            }

            esp_err_t err = esp_ota_begin(update_partition, expected_len, &ota_handle);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
                free(buf);
                app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Ошибка esp_ota_begin");
                app_api_release_ota();
                return app_api_send_error(req, "500 Internal Server Error", "OTA_BEGIN_FAILED", "esp_ota_begin failed");
            }
            ota_started = true;
        }

        esp_err_t err = esp_ota_write(ota_handle, buf, (size_t)received);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            esp_ota_abort(ota_handle);
            free(buf);
            app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Сбой записи в Flash");
            app_api_release_ota();
            return app_api_send_error(req, "500 Internal Server Error", "OTA_WRITE_FAILED", "OTA flash write failed");
        }
        total_received += (size_t)received;
    }

    free(buf);

    if (received < 0 || total_received != expected_len || !ota_started) {
        ESP_LOGE(TAG, "HTTP OTA interrupted: received=%d, total=%zu/%zu",
                 received, total_received, expected_len);
        if (ota_started) {
            esp_ota_abort(ota_handle);
        }
        app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Обрыв сетевого соединения");
        app_api_release_ota();
        return app_api_send_error(req, "500 Internal Server Error", "OTA_INTERRUPTED",
                                  "Firmware upload interrupted");
    }

    esp_err_t err = esp_ota_end(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Ошибка валидации SHA-256");
        app_api_release_ota();
        return app_api_send_error(req, "400 Bad Request", "OTA_VALIDATION_FAILED",
                                  "Firmware validation (SHA-256) failed");
    }

    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        app_ota_save_status(APP_OTA_SRC_WEB, false, false, false, "Ошибка выбора загрузочного раздела");
        app_api_release_ota();
        return app_api_send_error(req, "500 Internal Server Error", "OTA_BOOT_SET_FAILED",
                                  "Failed to set boot partition");
    }

    app_ota_save_status(APP_OTA_SRC_WEB, true, false, true, "");
    ESP_LOGI(TAG, "HTTP OTA upload completed (%zu bytes, partition=%s)", expected_len, update_partition->label);

    cJSON *root = cJSON_CreateObject();
    if (root != NULL) {
        cJSON_AddStringToObject(root, "status", do_reboot ? "accepted" : "ok");
        cJSON_AddStringToObject(root, "partition", update_partition->label);
        cJSON_AddNumberToObject(root, "bytes_written", (double)total_received);
        cJSON_AddBoolToObject(root, "reboot_scheduled", do_reboot);
    }

    if (do_reboot) {
        /* Оставляем s_ota_sem занятым до перезагрузки, чтобы исключить параллельное OTA */
        app_api_schedule_reboot(3000, false);
        return app_api_send_json(req, "202 Accepted", root);
    }

    app_api_release_ota();
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_ota_confirm(httpd_req_t *req)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    bool was_pending = (running != NULL &&
                        esp_ota_get_state_partition(running, &state) == ESP_OK &&
                        state == ESP_OTA_IMG_PENDING_VERIFY);

    esp_err_t err = app_ota_mark_valid();
    if (err != ESP_OK) {
        return app_api_send_error(req, "500 Internal Server Error", "OTA_CONFIRM_FAILED",
                                  "Failed to confirm running firmware");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddBoolToObject(root, "confirmed", true);
    cJSON_AddBoolToObject(root, "was_pending_verify", was_pending);
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_ota_rollback(httpd_req_t *req)
{
    if (!esp_ota_check_rollback_is_possible()) {
        return app_api_send_error(req, "409 Conflict", "ROLLBACK_UNAVAILABLE",
                                  "No valid previous OTA partition available for rollback");
    }

    ESP_LOGW(TAG, "OTA rollback requested via REST API v1");
    app_api_schedule_reboot(1000, true);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "accepted");
    cJSON_AddNumberToObject(root, "delay_ms", 1000);
    cJSON_AddStringToObject(root, "message", "OTA rollback scheduled");
    return app_api_send_json(req, "202 Accepted", root);
}

static esp_err_t handle_logs_live_get(httpd_req_t *req)
{
    return stream_dram_logs(req);
}

static esp_err_t handle_logs_live_delete(httpd_req_t *req)
{
    app_log_buffer_clear();
    return app_api_send_no_content(req);
}

static esp_err_t handle_logs_syslog_get(httpd_req_t *req)
{
    if (!app_api_try_acquire_sd_stream()) {
        return app_api_send_error(req, "409 Conflict", "SD_STREAM_BUSY",
                                  "Another SD card download is already in progress");
    }

    char snapshot_path[64] = { 0 };
    long file_size = 0;
    esp_err_t prep_err = app_syslog_prepare_download(snapshot_path, sizeof(snapshot_path), &file_size);

    char filename[64];
    char disp_hdr[112];

    if (prep_err == ESP_OK) {
        char *chunk = (char *)malloc(2048);
        if (chunk == NULL) {
            app_syslog_finish_download(snapshot_path, false, 0);
            app_api_release_sd_stream();
            return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
        }

        FILE *f = NULL;
        if (g_sd_mutex != NULL && app_sdcard_is_mounted()) {
            xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
            if (app_sdcard_is_mounted()) {
                f = fopen(snapshot_path, "rb");
            }
            xSemaphoreGive(g_sd_mutex);
        }

        if (f == NULL) {
            free(chunk);
            app_syslog_finish_download(snapshot_path, false, 0);
            app_api_release_sd_stream();
            return app_api_send_error(req, "500 Internal Server Error", "SYSLOG_OPEN_FAILED",
                                      "Failed to open syslog snapshot");
        }

        build_syslog_filename(false, filename, sizeof(filename));
        snprintf(disp_hdr, sizeof(disp_hdr), "attachment; filename=\"%s\"", filename);
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr);
        httpd_resp_set_hdr(req, "X-Log-Source", "sdcard");

        bool transfer_ok = true;
        size_t total_sent = 0;

        while (true) {
            size_t r = 0;
            bool sd_ok = false;

            /* Захватываем g_sd_mutex только на чтение чанка, освобождаем перед сетевым I/O */
            xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
            if (app_sdcard_is_mounted()) {
                sd_ok = true;
                r = fread(chunk, 1, 2048, f);
            }
            xSemaphoreGive(g_sd_mutex);

            if (!sd_ok) {
                transfer_ok = false;
                break;
            }
            if (r == 0) {
                break;
            }
            if (httpd_resp_send_chunk(req, chunk, (ssize_t)r) != ESP_OK) {
                transfer_ok = false;
                break;
            }
            total_sent += r;
        }

        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        if (app_sdcard_is_mounted()) {
            fclose(f);
        }
        xSemaphoreGive(g_sd_mutex);

        free(chunk);
        if (transfer_ok) {
            httpd_resp_send_chunk(req, NULL, 0);
        }
        app_syslog_finish_download(snapshot_path, transfer_ok, total_sent);
        app_api_release_sd_stream();
        return transfer_ok ? ESP_OK : ESP_FAIL;
    }

    if (prep_err == ESP_ERR_INVALID_STATE || prep_err == ESP_ERR_NOT_FOUND) {
        build_syslog_filename(true, filename, sizeof(filename));
        snprintf(disp_hdr, sizeof(disp_hdr), "attachment; filename=\"%s\"", filename);
        httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr);
        httpd_resp_set_hdr(req, "X-Log-Source", "dram");

        esp_err_t res = stream_dram_logs(req);
        app_api_release_sd_stream();
        return res;
    }

    ESP_LOGE(TAG, "app_syslog_prepare_download failed: %s", esp_err_to_name(prep_err));
    app_api_release_sd_stream();
    return app_api_send_error(req, "500 Internal Server Error", "SYSLOG_PREP_FAILED",
                              "Failed to prepare syslog download");
}

// ====================================================================================
// Роутер домена system / ota / logs
// ====================================================================================

esp_err_t app_api_route_system(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled)
{
    if (strcmp(path, "/api/v1") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_index(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/health") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_health(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/status") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_status(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/system/info") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_system_info(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/system/reboot") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_reboot(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/system/buzzer") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_buzzer(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/ota") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_ota_get(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/ota/upload") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_ota_upload(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/ota/confirm") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_ota_confirm(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/ota/rollback") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_ota_rollback(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/logs/live") == 0) {
        *allowed_mask |= APP_API_METHOD_GET | APP_API_METHOD_DELETE;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_logs_live_get(req);
        }
        if (req->method == HTTP_DELETE) {
            *handled = true;
            return handle_logs_live_delete(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/logs/syslog") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_logs_syslog_get(req);
        }
        return ESP_OK;
    }

    return ESP_OK;
}
