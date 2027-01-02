/**
 * @file app_config.c
 * @brief Реализация загрузки настроек из JSON cJSON и гибридного резервирования в NVS.
 */

#include "app_config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include "cJSON.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"

#include "app_sdcard.h"

static const char *TAG = "CONFIG";
#define CONFIG_TMP_PATH     "/sdcard/config.json.tmp"
#define CONFIG_BAK_TMP_PATH "/sdcard/config.json.bak.tmp"

app_config_t g_app_config;

void app_config_get_defaults(app_config_t *cfg)
{
    memset(cfg, 0, sizeof(app_config_t));
    cfg->config_magic = APP_CONFIG_MAGIC;
    strncpy(cfg->wifi_ssid, "ssid", sizeof(cfg->wifi_ssid) - 1);
    strncpy(cfg->wifi_passwd, "wifipassword", sizeof(cfg->wifi_passwd) - 1);
    strncpy(cfg->ftp_address, "192.168.168.100", sizeof(cfg->ftp_address) - 1);
    strncpy(cfg->ftp_user, "ftpuser", sizeof(cfg->ftp_user) - 1);
    strncpy(cfg->ftp_passwd, "ftppasswd", sizeof(cfg->ftp_passwd) - 1);
    cfg->ftp_port = 21;
    cfg->filesize_limit = 1000000UL;
    cfg->gps_send = true;
    cfg->wifi_send = true;
    cfg->ftp_beep = false;
    strncpy(cfg->module_id, "00", sizeof(cfg->module_id) - 1);
    cfg->pacc_mask = 0;
    cfg->pdop_mask = 0;
    cfg->timezone_offset = 5; // По умолчанию UTC+5
    cfg->webserver_enable = false;
    memset(cfg->webserver_user, 0, sizeof(cfg->webserver_user));
    memset(cfg->webserver_passwd, 0, sizeof(cfg->webserver_passwd));
    cfg->min_track_size = 1000; // Минимальный размер файла для переноса (байт)
    memset(cfg->api_token, 0, sizeof(cfg->api_token));     // По умолчанию пусто
    memset(cfg->cors_origin, 0, sizeof(cfg->cors_origin)); // По умолчанию пусто
}

static void app_config_set_defaults(app_config_t *cfg)
{
    app_config_get_defaults(cfg);
}

bool app_config_is_valid(void)
{
    return (g_app_config.config_magic == APP_CONFIG_MAGIC);
}

esp_err_t app_config_save_nvs(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("config", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS handle: %s", esp_err_to_name(err));
        return err;
    }

    g_app_config.config_magic = APP_CONFIG_MAGIC;
    nvs_set_blob(handle, "cfg_blob", &g_app_config, sizeof(app_config_t));
    nvs_commit(handle);
    nvs_close(handle);
    ESP_LOGI(TAG, "Configuration saved & validated in NVS storage (size=%u)", (unsigned)sizeof(app_config_t));
    return ESP_OK;
}

static bool app_config_load_nvs(app_config_t *out_cfg)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("config", NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return false;
    }

    size_t stored_size = 0;
    err = nvs_get_blob(handle, "cfg_blob", NULL, &stored_size);
    if (err != ESP_OK || stored_size == 0) {
        nvs_close(handle);
        return false;
    }

    // Заполняем дефолтными значениями перед чтением блоба для бесшовной OTA-миграции
    app_config_get_defaults(out_cfg);

    /* Читаем блоб целиком во временный буфер: при откате (Rollback) stored_size
     * может быть больше sizeof(app_config_t), и прямое чтение вернёт ESP_ERR_NVS_INVALID_LENGTH */
    void *tmp_buf = malloc(stored_size);
    if (tmp_buf == NULL) {
        nvs_close(handle);
        ESP_LOGE(TAG, "Failed to allocate %u bytes for NVS config blob", (unsigned)stored_size);
        return false;
    }

    size_t read_size = stored_size;
    err = nvs_get_blob(handle, "cfg_blob", tmp_buf, &read_size);
    nvs_close(handle);

    if (err != ESP_OK) {
        free(tmp_buf);
        return false;
    }

    size_t copy_size = (read_size > sizeof(app_config_t)) ? sizeof(app_config_t) : read_size;
    memcpy(out_cfg, tmp_buf, copy_size);
    free(tmp_buf);

    if (out_cfg->config_magic == APP_CONFIG_MAGIC) {
        if (stored_size < sizeof(app_config_t)) {
            ESP_LOGW(TAG, "OTA NVS structure upgrade: stored=%u, current=%u. Upgrading NVS...",
                     (unsigned)stored_size, (unsigned)sizeof(app_config_t));
            g_app_config = *out_cfg;
            app_config_save_nvs();
        } else if (stored_size > sizeof(app_config_t)) {
            ESP_LOGW(TAG, "OTA Rollback detected for NVS config: stored=%u > current=%u. Keeping stored NVS intact.",
                     (unsigned)stored_size, (unsigned)sizeof(app_config_t));
        } else {
            ESP_LOGI(TAG, "Valid configuration restored from NVS");
        }
        return true;
    }
    return false;
}

static bool parse_json_bool(const cJSON *item, bool *out_val)
{
    if (!item) return false;
    if (cJSON_IsBool(item)) {
        *out_val = cJSON_IsTrue(item);
        return true;
    }
    if (cJSON_IsNumber(item)) {
        *out_val = (item->valueint != 0);
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        if (strcasecmp(item->valuestring, "true") == 0 || strcmp(item->valuestring, "1") == 0) {
            *out_val = true;
            return true;
        }
        if (strcasecmp(item->valuestring, "false") == 0 || strcmp(item->valuestring, "0") == 0) {
            *out_val = false;
            return true;
        }
    }
    return false;
}

static bool app_config_parse_json(const char *json_str, app_config_t *cfg)
{
    cJSON *json = cJSON_Parse(json_str);
    if (json == NULL) {
        ESP_LOGE(TAG, "cJSON parse error in config file");
        return false;
    }

    cJSON *item = NULL;
    if ((item = cJSON_GetObjectItem(json, "ssid")) && cJSON_IsString(item)) {
        strncpy(cfg->wifi_ssid, item->valuestring, sizeof(cfg->wifi_ssid) - 1);
    }
    if ((item = cJSON_GetObjectItem(json, "wifipasswd")) && cJSON_IsString(item)) {
        strncpy(cfg->wifi_passwd, item->valuestring, sizeof(cfg->wifi_passwd) - 1);
    }
    if ((item = cJSON_GetObjectItem(json, "ftpaddress")) && cJSON_IsString(item)) {
        strncpy(cfg->ftp_address, item->valuestring, sizeof(cfg->ftp_address) - 1);
    }
    if ((item = cJSON_GetObjectItem(json, "ftpuser")) && cJSON_IsString(item)) {
        strncpy(cfg->ftp_user, item->valuestring, sizeof(cfg->ftp_user) - 1);
    }
    if ((item = cJSON_GetObjectItem(json, "ftppassword")) && cJSON_IsString(item)) {
        strncpy(cfg->ftp_passwd, item->valuestring, sizeof(cfg->ftp_passwd) - 1);
    }
    if ((item = cJSON_GetObjectItem(json, "ftpport")) && cJSON_IsNumber(item)) {
        cfg->ftp_port = (uint16_t)item->valueint;
    }
    if ((item = cJSON_GetObjectItem(json, "filesize")) && cJSON_IsNumber(item)) {
        cfg->filesize_limit = (uint32_t)item->valuedouble;
    }
    if ((item = cJSON_GetObjectItem(json, "gpssend"))) {
        parse_json_bool(item, &cfg->gps_send);
    }
    if ((item = cJSON_GetObjectItem(json, "wifisend"))) {
        parse_json_bool(item, &cfg->wifi_send);
    }
    if ((item = cJSON_GetObjectItem(json, "ftpbeep"))) {
        parse_json_bool(item, &cfg->ftp_beep);
    }
    if ((item = cJSON_GetObjectItem(json, "moduleid")) && cJSON_IsString(item)) {
        strncpy(cfg->module_id, item->valuestring, sizeof(cfg->module_id) - 1);
    }
    if ((item = cJSON_GetObjectItem(json, "pdopmask")) && cJSON_IsNumber(item)) {
        cfg->pdop_mask = (uint16_t)item->valueint;
    }
    if ((item = cJSON_GetObjectItem(json, "paccmask")) && cJSON_IsNumber(item)) {
        cfg->pacc_mask = (uint16_t)item->valueint;
    }

    cJSON *tz_item = cJSON_GetObjectItem(json, "timezone");
    if (!tz_item) tz_item = cJSON_GetObjectItem(json, "timezone_offset");
    if (!tz_item) tz_item = cJSON_GetObjectItem(json, "tz");
    if (tz_item && cJSON_IsNumber(tz_item)) {
        cfg->timezone_offset = (int8_t)tz_item->valueint;
    }

    cJSON *ws_enable = cJSON_GetObjectItem(json, "webserverenable");
    if (!ws_enable) ws_enable = cJSON_GetObjectItem(json, "webserver_enable");
    if (ws_enable) {
        parse_json_bool(ws_enable, &cfg->webserver_enable);
    }

    cJSON *ws_user = cJSON_GetObjectItem(json, "webuser");
    if (!ws_user) ws_user = cJSON_GetObjectItem(json, "webserver_user");
    if (ws_user && cJSON_IsString(ws_user)) {
        strncpy(cfg->webserver_user, ws_user->valuestring, sizeof(cfg->webserver_user) - 1);
    }

    cJSON *ws_pass = cJSON_GetObjectItem(json, "webpassword");
    if (!ws_pass) ws_pass = cJSON_GetObjectItem(json, "webserver_passwd");
    if (ws_pass && cJSON_IsString(ws_pass)) {
        strncpy(cfg->webserver_passwd, ws_pass->valuestring, sizeof(cfg->webserver_passwd) - 1);
    }

    /* min_track_size: минимальный размер файла для переноса из .wk в .rd */
    cJSON *mts_item = cJSON_GetObjectItem(json, "min_track_size");
    if (!mts_item) mts_item = cJSON_GetObjectItem(json, "mintracksize");
    if (mts_item && cJSON_IsNumber(mts_item) && mts_item->valuedouble > 0) {
        cfg->min_track_size = (uint32_t)mts_item->valuedouble;
    }

    /* api_token: Bearer-токен для доступа к REST API */
    cJSON *api_token_item = cJSON_GetObjectItem(json, "api_token");
    if (!api_token_item) api_token_item = cJSON_GetObjectItem(json, "apitoken");
    if (api_token_item && cJSON_IsString(api_token_item)) {
        strncpy(cfg->api_token, api_token_item->valuestring, sizeof(cfg->api_token) - 1);
        cfg->api_token[sizeof(cfg->api_token) - 1] = '\0';
    }

    /* cors_origin: разрешённый Origin для заголовков CORS */
    cJSON *cors_item = cJSON_GetObjectItem(json, "cors_origin");
    if (!cors_item) cors_item = cJSON_GetObjectItem(json, "corsorigin");
    if (cors_item && cJSON_IsString(cors_item)) {
        strncpy(cfg->cors_origin, cors_item->valuestring, sizeof(cfg->cors_origin) - 1);
        cfg->cors_origin[sizeof(cfg->cors_origin) - 1] = '\0';
    }

    cJSON_Delete(json);
    return true;
}

bool app_config_read_sd_json(app_config_t *out_cfg)
{
    if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        return false;
    }

    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
    FILE *f = fopen(CONFIG_FILE_PATH, "r");
    if (f == NULL) {
        xSemaphoreGive(g_sd_mutex);
        ESP_LOGI(TAG, "Config file %s not found", CONFIG_FILE_PATH);
        return false;
    }

    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (fsize <= 0 || fsize > 8192) {
        fclose(f);
        xSemaphoreGive(g_sd_mutex);
        ESP_LOGE(TAG, "Invalid config file size: %ld", fsize);
        return false;
    }

    char *buf = (char *)malloc(fsize + 1);
    if (buf == NULL) {
        fclose(f);
        xSemaphoreGive(g_sd_mutex);
        ESP_LOGE(TAG, "Memory allocation failed for config read");
        return false;
    }

    size_t read_bytes = fread(buf, 1, fsize, f);
    fclose(f);
    xSemaphoreGive(g_sd_mutex);
    
    ESP_LOGI(TAG, "Successfully read %zu bytes from %s", read_bytes, CONFIG_FILE_PATH);
    
    buf[read_bytes] = '\0';

    bool parsed = app_config_parse_json(buf, out_cfg);
    free(buf);
    return parsed;
}

static void log_active_config(void)
{
    /* Пароли (wifi_passwd, ftp_passwd, webserver_passwd) намеренно не логируются */
    ESP_LOGI(TAG, "Config active: module_id='%s', ssid='%s', ftp='%s:%u' (user='%s'), gps_send=%d, wifi_send=%d, ftp_beep=%d",
             g_app_config.module_id, g_app_config.wifi_ssid,
             g_app_config.ftp_address, (unsigned)g_app_config.ftp_port,
             g_app_config.ftp_user, g_app_config.gps_send,
             g_app_config.wifi_send, g_app_config.ftp_beep);
    ESP_LOGI(TAG, "Config params: filesize=%lu, min_track_size=%lu, pdop_mask=%u, pacc_mask=%u, tz=%d, web_en=%d",
             (unsigned long)g_app_config.filesize_limit,
             (unsigned long)g_app_config.min_track_size,
             (unsigned)g_app_config.pdop_mask,
             (unsigned)g_app_config.pacc_mask,
             (int)g_app_config.timezone_offset,
             g_app_config.webserver_enable);
}

esp_err_t app_config_load(void)
{
    app_config_t nvs_cfg;
    app_config_set_defaults(&nvs_cfg);
    bool has_nvs = app_config_load_nvs(&nvs_cfg);

    app_config_t sd_cfg;
    app_config_set_defaults(&sd_cfg);
    bool has_sd = app_config_read_sd_json(&sd_cfg);

    if (!has_nvs) {
        if (has_sd) {
            ESP_LOGI(TAG, "No valid NVS config found. Primary initialization from SD card config.json...");
            g_app_config = sd_cfg;
            app_config_save_nvs();
            log_active_config();
            return ESP_OK;
        } else {
            ESP_LOGE(TAG, "FATAL: Valid NVS config absent AND SD card config.json is unreadable/missing!");
            memset(&g_app_config, 0, sizeof(app_config_t));
            return ESP_ERR_NOT_FOUND;
        }
    }

    // В NVS есть валидная конфигурация: она является основной
    g_app_config = nvs_cfg;

    if (has_sd) {
        // Сравниваем конфигурации
        if (memcmp(&nvs_cfg, &sd_cfg, sizeof(app_config_t)) != 0) {
            ESP_LOGI(TAG, "Config difference detected between SD card and NVS. Updating NVS config from SD file...");
            g_app_config = sd_cfg;
            app_config_save_nvs();
        } else {
            ESP_LOGI(TAG, "NVS config is up-to-date with SD file.");
        }
    } else {
        ESP_LOGI(TAG, "SD config file unreadable/absent. Operating on valid NVS configuration.");
    }

    log_active_config();
    return ESP_OK;
}

/* Копирование файла с fflush + fsync под уже захваченным g_sd_mutex */
static bool copy_file_synced_locked(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (in == NULL) {
        ESP_LOGE(TAG, "copy_file_synced: failed to open src '%s': errno=%d", src, errno);
        return false;
    }

    FILE *out = fopen(dst, "wb");
    if (out == NULL) {
        ESP_LOGE(TAG, "copy_file_synced: failed to open dst '%s': errno=%d", dst, errno);
        fclose(in);
        return false;
    }

    char buf[512];
    size_t r;
    bool ok = true;
    while ((r = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, r, out) != r) {
            ok = false;
            break;
        }
    }
    if (ferror(in) != 0) {
        ok = false;
    }

    int flush_ret = fflush(out);
    int fd = fileno(out);
    int sync_ret = (fd >= 0) ? fsync(fd) : -1;
    int close_ret = fclose(out);
    fclose(in);

    if (!ok || flush_ret != 0 || sync_ret != 0 || close_ret != 0) {
        ESP_LOGE(TAG, "copy_file_synced failed '%s' -> '%s' (errno=%d)", src, dst, errno);
        unlink(dst);
        return false;
    }
    return true;
}

/* Атомарное сохранение отличий cfg от значений по умолчанию в /sdcard/config.json */
static esp_err_t save_config_cjson_diff_to_sd(const app_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    app_config_t def_cfg;
    app_config_get_defaults(&def_cfg);

    cJSON *filtered = cJSON_CreateObject();
    if (filtered == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (strcmp(cfg->wifi_ssid, def_cfg.wifi_ssid) != 0) {
        cJSON_AddStringToObject(filtered, "ssid", cfg->wifi_ssid);
    }
    if (strcmp(cfg->wifi_passwd, def_cfg.wifi_passwd) != 0) {
        cJSON_AddStringToObject(filtered, "wifipasswd", cfg->wifi_passwd);
    }
    if (strcmp(cfg->ftp_address, def_cfg.ftp_address) != 0) {
        cJSON_AddStringToObject(filtered, "ftpaddress", cfg->ftp_address);
    }
    if (strcmp(cfg->ftp_user, def_cfg.ftp_user) != 0) {
        cJSON_AddStringToObject(filtered, "ftpuser", cfg->ftp_user);
    }
    if (strcmp(cfg->ftp_passwd, def_cfg.ftp_passwd) != 0) {
        cJSON_AddStringToObject(filtered, "ftppassword", cfg->ftp_passwd);
    }
    if (cfg->ftp_port != def_cfg.ftp_port) {
        cJSON_AddNumberToObject(filtered, "ftpport", cfg->ftp_port);
    }
    if (cfg->filesize_limit != def_cfg.filesize_limit) {
        cJSON_AddNumberToObject(filtered, "filesize", cfg->filesize_limit);
    }
    if (cfg->gps_send != def_cfg.gps_send) {
        cJSON_AddBoolToObject(filtered, "gpssend", cfg->gps_send);
    }
    if (cfg->wifi_send != def_cfg.wifi_send) {
        cJSON_AddBoolToObject(filtered, "wifisend", cfg->wifi_send);
    }
    if (cfg->ftp_beep != def_cfg.ftp_beep) {
        cJSON_AddBoolToObject(filtered, "ftpbeep", cfg->ftp_beep);
    }
    if (strcmp(cfg->module_id, def_cfg.module_id) != 0) {
        cJSON_AddStringToObject(filtered, "moduleid", cfg->module_id);
    }
    if (cfg->pacc_mask != def_cfg.pacc_mask) {
        cJSON_AddNumberToObject(filtered, "paccmask", cfg->pacc_mask);
    }
    if (cfg->pdop_mask != def_cfg.pdop_mask) {
        cJSON_AddNumberToObject(filtered, "pdopmask", cfg->pdop_mask);
    }
    if (cfg->timezone_offset != def_cfg.timezone_offset) {
        cJSON_AddNumberToObject(filtered, "timezone", cfg->timezone_offset);
    }
    if (cfg->webserver_enable != def_cfg.webserver_enable) {
        cJSON_AddBoolToObject(filtered, "webserverenable", cfg->webserver_enable);
    }
    if (strcmp(cfg->webserver_user, def_cfg.webserver_user) != 0) {
        cJSON_AddStringToObject(filtered, "webuser", cfg->webserver_user);
    }
    if (strcmp(cfg->webserver_passwd, def_cfg.webserver_passwd) != 0) {
        cJSON_AddStringToObject(filtered, "webpassword", cfg->webserver_passwd);
    }
    if (cfg->min_track_size != def_cfg.min_track_size) {
        cJSON_AddNumberToObject(filtered, "min_track_size", cfg->min_track_size);
    }
    if (strcmp(cfg->api_token, def_cfg.api_token) != 0) {
        cJSON_AddStringToObject(filtered, "api_token", cfg->api_token);
    }
    if (strcmp(cfg->cors_origin, def_cfg.cors_origin) != 0) {
        cJSON_AddStringToObject(filtered, "cors_origin", cfg->cors_origin);
    }

    char *formatted_json = cJSON_Print(filtered);
    cJSON_Delete(filtered);

    if (formatted_json == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (g_sd_mutex == NULL || !app_sdcard_is_mounted()) {
        cJSON_free(formatted_json);
        return ESP_ERR_INVALID_STATE;
    }

    size_t json_len = strlen(formatted_json);
    xSemaphoreTake(g_sd_mutex, portMAX_DELAY);

    // 1. Атомарная запись во временный файл /sdcard/config.json.tmp с fsync
    FILE *f_tmp = fopen(CONFIG_TMP_PATH, "w");
    if (f_tmp == NULL) {
        ESP_LOGE(TAG, "Failed to open %s for writing: errno=%d", CONFIG_TMP_PATH, errno);
        xSemaphoreGive(g_sd_mutex);
        cJSON_free(formatted_json);
        return ESP_FAIL;
    }

    size_t written = fwrite(formatted_json, 1, json_len, f_tmp);
    int flush_ret = fflush(f_tmp);
    int fd = fileno(f_tmp);
    int sync_ret = (fd >= 0) ? fsync(fd) : -1;
    int close_ret = fclose(f_tmp);
    cJSON_free(formatted_json);

    if (written != json_len || flush_ret != 0 || sync_ret != 0 || close_ret != 0) {
        ESP_LOGE(TAG, "Failed to write/sync %s (written=%zu/%zu, errno=%d)",
                 CONFIG_TMP_PATH, written, json_len, errno);
        unlink(CONFIG_TMP_PATH);
        xSemaphoreGive(g_sd_mutex);
        return ESP_FAIL;
    }

    // 2. Создаём резервную копию текущего config.json КОПИРОВАНИЕМ (не удаляя рабочий файл!)
    struct stat st;
    if (stat(CONFIG_FILE_PATH, &st) == 0) {
        if (copy_file_synced_locked(CONFIG_FILE_PATH, CONFIG_BAK_TMP_PATH) &&
            app_sdcard_safe_rename(CONFIG_BAK_TMP_PATH, CONFIG_BACKUP_PATH) == ESP_OK) {
            ESP_LOGI(TAG, "Backup created successfully at %s", CONFIG_BACKUP_PATH);
        } else {
            ESP_LOGW(TAG, "Failed to update backup at %s", CONFIG_BACKUP_PATH);
            unlink(CONFIG_BAK_TMP_PATH);
        }
    }

    // 3. Атомарная замена config.json временным файлом
    esp_err_t ren_err = app_sdcard_safe_rename(CONFIG_TMP_PATH, CONFIG_FILE_PATH);

    // 4. При сбое коммита проверяем, не исчез ли рабочий config.json, и восстанавливаем из .bak
    if (ren_err != ESP_OK && stat(CONFIG_FILE_PATH, &st) != 0 && stat(CONFIG_BACKUP_PATH, &st) == 0) {
        ESP_LOGW(TAG, "Restoring %s from backup %s after rename failure...", CONFIG_FILE_PATH, CONFIG_BACKUP_PATH);
        copy_file_synced_locked(CONFIG_BACKUP_PATH, CONFIG_FILE_PATH);
    }

    xSemaphoreGive(g_sd_mutex);

    if (ren_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to commit %s -> %s", CONFIG_TMP_PATH, CONFIG_FILE_PATH);
        return ren_err;
    }

    ESP_LOGI(TAG, "Configuration atomically saved ONLY to SD file %s", CONFIG_FILE_PATH);
    return ESP_OK;
}

esp_err_t app_config_save_json_file_only(const char *json_str)
{
    if (json_str == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    app_config_t parsed_cfg;
    app_config_get_defaults(&parsed_cfg);
    if (!app_config_parse_json(json_str, &parsed_cfg)) {
        ESP_LOGE(TAG, "Failed to parse JSON string for SD file save");
        return ESP_ERR_INVALID_ARG;
    }

    return save_config_cjson_diff_to_sd(&parsed_cfg);
}

esp_err_t app_config_save_struct_to_sd(const app_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return save_config_cjson_diff_to_sd(cfg);
}

