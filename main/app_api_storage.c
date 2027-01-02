/**
 * @file app_api_storage.c
 * @brief Доменный роутер SD-хранилища, файловых операций и конфигурации REST API v1.
 */

#include "app_api_handlers.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app_config.h"
#include "app_ftp.h"
#include "app_gpx.h"
#include "app_sdcard.h"
#include "app_wigle.h"

typedef struct {
    const char *name;
    const char *path;
    bool allow_rw; // true для .rd/.sd (разрешены скачивание и удаление), false для .wk
    bool is_rd;
    bool is_gps_wk;
    bool is_wifi_wk;
} dir_entry_t;

static const dir_entry_t s_allowed_dirs[] = {
    { "gps.wk",  DIR_GPS_WK,  false, false, true,  false },
    { "gps.rd",  DIR_GPS_RD,  true,  true,  false, false },
    { "gps.sd",  DIR_GPS_SD,  true,  false, false, false },
    { "wifi.wk", DIR_WIFI_WK, false, false, false, true  },
    { "wifi.rd", DIR_WIFI_RD, true,  true,  false, false },
    { "wifi.sd", DIR_WIFI_SD, true,  false, false, false },
};

static const dir_entry_t *find_dir_entry(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(s_allowed_dirs) / sizeof(s_allowed_dirs[0]); i++) {
        if (strcmp(s_allowed_dirs[i].name, name) == 0) {
            return &s_allowed_dirs[i];
        }
    }
    return NULL;
}

static bool is_valid_filename(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    if (strstr(name, "..") != NULL) {
        return false;
    }

    size_t len = 0;
    for (; name[len] != '\0'; len++) {
        unsigned char c = (unsigned char)name[len];
        if (c < 0x20 || c > 0x7E || c == '/' || c == '\\' || c == '%' || c == '"' || c == ';') {
            return false;
        }
    }
    return (len > 0 && len <= 128);
}

static bool parse_u32_param(const char *str, uint32_t *out)
{
    if (str == NULL || str[0] == '\0' || str[0] == '-') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    unsigned long val = strtoul(str, &end, 10);
    if (errno != 0 || end == str || *end != '\0') {
        return false;
    }
    *out = (uint32_t)val;
    return true;
}

static const char *mime_type_for_filename(const char *name)
{
    size_t len = strlen(name);
    if (len >= 4 && strcasecmp(name + len - 4, ".gpx") == 0) {
        return "application/gpx+xml";
    }
    if (len >= 4 && strcasecmp(name + len - 4, ".csv") == 0) {
        return "text/csv; charset=utf-8";
    }
    return "application/octet-stream";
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

static bool configs_equal(const app_config_t *a, const app_config_t *b)
{
    return strcmp(a->wifi_ssid, b->wifi_ssid) == 0 &&
           strcmp(a->wifi_passwd, b->wifi_passwd) == 0 &&
           strcmp(a->ftp_address, b->ftp_address) == 0 &&
           strcmp(a->ftp_user, b->ftp_user) == 0 &&
           strcmp(a->ftp_passwd, b->ftp_passwd) == 0 &&
           a->ftp_port == b->ftp_port &&
           a->filesize_limit == b->filesize_limit &&
           a->gps_send == b->gps_send &&
           a->wifi_send == b->wifi_send &&
           a->ftp_beep == b->ftp_beep &&
           strcmp(a->module_id, b->module_id) == 0 &&
           a->pacc_mask == b->pacc_mask &&
           a->pdop_mask == b->pdop_mask &&
           a->timezone_offset == b->timezone_offset &&
           a->webserver_enable == b->webserver_enable &&
           strcmp(a->webserver_user, b->webserver_user) == 0 &&
           strcmp(a->webserver_passwd, b->webserver_passwd) == 0 &&
           a->min_track_size == b->min_track_size &&
           strcmp(a->api_token, b->api_token) == 0 &&
           strcmp(a->cors_origin, b->cors_origin) == 0;
}

static cJSON *config_to_masked_json(const app_config_t *cfg)
{
    cJSON *obj = cJSON_CreateObject();
    if (obj == NULL) {
        return NULL;
    }

    cJSON_AddStringToObject(obj, "ssid", cfg->wifi_ssid);
    cJSON_AddBoolToObject(obj, "wifipasswd_set", cfg->wifi_passwd[0] != '\0');
    cJSON_AddStringToObject(obj, "ftpaddress", cfg->ftp_address);
    cJSON_AddStringToObject(obj, "ftpuser", cfg->ftp_user);
    cJSON_AddBoolToObject(obj, "ftppassword_set", cfg->ftp_passwd[0] != '\0');
    cJSON_AddNumberToObject(obj, "ftpport", cfg->ftp_port);
    cJSON_AddNumberToObject(obj, "filesize", (double)cfg->filesize_limit);
    cJSON_AddBoolToObject(obj, "gpssend", cfg->gps_send);
    cJSON_AddBoolToObject(obj, "wifisend", cfg->wifi_send);
    cJSON_AddBoolToObject(obj, "ftpbeep", cfg->ftp_beep);
    cJSON_AddStringToObject(obj, "moduleid", cfg->module_id);
    cJSON_AddNumberToObject(obj, "paccmask", cfg->pacc_mask);
    cJSON_AddNumberToObject(obj, "pdopmask", cfg->pdop_mask);
    cJSON_AddNumberToObject(obj, "timezone", cfg->timezone_offset);
    cJSON_AddNumberToObject(obj, "min_track_size", (double)cfg->min_track_size);
    cJSON_AddBoolToObject(obj, "webserverenable", cfg->webserver_enable);
    cJSON_AddStringToObject(obj, "webuser", cfg->webserver_user);
    cJSON_AddBoolToObject(obj, "webpassword_set", cfg->webserver_passwd[0] != '\0');
    cJSON_AddBoolToObject(obj, "api_token_set", cfg->api_token[0] != '\0');
    cJSON_AddStringToObject(obj, "cors_origin", cfg->cors_origin);
    return obj;
}

// ====================================================================================
// Обработчики storage и files
// ====================================================================================

static esp_err_t handle_storage_get(httpd_req_t *req)
{
    app_sdcard_info_t info;
    memset(&info, 0, sizeof(info));
    app_sdcard_get_info(&info);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddBoolToObject(root, "mounted", info.mounted);
    if (info.mounted) {
        cJSON_AddNumberToObject(root, "total_bytes", (double)info.total_bytes);
        cJSON_AddNumberToObject(root, "free_bytes", (double)info.free_bytes);
        cJSON_AddStringToObject(root, "card_name", info.card_name);
        cJSON_AddNumberToObject(root, "card_capacity_bytes", (double)info.card_capacity_bytes);
        cJSON_AddNumberToObject(root, "sector_size_bytes", info.sector_size_bytes);
        cJSON_AddNumberToObject(root, "freq_khz", info.freq_khz);

        cJSON *dirs = cJSON_CreateObject();
        if (dirs != NULL) {
            cJSON_AddNumberToObject(dirs, "gps.wk", info.gps_wk_count);
            cJSON_AddNumberToObject(dirs, "gps.rd", info.gps_rd_count);
            cJSON_AddNumberToObject(dirs, "gps.sd", info.gps_sd_count);
            cJSON_AddNumberToObject(dirs, "wifi.wk", info.wifi_wk_count);
            cJSON_AddNumberToObject(dirs, "wifi.rd", info.wifi_rd_count);
            cJSON_AddNumberToObject(dirs, "wifi.sd", info.wifi_sd_count);
            cJSON_AddItemToObject(root, "dirs", dirs);
        }
    }

    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_files_list(httpd_req_t *req)
{
    char dir_name[32];
    if (!app_api_get_query_param(req, "dir", dir_name, sizeof(dir_name))) {
        return app_api_send_error(req, "400 Bad Request", "MISSING_DIR", "Query parameter 'dir' is required");
    }

    const dir_entry_t *entry = find_dir_entry(dir_name);
    if (entry == NULL) {
        return app_api_send_error(req, "400 Bad Request", "INVALID_DIR", "Unknown directory name");
    }

    uint32_t limit = 50;
    uint32_t offset = 0;
    char param[32];

    if (app_api_get_query_param(req, "limit", param, sizeof(param))) {
        if (!parse_u32_param(param, &limit) || limit < 1 || limit > 100) {
            return app_api_send_error(req, "400 Bad Request", "INVALID_PARAM",
                                      "Parameter 'limit' must be in range 1..100");
        }
    }
    if (app_api_get_query_param(req, "offset", param, sizeof(param))) {
        if (!parse_u32_param(param, &offset)) {
            return app_api_send_error(req, "400 Bad Request", "INVALID_PARAM", "Invalid 'offset' parameter");
        }
    }

    if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }

    /* Храним в heap только имена файлов, попавших в текущую страницу [offset, offset + limit) */
    char **page_names = (char **)calloc(limit, sizeof(char *));
    if (page_names == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    uint32_t total = 0;
    uint32_t saved = 0;
    bool open_ok = false;

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (app_sdcard_is_mounted()) {
        DIR *dir = opendir(entry->path);
        if (dir != NULL) {
            open_ok = true;
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                    continue;
                }
                if (ent->d_type == DT_DIR) {
                    continue;
                }
                if (total >= offset && saved < limit) {
                    size_t nlen = strlen(ent->d_name);
                    char *copy = (char *)malloc(nlen + 1);
                    if (copy != NULL) {
                        memcpy(copy, ent->d_name, nlen + 1);
                        page_names[saved++] = copy;
                    }
                }
                total++;
            }
            closedir(dir);
        }
    }
    xSemaphoreGive(g_sd_mutex);

    if (!open_ok) {
        free(page_names);
        if (!app_sdcard_is_mounted()) {
            return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
        }
        return app_api_send_error(req, "500 Internal Server Error", "DIR_OPEN_FAILED", "Failed to open directory");
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *files_arr = (root != NULL) ? cJSON_CreateArray() : NULL;
    if (root == NULL || files_arr == NULL) {
        if (root != NULL) {
            cJSON_Delete(root);
        }
        for (uint32_t i = 0; i < saved; i++) {
            free(page_names[i]);
        }
        free(page_names);
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddStringToObject(root, "dir", entry->name);
    cJSON_AddNumberToObject(root, "offset", offset);
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON_AddNumberToObject(root, "total", total);
    cJSON_AddBoolToObject(root, "has_more", (offset + saved) < total);

    char full_path[280];
    for (uint32_t i = 0; i < saved; i++) {
        struct stat st;
        bool stat_ok = false;
        int n = snprintf(full_path, sizeof(full_path), "%s/%s", entry->path, page_names[i]);
        if (n > 0 && (size_t)n < sizeof(full_path)) {
            xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
            if (app_sdcard_is_mounted()) {
                stat_ok = (stat(full_path, &st) == 0);
            }
            xSemaphoreGive(g_sd_mutex);
        }

        cJSON *item = cJSON_CreateObject();
        if (item != NULL) {
            cJSON_AddStringToObject(item, "name", page_names[i]);
            cJSON_AddNumberToObject(item, "size_bytes", stat_ok ? (double)st.st_size : 0.0);

            char iso_buf[32];
            if (stat_ok && app_api_format_iso8601(st.st_mtime, iso_buf, sizeof(iso_buf))) {
                cJSON_AddStringToObject(item, "mtime_utc", iso_buf);
            } else {
                cJSON_AddNullToObject(item, "mtime_utc");
            }

            bool active = false;
            if (entry->is_gps_wk) {
                active = app_gpx_is_active_file(page_names[i]);
            } else if (entry->is_wifi_wk) {
                active = app_wigle_is_active_file(page_names[i]);
            }
            cJSON_AddBoolToObject(item, "active", active);
            cJSON_AddItemToArray(files_arr, item);
        }

        free(page_names[i]);
    }
    free(page_names);

    cJSON_AddItemToObject(root, "files", files_arr);
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_file_download(httpd_req_t *req, const dir_entry_t *entry, const char *filename)
{
    if (!app_api_try_acquire_sd_stream()) {
        return app_api_send_error(req, "409 Conflict", "SD_STREAM_BUSY",
                                  "Another SD card download is already in progress");
    }

    if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        app_api_release_sd_stream();
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }

    char full_path[192];
    int pn = snprintf(full_path, sizeof(full_path), "%s/%s", entry->path, filename);
    if (pn <= 0 || (size_t)pn >= sizeof(full_path)) {
        app_api_release_sd_stream();
        return app_api_send_error(req, "400 Bad Request", "INVALID_FILENAME", "Filename is too long");
    }

    FILE *f = NULL;
    bool exists_file = false;
    bool sd_mounted = false;

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (app_sdcard_is_mounted()) {
        sd_mounted = true;
        struct stat st;
        if (stat(full_path, &st) == 0 && S_ISREG(st.st_mode)) {
            exists_file = true;
            f = fopen(full_path, "rb");
        }
    }
    xSemaphoreGive(g_sd_mutex);

    if (!sd_mounted) {
        app_api_release_sd_stream();
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }
    if (!exists_file || f == NULL) {
        app_api_release_sd_stream();
        return app_api_send_error(req, "404 Not Found", "FILE_NOT_FOUND", "File not found");
    }

    char *chunk = (char *)malloc(2048);
    if (chunk == NULL) {
        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        if (app_sdcard_is_mounted()) {
            fclose(f);
        }
        xSemaphoreGive(g_sd_mutex);
        app_api_release_sd_stream();
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    char disp_hdr[192];
    snprintf(disp_hdr, sizeof(disp_hdr), "attachment; filename=\"%s\"", filename);
    httpd_resp_set_type(req, mime_type_for_filename(filename));
    httpd_resp_set_hdr(req, "Content-Disposition", disp_hdr);

    bool transfer_ok = true;
    while (true) {
        size_t r = 0;
        bool sd_ok = false;

        /* Не удерживаем g_sd_mutex во время сетевой отправки httpd_resp_send_chunk */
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
    }

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (app_sdcard_is_mounted()) {
        fclose(f);
    }
    xSemaphoreGive(g_sd_mutex);

    free(chunk);
    esp_err_t res = transfer_ok ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
    app_api_release_sd_stream();
    return res;
}

static esp_err_t handle_file_delete(httpd_req_t *req, const dir_entry_t *entry, const char *filename)
{
    if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }

    if (entry->is_rd) {
        app_ftp_status_t ftp_st;
        app_ftp_get_status(&ftp_st);
        if (ftp_st.busy) {
            return app_api_send_error(req, "409 Conflict", "FTP_BUSY",
                                      "Cannot delete file from .rd while FTP upload is active");
        }
    }

    char full_path[192];
    int pn = snprintf(full_path, sizeof(full_path), "%s/%s", entry->path, filename);
    if (pn <= 0 || (size_t)pn >= sizeof(full_path)) {
        return app_api_send_error(req, "400 Bad Request", "INVALID_FILENAME", "Filename is too long");
    }

    bool sd_mounted = false;
    bool exists_file = false;
    int unlink_ret = -1;

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    if (app_sdcard_is_mounted()) {
        sd_mounted = true;
        struct stat st;
        if (stat(full_path, &st) == 0 && S_ISREG(st.st_mode)) {
            exists_file = true;
            unlink_ret = unlink(full_path);
        }
    }
    xSemaphoreGive(g_sd_mutex);

    if (!sd_mounted) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }
    if (!exists_file) {
        return app_api_send_error(req, "404 Not Found", "FILE_NOT_FOUND", "File not found");
    }
    if (unlink_ret != 0) {
        return app_api_send_error(req, "500 Internal Server Error", "DELETE_FAILED", "Failed to delete file");
    }

    return app_api_send_no_content(req);
}

// ====================================================================================
// Обработчики config
// ====================================================================================

static esp_err_t handle_config_get(httpd_req_t *req)
{
    app_config_t def_cfg;
    app_config_get_defaults(&def_cfg);

    app_config_t saved_cfg;
    app_config_get_defaults(&saved_cfg);
    bool saved_ok = app_sdcard_is_mounted() && app_config_read_sd_json(&saved_cfg);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddItemToObject(root, "active", config_to_masked_json(&g_app_config));
    if (saved_ok) {
        cJSON_AddItemToObject(root, "saved", config_to_masked_json(&saved_cfg));
    } else {
        cJSON_AddNullToObject(root, "saved");
    }
    cJSON_AddItemToObject(root, "defaults", config_to_masked_json(&def_cfg));
    cJSON_AddBoolToObject(root, "reboot_required", saved_ok && !configs_equal(&saved_cfg, &g_app_config));

    const char *ro_fields[] = { "ssid", "ftpaddress", "ftpuser", "webuser" };
    cJSON_AddItemToObject(root, "readonly_fields", cJSON_CreateStringArray(ro_fields, 4));
    return app_api_send_json(req, "200 OK", root);
}

static bool validate_readonly_str(const cJSON *json, const char *key, const char *current_val, bool *is_forbidden)
{
    *is_forbidden = false;
    cJSON *item = cJSON_GetObjectItem(json, key);
    if (item == NULL) {
        return true;
    }
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        return false;
    }
    if (strcmp(item->valuestring, current_val) != 0) {
        *is_forbidden = true;
        return false;
    }
    return true;
}

static esp_err_t handle_config_patch(httpd_req_t *req)
{
    if (!app_sdcard_is_mounted()) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }

    cJSON *json = NULL;
    if (app_api_read_json_body(req, 4096, &json) != ESP_OK) {
        return ESP_OK;
    }

    /* Проверка неизменяемых полей */
    const struct {
        const char *key;
        const char *cur;
    } ro_checks[] = {
        { "ssid",       g_app_config.wifi_ssid },
        { "ftpaddress", g_app_config.ftp_address },
        { "ftpuser",    g_app_config.ftp_user },
        { "webuser",    g_app_config.webserver_user },
    };

    for (size_t i = 0; i < sizeof(ro_checks) / sizeof(ro_checks[0]); i++) {
        bool forbidden = false;
        if (!validate_readonly_str(json, ro_checks[i].key, ro_checks[i].cur, &forbidden)) {
            cJSON_Delete(json);
            if (forbidden) {
                return app_api_send_error(req, "403 Forbidden", "READONLY_FIELD",
                                          "Modification of read-only connection fields is forbidden");
            }
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "Read-only field must be a string");
        }
    }

    /* Базой служит сохранённый config.json на SD, при отсутствии — оперативный g_app_config */
    app_config_t next_cfg = g_app_config;
    app_config_t sd_cfg;
    app_config_get_defaults(&sd_cfg);
    if (app_config_read_sd_json(&sd_cfg)) {
        next_cfg = sd_cfg;
    }

    cJSON *item = NULL;
    int64_t num = 0;

    if ((item = cJSON_GetObjectItem(json, "ftpport")) != NULL) {
        if (!json_get_exact_int(item, 1, 65535, &num)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "ftpport must be in 1..65535");
        }
        next_cfg.ftp_port = (uint16_t)num;
    }
    if ((item = cJSON_GetObjectItem(json, "filesize")) != NULL) {
        if (!json_get_exact_int(item, 1024, 104857600, &num)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "filesize must be in 1024..104857600");
        }
        next_cfg.filesize_limit = (uint32_t)num;
    }
    if ((item = cJSON_GetObjectItem(json, "min_track_size")) != NULL) {
        if (!json_get_exact_int(item, 1, 10485760, &num)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "min_track_size must be in 1..10485760");
        }
        next_cfg.min_track_size = (uint32_t)num;
    }
    if ((item = cJSON_GetObjectItem(json, "timezone")) != NULL) {
        if (!json_get_exact_int(item, -12, 14, &num)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "timezone must be in -12..14");
        }
        next_cfg.timezone_offset = (int8_t)num;
    }
    if ((item = cJSON_GetObjectItem(json, "paccmask")) != NULL) {
        if (!json_get_exact_int(item, 0, 65535, &num)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "paccmask must be in 0..65535");
        }
        next_cfg.pacc_mask = (uint16_t)num;
    }
    if ((item = cJSON_GetObjectItem(json, "pdopmask")) != NULL) {
        if (!json_get_exact_int(item, 0, 65535, &num)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "pdopmask must be in 0..65535");
        }
        next_cfg.pdop_mask = (uint16_t)num;
    }

    if ((item = cJSON_GetObjectItem(json, "gpssend")) != NULL) {
        if (!cJSON_IsBool(item)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "gpssend must be boolean");
        }
        next_cfg.gps_send = cJSON_IsTrue(item);
    }
    if ((item = cJSON_GetObjectItem(json, "wifisend")) != NULL) {
        if (!cJSON_IsBool(item)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "wifisend must be boolean");
        }
        next_cfg.wifi_send = cJSON_IsTrue(item);
    }
    if ((item = cJSON_GetObjectItem(json, "ftpbeep")) != NULL) {
        if (!cJSON_IsBool(item)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "ftpbeep must be boolean");
        }
        next_cfg.ftp_beep = cJSON_IsTrue(item);
    }
    if ((item = cJSON_GetObjectItem(json, "webserverenable")) != NULL) {
        if (!cJSON_IsBool(item)) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "webserverenable must be boolean");
        }
        next_cfg.webserver_enable = cJSON_IsTrue(item);
    }

    if ((item = cJSON_GetObjectItem(json, "moduleid")) != NULL) {
        if (!cJSON_IsString(item) || item->valuestring == NULL) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "moduleid must be string");
        }
        size_t len = strlen(item->valuestring);
        if (len < 1 || len > 7) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "moduleid length must be 1..7");
        }
        strncpy(next_cfg.module_id, item->valuestring, sizeof(next_cfg.module_id) - 1);
        next_cfg.module_id[sizeof(next_cfg.module_id) - 1] = '\0';
    }

    if ((item = cJSON_GetObjectItem(json, "cors_origin")) != NULL) {
        if (!cJSON_IsString(item) || item->valuestring == NULL) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR", "cors_origin must be string");
        }
        size_t len = strlen(item->valuestring);
        if (len > 63) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "cors_origin length must be 0..63");
        }
        strncpy(next_cfg.cors_origin, item->valuestring, sizeof(next_cfg.cors_origin) - 1);
        next_cfg.cors_origin[sizeof(next_cfg.cors_origin) - 1] = '\0';
    }

    /* Пароли обновляются только при передаче непустой строки */
    if ((item = cJSON_GetObjectItem(json, "wifipasswd")) != NULL) {
        if (!cJSON_IsString(item) || item->valuestring == NULL || strlen(item->valuestring) > 63) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "wifipasswd must be string (length 0..63)");
        }
        if (item->valuestring[0] != '\0') {
            strncpy(next_cfg.wifi_passwd, item->valuestring, sizeof(next_cfg.wifi_passwd) - 1);
            next_cfg.wifi_passwd[sizeof(next_cfg.wifi_passwd) - 1] = '\0';
        }
    }
    if ((item = cJSON_GetObjectItem(json, "ftppassword")) != NULL) {
        if (!cJSON_IsString(item) || item->valuestring == NULL || strlen(item->valuestring) > 31) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "ftppassword must be string (length 0..31)");
        }
        if (item->valuestring[0] != '\0') {
            strncpy(next_cfg.ftp_passwd, item->valuestring, sizeof(next_cfg.ftp_passwd) - 1);
            next_cfg.ftp_passwd[sizeof(next_cfg.ftp_passwd) - 1] = '\0';
        }
    }
    if ((item = cJSON_GetObjectItem(json, "webpassword")) != NULL) {
        if (!cJSON_IsString(item) || item->valuestring == NULL || strlen(item->valuestring) > 63) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "webpassword must be string (length 0..63)");
        }
        if (item->valuestring[0] != '\0') {
            strncpy(next_cfg.webserver_passwd, item->valuestring, sizeof(next_cfg.webserver_passwd) - 1);
            next_cfg.webserver_passwd[sizeof(next_cfg.webserver_passwd) - 1] = '\0';
        }
    }

    /* api_token допускает пустую строку для полного отключения Bearer/API-Key */
    if ((item = cJSON_GetObjectItem(json, "api_token")) != NULL) {
        if (!cJSON_IsString(item) || item->valuestring == NULL || strlen(item->valuestring) > 63) {
            cJSON_Delete(json);
            return app_api_send_error(req, "400 Bad Request", "VALIDATION_ERROR",
                                      "api_token must be string (length 0..63)");
        }
        strncpy(next_cfg.api_token, item->valuestring, sizeof(next_cfg.api_token) - 1);
        next_cfg.api_token[sizeof(next_cfg.api_token) - 1] = '\0';
    }

    cJSON_Delete(json);

    esp_err_t err = app_config_save_struct_to_sd(&next_cfg);
    if (err == ESP_ERR_INVALID_STATE) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }
    if (err != ESP_OK) {
        return app_api_send_error(req, "500 Internal Server Error", "CONFIG_SAVE_FAILED",
                                  "Failed to save /sdcard/config.json");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddBoolToObject(root, "reboot_required", !configs_equal(&next_cfg, &g_app_config));
    cJSON_AddItemToObject(root, "saved", config_to_masked_json(&next_cfg));
    cJSON_AddStringToObject(root, "message",
                            "Конфигурация сохранена в /sdcard/config.json. Изменения применятся после перезагрузки.");
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_config_reset(httpd_req_t *req)
{
    if (!app_sdcard_is_mounted()) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }

    app_config_t cur_cfg;
    app_config_get_defaults(&cur_cfg);
    if (!app_config_read_sd_json(&cur_cfg)) {
        cur_cfg = g_app_config;
    }

    app_config_t next_cfg;
    app_config_get_defaults(&next_cfg);

    /* Сохраняем критические параметры подключения и доступа */
    memcpy(next_cfg.wifi_ssid, cur_cfg.wifi_ssid, sizeof(next_cfg.wifi_ssid));
    memcpy(next_cfg.wifi_passwd, cur_cfg.wifi_passwd, sizeof(next_cfg.wifi_passwd));
    memcpy(next_cfg.ftp_address, cur_cfg.ftp_address, sizeof(next_cfg.ftp_address));
    memcpy(next_cfg.ftp_user, cur_cfg.ftp_user, sizeof(next_cfg.ftp_user));
    memcpy(next_cfg.ftp_passwd, cur_cfg.ftp_passwd, sizeof(next_cfg.ftp_passwd));
    next_cfg.webserver_enable = cur_cfg.webserver_enable;
    memcpy(next_cfg.webserver_user, cur_cfg.webserver_user, sizeof(next_cfg.webserver_user));
    memcpy(next_cfg.webserver_passwd, cur_cfg.webserver_passwd, sizeof(next_cfg.webserver_passwd));
    memcpy(next_cfg.api_token, cur_cfg.api_token, sizeof(next_cfg.api_token));
    memcpy(next_cfg.cors_origin, cur_cfg.cors_origin, sizeof(next_cfg.cors_origin));

    esp_err_t err = app_config_save_struct_to_sd(&next_cfg);
    if (err == ESP_ERR_INVALID_STATE) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }
    if (err != ESP_OK) {
        return app_api_send_error(req, "500 Internal Server Error", "CONFIG_SAVE_FAILED",
                                  "Failed to reset /sdcard/config.json");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddBoolToObject(root, "reboot_required", !configs_equal(&next_cfg, &g_app_config));
    cJSON_AddItemToObject(root, "saved", config_to_masked_json(&next_cfg));
    cJSON_AddStringToObject(root, "message",
                            "Параметры сброшены к значениям по умолчанию (параметры доступа и подключения сохранены). Изменения применятся после перезагрузки.");
    return app_api_send_json(req, "200 OK", root);
}

// ====================================================================================
// Роутер домена storage / files / config
// ====================================================================================

esp_err_t app_api_route_storage(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled)
{
    if (strcmp(path, "/api/v1/storage") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_storage_get(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/files") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_files_list(req);
        }
        return ESP_OK;
    }

    static const char *FILES_PREFIX = "/api/v1/files/";
    size_t prefix_len = strlen(FILES_PREFIX);
    if (strncmp(path, FILES_PREFIX, prefix_len) == 0) {
        const char *rest = path + prefix_len;
        const char *slash = strchr(rest, '/');
        if (slash == NULL || slash == rest || slash[1] == '\0' || strchr(slash + 1, '/') != NULL) {
            *handled = true;
            return app_api_send_error(req, "404 Not Found", "NOT_FOUND", "Invalid file resource path");
        }

        size_t dir_len = (size_t)(slash - rest);
        if (dir_len >= 16) {
            *handled = true;
            return app_api_send_error(req, "400 Bad Request", "INVALID_DIR", "Unknown directory name");
        }

        char dir_name[16];
        memcpy(dir_name, rest, dir_len);
        dir_name[dir_len] = '\0';
        const char *filename = slash + 1;

        *allowed_mask |= APP_API_METHOD_GET | APP_API_METHOD_DELETE;
        if (req->method != HTTP_GET && req->method != HTTP_DELETE) {
            return ESP_OK;
        }

        *handled = true;
        const dir_entry_t *entry = find_dir_entry(dir_name);
        if (entry == NULL) {
            return app_api_send_error(req, "400 Bad Request", "INVALID_DIR", "Unknown directory name");
        }
        if (!entry->allow_rw) {
            return app_api_send_error(req, "403 Forbidden", "FORBIDDEN_WORK_DIR",
                                      "Direct download/delete of .wk working files is forbidden");
        }
        if (!is_valid_filename(filename)) {
            return app_api_send_error(req, "400 Bad Request", "INVALID_FILENAME", "Invalid filename");
        }

        if (req->method == HTTP_GET) {
            return handle_file_download(req, entry, filename);
        }
        return handle_file_delete(req, entry, filename);
    }

    if (strcmp(path, "/api/v1/config") == 0) {
        *allowed_mask |= APP_API_METHOD_GET | APP_API_METHOD_PATCH;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_config_get(req);
        }
        if (req->method == HTTP_PATCH) {
            *handled = true;
            return handle_config_patch(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/config/reset") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_config_reset(req);
        }
        return ESP_OK;
    }

    return ESP_OK;
}
