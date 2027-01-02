/**
 * @file app_api_network.c
 * @brief Доменный роутер сетевых эндпоинтов (Wi-Fi, Wigle, FTP) REST API v1.
 */

#include "app_api_handlers.h"

#include <string.h>
#include <time.h>

#include "app_config.h"
#include "app_ftp.h"
#include "app_sdcard.h"
#include "app_wifi.h"
#include "app_wigle.h"

static const char *wifi_state_str(app_wifi_state_t state)
{
    switch (state) {
        case APP_WIFI_STATE_CONNECTING: return "connecting";
        case APP_WIFI_STATE_CONNECTED:  return "connected";
        case APP_WIFI_STATE_LOCKED:     return "locked";
        case APP_WIFI_STATE_IDLE:
        default:                        return "idle";
    }
}

static const char *wigle_state_str(wigle_scan_state_t state)
{
    switch (state) {
        case WIGLE_SCAN_PAUSED:  return "paused";
        case WIGLE_SCAN_BACKOFF: return "backoff";
        case WIGLE_SCAN_ACTIVE:
        default:                 return "active";
    }
}

static esp_err_t handle_wifi_get(httpd_req_t *req)
{
    app_wifi_status_t st;
    app_wifi_get_status(&st);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddBoolToObject(root, "connected", st.connected);
    cJSON_AddStringToObject(root, "state", wifi_state_str(st.state));
    cJSON_AddStringToObject(root, "target_ssid", st.target_ssid);
    cJSON_AddStringToObject(root, "connected_ssid", st.connected_ssid);
    cJSON_AddStringToObject(root, "ip", st.ip);
    cJSON_AddStringToObject(root, "netmask", st.netmask);
    cJSON_AddStringToObject(root, "gateway", st.gateway);
    cJSON_AddNumberToObject(root, "rssi_dbm", st.rssi_dbm);
    cJSON_AddNumberToObject(root, "channel", st.channel);
    cJSON_AddStringToObject(root, "bssid", st.bssid);
    cJSON_AddNumberToObject(root, "retry_count", st.retry_count);
    cJSON_AddNumberToObject(root, "last_disconnect_reason", st.last_disconnect_reason);
    cJSON_AddNumberToObject(root, "event_bits", (double)st.event_bits);
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_wigle_get(httpd_req_t *req)
{
    app_wigle_stats_t st;
    app_wigle_get_stats(&st);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddStringToObject(root, "state", wigle_state_str(st.state));
    cJSON_AddBoolToObject(root, "active_file_open", st.active_file_open);
    cJSON_AddStringToObject(root, "active_file", st.active_file);
    cJSON_AddNumberToObject(root, "current_file_lines", st.current_file_lines);
    cJSON_AddNumberToObject(root, "current_file_size_bytes", (double)st.current_file_size_bytes);
    cJSON_AddNumberToObject(root, "total_lines", st.total_lines);
    cJSON_AddNumberToObject(root, "last_ap_count", st.last_ap_count);
    cJSON_AddBoolToObject(root, "last_target_seen", st.last_target_seen);
    cJSON_AddBoolToObject(root, "last_fix_ok", st.last_fix_ok);
    cJSON_AddNumberToObject(root, "no_fix_skips", st.no_fix_skips);
    cJSON_AddNumberToObject(root, "scan_cycles", st.scan_cycles);
    cJSON_AddNumberToObject(root, "rotations", st.rotations);
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_ftp_get(httpd_req_t *req)
{
    app_ftp_status_t st;
    app_ftp_get_status(&st);

    app_sdcard_info_t sd_info;
    memset(&sd_info, 0, sizeof(sd_info));
    if (app_sdcard_is_mounted()) {
        app_sdcard_get_info(&sd_info);
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddBoolToObject(root, "busy", st.busy);
    char iso_buf[32];
    if (app_api_format_iso8601((time_t)st.last_session_ts, iso_buf, sizeof(iso_buf))) {
        cJSON_AddStringToObject(root, "last_session_utc", iso_buf);
    } else {
        cJSON_AddNullToObject(root, "last_session_utc");
    }
    cJSON_AddNumberToObject(root, "last_session_uptime_sec", (double)st.last_session_uptime_sec);
    cJSON_AddNumberToObject(root, "last_uploaded_count", st.last_uploaded_count);
    cJSON_AddNumberToObject(root, "last_failed_count", st.last_failed_count);
    cJSON_AddNumberToObject(root, "total_uploaded_count", st.total_uploaded_count);
    cJSON_AddNumberToObject(root, "total_failed_count", st.total_failed_count);
    cJSON_AddStringToObject(root, "last_error", st.last_error);

    cJSON *cfg = cJSON_CreateObject();
    if (cfg != NULL) {
        cJSON_AddBoolToObject(cfg, "gps_send", g_app_config.gps_send);
        cJSON_AddBoolToObject(cfg, "wifi_send", g_app_config.wifi_send);
        cJSON_AddStringToObject(cfg, "server", g_app_config.ftp_address);
        cJSON_AddNumberToObject(cfg, "port", g_app_config.ftp_port);
        cJSON_AddItemToObject(root, "config", cfg);
    }

    cJSON *queue = cJSON_CreateObject();
    if (queue != NULL) {
        cJSON_AddNumberToObject(queue, "gps_rd_count", sd_info.mounted ? sd_info.gps_rd_count : 0);
        cJSON_AddNumberToObject(queue, "wifi_rd_count", sd_info.mounted ? sd_info.wifi_rd_count : 0);
        cJSON_AddItemToObject(root, "queue", queue);
    }

    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_ftp_sync(httpd_req_t *req)
{
    if (!app_wifi_is_connected()) {
        return app_api_send_error(req, "503 Service Unavailable", "WIFI_DISCONNECTED", "Wi-Fi is not connected");
    }
    if (!app_sdcard_is_mounted()) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }

    app_ftp_status_t st;
    app_ftp_get_status(&st);
    if (st.busy) {
        return app_api_send_error(req, "409 Conflict", "FTP_BUSY", "FTP upload session is already in progress");
    }

    esp_err_t err = app_ftp_trigger_sync();
    if (err == ESP_ERR_INVALID_STATE) {
        return app_api_send_error(req, "503 Service Unavailable", "FTP_UNAVAILABLE", "FTP task is not running");
    }
    if (err != ESP_OK) {
        return app_api_send_error(req, "500 Internal Server Error", "FTP_SYNC_FAILED", "Failed to trigger FTP sync");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "accepted");
    cJSON_AddStringToObject(root, "message", "FTP sync triggered");
    return app_api_send_json(req, "202 Accepted", root);
}

// ====================================================================================
// Роутер домена wifi / wigle / ftp
// ====================================================================================

esp_err_t app_api_route_network(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled)
{
    if (strcmp(path, "/api/v1/wifi") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_wifi_get(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/wigle") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_wigle_get(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/ftp") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_ftp_get(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/ftp/sync") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_ftp_sync(req);
        }
        return ESP_OK;
    }

    return ESP_OK;
}
