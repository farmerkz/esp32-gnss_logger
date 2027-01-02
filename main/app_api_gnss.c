/**
 * @file app_api_gnss.c
 * @brief Доменный роутер GNSS-навигации, онлайн-монитора UBX и GPX-писателя REST API v1.
 */

#include "app_api_handlers.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_gnss.h"
#include "app_gpx.h"
#include "app_sdcard.h"
#include "ubx_parser.h"

static const char *ubx_frame_status_str(uint8_t status)
{
    switch (status) {
        case APP_GNSS_FRAME_ACK: return "ack";
        case APP_GNSS_FRAME_NAK: return "nak";
        case APP_GNSS_FRAME_ERR: return "err";
        case APP_GNSS_FRAME_OK:
        default:                 return "ok";
    }
}

static void ubx_msg_name(uint8_t msg_class, uint8_t msg_id, uint8_t status, char *out, size_t out_size)
{
    if (status == APP_GNSS_FRAME_ERR) {
        snprintf(out, out_size, "ERR");
        return;
    }
    if (msg_class == UBX_CLASS_NAV && msg_id == UBX_NAV_PVT) {
        snprintf(out, out_size, "NAV-PVT");
        return;
    }
    if (msg_class == UBX_CLASS_NAV && msg_id == UBX_NAV_DOP) {
        snprintf(out, out_size, "NAV-DOP");
        return;
    }
    if (msg_class == UBX_CLASS_ACK && msg_id == UBX_ACK_ACK) {
        snprintf(out, out_size, "ACK-ACK");
        return;
    }
    if (msg_class == UBX_CLASS_ACK && msg_id == UBX_ACK_NAK) {
        snprintf(out, out_size, "ACK-NAK");
        return;
    }
    if (msg_class == UBX_CLASS_MON && msg_id == UBX_MON_VER) {
        snprintf(out, out_size, "MON-VER");
        return;
    }
    if (msg_class == UBX_CLASS_CFG && msg_id == UBX_CFG_PRT) {
        snprintf(out, out_size, "CFG-PRT");
        return;
    }
    if (msg_class == UBX_CLASS_CFG && msg_id == UBX_CFG_MSG) {
        snprintf(out, out_size, "CFG-MSG");
        return;
    }
    if (msg_class == UBX_CLASS_CFG && msg_id == UBX_CFG_NAV5) {
        snprintf(out, out_size, "CFG-NAV5");
        return;
    }
    if (msg_class == UBX_CLASS_CFG && msg_id == UBX_CFG_RATE) {
        snprintf(out, out_size, "CFG-RATE");
        return;
    }
    snprintf(out, out_size, "CLS%02X-ID%02X", msg_class, msg_id);
}

static void encode_preview_hex(const uint8_t *data, uint8_t len, char *out, size_t out_size)
{
    size_t pos = 0;
    out[0] = '\0';
    if (len > 16) {
        len = 16;
    }
    for (uint8_t i = 0; i < len; i++) {
        int n = snprintf(out + pos, out_size - pos, "%s%02X", (i > 0) ? " " : "", data[i]);
        if (n <= 0 || (size_t)n >= out_size - pos) {
            break;
        }
        pos += (size_t)n;
    }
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

static cJSON *build_rx_stats_json(const app_gnss_stats_t *st)
{
    cJSON *obj = cJSON_CreateObject();
    if (obj == NULL) {
        return NULL;
    }
    cJSON_AddNumberToObject(obj, "rx_bytes_total", (double)st->rx_bytes_total);
    cJSON_AddNumberToObject(obj, "tx_bytes_total", (double)st->tx_bytes_total);
    cJSON_AddNumberToObject(obj, "rx_frames_total", st->rx_frames_total);
    cJSON_AddNumberToObject(obj, "tx_frames_total", st->tx_frames_total);
    cJSON_AddNumberToObject(obj, "pvt_cnt", st->pvt_cnt);
    cJSON_AddNumberToObject(obj, "dop_cnt", st->dop_cnt);
    cJSON_AddNumberToObject(obj, "ack_cnt", st->ack_cnt);
    cJSON_AddNumberToObject(obj, "nak_cnt", st->nak_cnt);
    cJSON_AddNumberToObject(obj, "mon_ver_cnt", st->mon_ver_cnt);
    cJSON_AddNumberToObject(obj, "other_cnt", st->other_cnt);
    cJSON_AddNumberToObject(obj, "err_cnt", st->err_cnt);
    cJSON_AddBoolToObject(obj, "has_last_rx", st->has_last_rx);
    cJSON_AddBoolToObject(obj, "has_last_tx", st->has_last_tx);
    cJSON_AddBoolToObject(obj, "has_last_pvt", st->has_last_pvt);
    if (st->has_last_rx) {
        cJSON_AddNumberToObject(obj, "last_rx_age_ms", st->last_rx_age_ms);
    } else {
        cJSON_AddNullToObject(obj, "last_rx_age_ms");
    }
    if (st->has_last_tx) {
        cJSON_AddNumberToObject(obj, "last_tx_age_ms", st->last_tx_age_ms);
    } else {
        cJSON_AddNullToObject(obj, "last_tx_age_ms");
    }
    if (st->has_last_pvt) {
        cJSON_AddNumberToObject(obj, "last_pvt_age_ms", st->last_pvt_age_ms);
    } else {
        cJSON_AddNullToObject(obj, "last_pvt_age_ms");
    }
    return obj;
}

static esp_err_t handle_gnss_get(httpd_req_t *req)
{
    ubx_nav_pvt_t pvt = { 0 };
    ubx_nav_pvt_t valid_pvt = { 0 };
    ubx_nav_dop_t dop = { 0 };
    bool has_pvt = app_gnss_get_latest_pvt(&pvt);
    bool fix_valid = app_gnss_get_valid_pvt(&valid_pvt, 5000);
    bool has_dop = app_gnss_get_latest_dop(&dop);

    app_gnss_stats_t st;
    app_gnss_get_stats(&st);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddBoolToObject(root, "has_pvt", has_pvt);
    cJSON_AddBoolToObject(root, "fix_valid", fix_valid);
    cJSON_AddNumberToObject(root, "fix_type", has_pvt ? pvt.fixType : 0);
    cJSON_AddNumberToObject(root, "num_sv", has_pvt ? pvt.numSV : 0);
    cJSON_AddNumberToObject(root, "lat", has_pvt ? (pvt.lat * 1e-7) : 0.0);
    cJSON_AddNumberToObject(root, "lon", has_pvt ? (pvt.lon * 1e-7) : 0.0);
    cJSON_AddNumberToObject(root, "alt_msl_m", has_pvt ? (pvt.hMSL / 1000.0) : 0.0);
    cJSON_AddNumberToObject(root, "alt_ellipsoid_m", has_pvt ? (pvt.height / 1000.0) : 0.0);
    cJSON_AddNumberToObject(root, "h_acc_m", has_pvt ? (pvt.hAcc / 1000.0) : 0.0);
    cJSON_AddNumberToObject(root, "v_acc_m", has_pvt ? (pvt.vAcc / 1000.0) : 0.0);
    cJSON_AddNumberToObject(root, "speed_kmh", has_pvt ? (pvt.gSpeed * 0.0036) : 0.0);
    cJSON_AddNumberToObject(root, "heading_deg", has_pvt ? (pvt.headMot * 1e-5) : 0.0);
    cJSON_AddNumberToObject(root, "i_tow_ms", has_pvt ? (double)pvt.iTOW : 0.0);

    if (st.has_last_pvt) {
        cJSON_AddNumberToObject(root, "last_pvt_age_ms", st.last_pvt_age_ms);
    } else {
        cJSON_AddNullToObject(root, "last_pvt_age_ms");
    }

    if (has_pvt && (pvt.valid & 0x03) == 0x03 && pvt.year >= 2020) {
        char utc_buf[32];
        snprintf(utc_buf, sizeof(utc_buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                 pvt.year, pvt.month, pvt.day, pvt.hour, pvt.min, pvt.sec);
        cJSON_AddStringToObject(root, "utc_time", utc_buf);
    } else {
        cJSON_AddNullToObject(root, "utc_time");
    }

    if (has_dop) {
        cJSON *dop_obj = cJSON_CreateObject();
        if (dop_obj != NULL) {
            cJSON_AddNumberToObject(dop_obj, "g", dop.gDOP * 0.01);
            cJSON_AddNumberToObject(dop_obj, "p", dop.pDOP * 0.01);
            cJSON_AddNumberToObject(dop_obj, "t", dop.tDOP * 0.01);
            cJSON_AddNumberToObject(dop_obj, "v", dop.vDOP * 0.01);
            cJSON_AddNumberToObject(dop_obj, "h", dop.hDOP * 0.01);
            cJSON_AddNumberToObject(dop_obj, "n", dop.nDOP * 0.01);
            cJSON_AddNumberToObject(dop_obj, "e", dop.eDOP * 0.01);
            cJSON_AddItemToObject(root, "dop", dop_obj);
        }
    } else {
        cJSON_AddNullToObject(root, "dop");
    }

    cJSON *uart_obj = cJSON_CreateObject();
    if (uart_obj != NULL) {
        cJSON_AddNumberToObject(uart_obj, "baudrate", st.baudrate);
        cJSON_AddBoolToObject(uart_obj, "ubx_mode", st.ubx_mode);
        cJSON_AddBoolToObject(uart_obj, "initialized", st.initialized);
        cJSON_AddItemToObject(root, "uart", uart_obj);
    }

    cJSON *ver_obj = cJSON_CreateObject();
    if (ver_obj != NULL) {
        cJSON_AddBoolToObject(ver_obj, "available", st.has_mon_ver);
        cJSON_AddStringToObject(ver_obj, "sw_version", st.sw_version);
        cJSON_AddStringToObject(ver_obj, "hw_version", st.hw_version);
        cJSON_AddItemToObject(root, "mon_ver", ver_obj);
    }

    cJSON_AddItemToObject(root, "rx_stats", build_rx_stats_json(&st));
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_gnss_monitor_get(httpd_req_t *req)
{
    uint32_t since_seq = 0;
    uint32_t limit = 32;
    int dir_filter = -1;
    char param[32];

    if (app_api_get_query_param(req, "since_seq", param, sizeof(param))) {
        if (!parse_u32_param(param, &since_seq)) {
            return app_api_send_error(req, "400 Bad Request", "INVALID_PARAM", "Invalid 'since_seq' parameter");
        }
    }

    if (app_api_get_query_param(req, "limit", param, sizeof(param))) {
        if (!parse_u32_param(param, &limit) || limit < 1 || limit > APP_GNSS_MONITOR_RING_CAP) {
            return app_api_send_error(req, "400 Bad Request", "INVALID_PARAM",
                                      "Parameter 'limit' must be in range 1..64");
        }
    }

    if (app_api_get_query_param(req, "dir", param, sizeof(param))) {
        if (strcmp(param, "all") == 0) {
            dir_filter = -1;
        } else if (strcmp(param, "rx") == 0) {
            dir_filter = APP_GNSS_DIR_RX;
        } else if (strcmp(param, "tx") == 0) {
            dir_filter = APP_GNSS_DIR_TX;
        } else {
            return app_api_send_error(req, "400 Bad Request", "INVALID_PARAM",
                                      "Parameter 'dir' must be 'all', 'rx', or 'tx'");
        }
    }

    /* Выделяем массив событий в heap, чтобы не нагружать стек задачи httpd */
    app_gnss_frame_event_t *frames = (app_gnss_frame_event_t *)malloc(limit * sizeof(app_gnss_frame_event_t));
    if (frames == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    uint32_t latest_seq = 0;
    uint32_t dropped_before = 0;
    size_t count = app_gnss_get_monitor_frames(since_seq, dir_filter, frames, limit, &latest_seq, &dropped_before);

    app_gnss_stats_t st;
    app_gnss_get_stats(&st);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = (root != NULL) ? cJSON_CreateArray() : NULL;
    if (root == NULL || arr == NULL) {
        if (root != NULL) {
            cJSON_Delete(root);
        }
        free(frames);
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddNumberToObject(root, "baudrate", st.baudrate);
    cJSON_AddBoolToObject(root, "ubx_mode", st.ubx_mode);
    cJSON_AddNumberToObject(root, "latest_seq", latest_seq);
    cJSON_AddNumberToObject(root, "dropped_before_seq", dropped_before);

    cJSON *ver_obj = cJSON_CreateObject();
    if (ver_obj != NULL) {
        cJSON_AddBoolToObject(ver_obj, "available", st.has_mon_ver);
        cJSON_AddStringToObject(ver_obj, "sw_version", st.sw_version);
        cJSON_AddStringToObject(ver_obj, "hw_version", st.hw_version);
        cJSON_AddItemToObject(root, "mon_ver", ver_obj);
    }

    cJSON_AddItemToObject(root, "stats", build_rx_stats_json(&st));

    for (size_t i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        if (item == NULL) {
            continue;
        }
        char name_buf[24];
        char hex_buf[52];
        ubx_msg_name(frames[i].msg_class, frames[i].msg_id, frames[i].status, name_buf, sizeof(name_buf));
        encode_preview_hex(frames[i].preview, frames[i].preview_len, hex_buf, sizeof(hex_buf));

        cJSON_AddNumberToObject(item, "seq", frames[i].seq);
        cJSON_AddNumberToObject(item, "uptime_ms", frames[i].uptime_ms);
        cJSON_AddStringToObject(item, "dir", (frames[i].dir == APP_GNSS_DIR_TX) ? "tx" : "rx");
        cJSON_AddNumberToObject(item, "msg_class", frames[i].msg_class);
        cJSON_AddNumberToObject(item, "msg_id", frames[i].msg_id);
        cJSON_AddStringToObject(item, "name", name_buf);
        cJSON_AddStringToObject(item, "status", ubx_frame_status_str(frames[i].status));
        cJSON_AddNumberToObject(item, "payload_len", frames[i].payload_len);
        cJSON_AddStringToObject(item, "preview_hex", hex_buf);
        cJSON_AddItemToArray(arr, item);
    }

    free(frames);
    cJSON_AddItemToObject(root, "frames", arr);
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_gnss_monitor_delete(httpd_req_t *req)
{
    app_gnss_clear_monitor();
    return app_api_send_no_content(req);
}

static esp_err_t handle_gnss_poll(httpd_req_t *req)
{
    cJSON *json = NULL;
    if (app_api_read_json_body(req, 256, &json) != ESP_OK) {
        return ESP_OK;
    }

    cJSON *msg_item = cJSON_GetObjectItem(json, "message");
    if (!cJSON_IsString(msg_item) || msg_item->valuestring == NULL) {
        cJSON_Delete(json);
        return app_api_send_error(req, "400 Bad Request", "INVALID_ARG",
                                  "Field 'message' must be 'mon-ver', 'nav-pvt', or 'nav-dop'");
    }

    uint8_t msg_class = 0;
    uint8_t msg_id = 0;
    if (strcmp(msg_item->valuestring, "mon-ver") == 0) {
        msg_class = UBX_CLASS_MON;
        msg_id = UBX_MON_VER;
    } else if (strcmp(msg_item->valuestring, "nav-pvt") == 0) {
        msg_class = UBX_CLASS_NAV;
        msg_id = UBX_NAV_PVT;
    } else if (strcmp(msg_item->valuestring, "nav-dop") == 0) {
        msg_class = UBX_CLASS_NAV;
        msg_id = UBX_NAV_DOP;
    } else {
        cJSON_Delete(json);
        return app_api_send_error(req, "400 Bad Request", "INVALID_ARG",
                                  "Unsupported message (expected: mon-ver, nav-pvt, nav-dop)");
    }

    cJSON_Delete(json);

    esp_err_t err = app_gnss_poll_ubx(msg_class, msg_id);
    if (err == ESP_ERR_INVALID_STATE) {
        return app_api_send_error(req, "503 Service Unavailable", "GNSS_UNAVAILABLE", "GNSS UART is not ready");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return app_api_send_error(req, "400 Bad Request", "INVALID_ARG", "UBX poll message is not allowed");
    }
    if (err != ESP_OK) {
        return app_api_send_error(req, "500 Internal Server Error", "GNSS_POLL_FAILED", "Failed to send UBX poll");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "accepted");
    return app_api_send_json(req, "202 Accepted", root);
}

static esp_err_t handle_gpx_get(httpd_req_t *req)
{
    app_gpx_stats_t st;
    app_gpx_get_stats(&st);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }

    cJSON_AddBoolToObject(root, "active_file_open", st.active_file_open);
    cJSON_AddStringToObject(root, "active_file", st.active_file);
    cJSON_AddNumberToObject(root, "current_file_points", st.current_file_points);
    cJSON_AddNumberToObject(root, "current_file_size_bytes", (double)st.current_file_size_bytes);
    cJSON_AddNumberToObject(root, "total_points", st.total_points);
    cJSON_AddNumberToObject(root, "skipped_no_fix", st.skipped_no_fix);
    cJSON_AddNumberToObject(root, "skipped_dup_itow", st.skipped_dup_itow);
    cJSON_AddNumberToObject(root, "io_errors", st.io_errors);
    cJSON_AddNumberToObject(root, "rotations", st.rotations);
    cJSON_AddBoolToObject(root, "has_logged_itow", st.has_logged_itow);
    cJSON_AddNumberToObject(root, "last_logged_itow", (double)st.last_logged_itow);
    return app_api_send_json(req, "200 OK", root);
}

static esp_err_t handle_gpx_rotate(httpd_req_t *req)
{
    if (!app_sdcard_is_mounted()) {
        return app_api_send_error(req, "503 Service Unavailable", "SD_UNAVAILABLE", "SD card is not mounted");
    }

    esp_err_t err = app_gpx_request_rotate();
    if (err == ESP_ERR_INVALID_STATE) {
        return app_api_send_error(req, "409 Conflict", "GPX_NOT_ACTIVE",
                                  "No active GPX file is open or writer is shutting down");
    }
    if (err != ESP_OK) {
        return app_api_send_error(req, "500 Internal Server Error", "GPX_ROTATE_FAILED",
                                  "Failed to request GPX rotation");
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return app_api_send_error(req, "500 Internal Server Error", "NO_MEM", "Out of memory");
    }
    cJSON_AddStringToObject(root, "status", "accepted");
    cJSON_AddStringToObject(root, "message", "GPX rotation requested");
    return app_api_send_json(req, "202 Accepted", root);
}

// ====================================================================================
// Роутер домена gnss / gpx
// ====================================================================================

esp_err_t app_api_route_gnss(httpd_req_t *req, const char *path, uint32_t *allowed_mask, bool *handled)
{
    if (strcmp(path, "/api/v1/gnss") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_gnss_get(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/gnss/monitor") == 0) {
        *allowed_mask |= APP_API_METHOD_GET | APP_API_METHOD_DELETE;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_gnss_monitor_get(req);
        }
        if (req->method == HTTP_DELETE) {
            *handled = true;
            return handle_gnss_monitor_delete(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/gnss/poll") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_gnss_poll(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/gpx") == 0) {
        *allowed_mask |= APP_API_METHOD_GET;
        if (req->method == HTTP_GET) {
            *handled = true;
            return handle_gpx_get(req);
        }
        return ESP_OK;
    }

    if (strcmp(path, "/api/v1/gpx/rotate") == 0) {
        *allowed_mask |= APP_API_METHOD_POST;
        if (req->method == HTTP_POST) {
            *handled = true;
            return handle_gpx_rotate(req);
        }
        return ESP_OK;
    }

    return ESP_OK;
}
