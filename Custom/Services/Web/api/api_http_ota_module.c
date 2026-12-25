/**
 * @file api_http_ota_module.c
 * @brief HTTP/HTTPS OTA (CT-OTA/1) Web API Module
 *
 * Endpoints:
 *   GET  /api/v1/system/http-ota/config
 *   POST /api/v1/system/http-ota/config
 *   PUT  /api/v1/system/http-ota/config
 *   GET  /api/v1/system/http-ota/status
 *   POST /api/v1/system/http-ota/check
 *   GET  /api/v1/system/http-ota/ca-cert
 *   POST /api/v1/system/http-ota/ca-cert
 *   DELETE /api/v1/system/http-ota/ca-cert
 *   POST /api/v1/system/http-ota/clear-blacklist
 */

#include "api_http_ota_module.h"
#include "http_ota_service.h"
#include "web_api.h"
#include "web_server.h"
#include "json_config_mgr.h"
#include "buffer_mgr.h"
#include "cJSON.h"

#include <string.h>
#include <strings.h>
#include <stdio.h>

static const char *hota_state_str(http_ota_run_state_t st)
{
    switch (st) {
        case HTTP_OTA_STATE_CHECKING:    return "checking";
        case HTTP_OTA_STATE_DOWNLOADING: return "downloading";
        case HTTP_OTA_STATE_VERIFYING:   return "verifying";
        case HTTP_OTA_STATE_REBOOTING:   return "rebooting";
        case HTTP_OTA_STATE_IDLE:
        default:                         return "idle";
    }
}

/* ==================== GET /api/v1/system/http-ota/config ==================== */

static aicam_result_t http_ota_config_get_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "GET")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }

    http_ota_config_t cfg;
    if (json_config_get_http_ota_config(&cfg) != AICAM_OK) {
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "Failed to get HTTP OTA config");
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");

    cJSON_AddBoolToObject(resp, "enable", cfg.enable ? 1 : 0);
    cJSON_AddStringToObject(resp, "url", cfg.url);
    cJSON_AddStringToObject(resp, "auth_type", cfg.auth_type);
    cJSON_AddStringToObject(resp, "secret", cfg.secret);
    cJSON_AddStringToObject(resp, "channel", cfg.channel);
    cJSON_AddNumberToObject(resp, "time_node_count", cfg.time_node_count);

    cJSON *nodes = cJSON_CreateArray();
    cJSON *wdays = cJSON_CreateArray();
    if (!nodes || !wdays) {
        cJSON_Delete(nodes);
        cJSON_Delete(wdays);
        cJSON_Delete(resp);
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    }
    uint8_t cnt = cfg.time_node_count;
    if (cnt > HTTP_OTA_MAX_TIME_NODES) cnt = HTTP_OTA_MAX_TIME_NODES;
    for (uint8_t i = 0; i < cnt; i++) {
        cJSON_AddItemToArray(nodes, cJSON_CreateNumber(cfg.time_nodes[i]));
        cJSON_AddItemToArray(wdays, cJSON_CreateNumber(cfg.weekdays[i]));
    }
    cJSON_AddItemToObject(resp, "time_nodes", nodes);
    cJSON_AddItemToObject(resp, "weekdays", wdays);

    cJSON_AddNumberToObject(resp, "jitter_sec", cfg.jitter_sec);
    cJSON_AddNumberToObject(resp, "piggyback_window_sec", cfg.piggyback_window_sec);
    cJSON_AddNumberToObject(resp, "min_battery_pct", cfg.min_battery_pct);
    cJSON_AddBoolToObject(resp, "power_only", cfg.power_only ? 1 : 0);

    char *ca = NULL;
    size_t ca_len = 0;
    aicam_bool_t has_ca = (json_config_get_http_ota_ca_cert(&ca, &ca_len) == AICAM_OK && ca_len > 0);
    if (ca) buffer_free(ca);
    cJSON_AddBoolToObject(resp, "has_custom_ca", has_ca ? 1 : 0);

    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) {
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "Failed to serialize response");
    }
    return api_response_success(ctx, json_str, "OK");
}

/* ==================== POST / PUT /api/v1/system/http-ota/config ==================== */

static aicam_result_t http_ota_config_set_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "POST") && !web_api_verify_method(ctx, "PUT")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }
    if (!web_api_verify_content_type(ctx, "application/json")) {
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "Invalid Content-Type");
    }

    cJSON *req = web_api_parse_body(ctx);
    if (!req) {
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "Invalid JSON");
    }

    http_ota_config_t cfg;
    if (json_config_get_http_ota_config(&cfg) != AICAM_OK) {
        json_config_http_ota_defaults(&cfg);
    }

    cJSON *it;
    it = cJSON_GetObjectItem(req, "enable");
    if (cJSON_IsBool(it)) cfg.enable = cJSON_IsTrue(it) ? AICAM_TRUE : AICAM_FALSE;

    it = cJSON_GetObjectItem(req, "url");
    if (cJSON_IsString(it)) {
        snprintf(cfg.url, sizeof(cfg.url), "%s", it->valuestring);
    }

    it = cJSON_GetObjectItem(req, "auth_type");
    if (cJSON_IsString(it)) {
        snprintf(cfg.auth_type, sizeof(cfg.auth_type), "%s", it->valuestring);
    }

    it = cJSON_GetObjectItem(req, "secret");
    if (cJSON_IsString(it)) {
        snprintf(cfg.secret, sizeof(cfg.secret), "%s", it->valuestring);
    }

    it = cJSON_GetObjectItem(req, "channel");
    if (cJSON_IsString(it)) {
        snprintf(cfg.channel, sizeof(cfg.channel), "%s", it->valuestring);
    }

    cJSON *nodes = cJSON_GetObjectItem(req, "time_nodes");
    cJSON *wdays = cJSON_GetObjectItem(req, "weekdays");
    if (cJSON_IsArray(nodes)) {
        int arr_n = cJSON_GetArraySize(nodes);
        if (arr_n > (int)HTTP_OTA_MAX_TIME_NODES) arr_n = (int)HTTP_OTA_MAX_TIME_NODES;
        cfg.time_node_count = (uint8_t)arr_n;
        for (int i = 0; i < arr_n; i++) {
            cJSON *el = cJSON_GetArrayItem(nodes, i);
            cfg.time_nodes[i] = (cJSON_IsNumber(el) && el->valuedouble >= 0)
                                    ? (uint32_t)el->valuedouble : 0u;
            if (cJSON_IsArray(wdays) && i < cJSON_GetArraySize(wdays)) {
                cJSON *w = cJSON_GetArrayItem(wdays, i);
                int wv = cJSON_IsNumber(w) ? w->valueint : 0;
                cfg.weekdays[i] = (wv >= 0 && wv <= 7) ? (uint8_t)wv : 0u;
            } else {
                cfg.weekdays[i] = 0u;
            }
        }
        for (int i = arr_n; i < (int)HTTP_OTA_MAX_TIME_NODES; i++) {
            cfg.time_nodes[i] = 0u;
            cfg.weekdays[i] = 0u;
        }
    } else {
        it = cJSON_GetObjectItem(req, "time_node_count");
        if (cJSON_IsNumber(it) && it->valueint >= 0) {
            int c = it->valueint;
            if (c > (int)HTTP_OTA_MAX_TIME_NODES) c = (int)HTTP_OTA_MAX_TIME_NODES;
            cfg.time_node_count = (uint8_t)c;
        }
    }

    it = cJSON_GetObjectItem(req, "jitter_sec");
    if (cJSON_IsNumber(it) && it->valuedouble >= 0) {
        double v = it->valuedouble;
        cfg.jitter_sec = (v > (double)HTTP_OTA_JITTER_MAX_SEC) ? HTTP_OTA_JITTER_MAX_SEC : (uint32_t)v;
    }

    it = cJSON_GetObjectItem(req, "piggyback_window_sec");
    if (cJSON_IsNumber(it) && it->valuedouble >= 0) {
        double v = it->valuedouble;
        cfg.piggyback_window_sec = (v > (double)HTTP_OTA_PIGGYBACK_MAX_SEC)
                                       ? HTTP_OTA_PIGGYBACK_MAX_SEC : (uint32_t)v;
    }

    it = cJSON_GetObjectItem(req, "min_battery_pct");
    if (cJSON_IsNumber(it)) {
        int b = it->valueint;
        if (b < 0) b = 0;
        if (b > 100) b = 100;
        cfg.min_battery_pct = (uint8_t)b;
    }

    it = cJSON_GetObjectItem(req, "power_only");
    if (cJSON_IsBool(it)) cfg.power_only = cJSON_IsTrue(it) ? AICAM_TRUE : AICAM_FALSE;

    cJSON_Delete(req);

    if (cfg.url[0] != '\0' &&
        strncasecmp(cfg.url, "http://", 7) != 0 && strncasecmp(cfg.url, "https://", 8) != 0) {
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST,
                                  "URL must start with http:// or https://");
    }

    if (json_config_set_http_ota_config(&cfg) != AICAM_OK) {
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "Failed to save HTTP OTA config");
    }
    http_ota_service_on_config_changed();

    cJSON *resp = cJSON_CreateObject();
    if (!resp) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    cJSON_AddBoolToObject(resp, "success", 1);
    cJSON_AddStringToObject(resp, "message", "HTTP OTA configuration updated");
    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    return api_response_success(ctx, json_str, "HTTP OTA configuration updated");
}

/* ==================== GET /api/v1/system/http-ota/status ==================== */

static aicam_result_t http_ota_status_get_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "GET")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }

    http_ota_status_t st;
    if (http_ota_service_get_status(&st) != AICAM_OK) {
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "Failed to get HTTP OTA status");
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");

    cJSON_AddStringToObject(resp, "state", hota_state_str(st.state));
    cJSON_AddNumberToObject(resp, "percent", st.percent);
    cJSON_AddStringToObject(resp, "active_type", st.active_type);
    cJSON_AddStringToObject(resp, "active_version", st.active_version);
    cJSON_AddStringToObject(resp, "active_release_id", st.active_release_id);

    cJSON_AddNumberToObject(resp, "last_check_at", (double)st.last_check_at);
    cJSON_AddStringToObject(resp, "last_action", st.last_action);
    cJSON_AddNumberToObject(resp, "last_http_status", st.last_http_status);
    cJSON_AddStringToObject(resp, "last_message", st.last_message);

    cJSON_AddNumberToObject(resp, "next_check_at", (double)st.next_check_at);
    cJSON_AddNumberToObject(resp, "defer_due_at", (double)st.defer_due_at);
    cJSON_AddBoolToObject(resp, "boot_report_pending", st.boot_report_pending ? 1 : 0);
    cJSON_AddBoolToObject(resp, "has_custom_ca", st.has_custom_ca ? 1 : 0);

    if (st.last_ota_valid) {
        cJSON *lo = cJSON_CreateObject();
        if (!lo) {
            cJSON_Delete(resp);
            return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
        }
        cJSON_AddStringToObject(lo, "release_id", st.last_ota_release_id);
        cJSON_AddStringToObject(lo, "type", st.last_ota_type);
        cJSON_AddStringToObject(lo, "from_version", st.last_ota_from_ver);
        cJSON_AddStringToObject(lo, "to_version", st.last_ota_to_ver);
        cJSON_AddStringToObject(lo, "phase", st.last_ota_phase);
        cJSON_AddNumberToObject(lo, "code", st.last_ota_code);
        cJSON_AddNumberToObject(lo, "ts", (double)st.last_ota_ts);
        cJSON_AddItemToObject(resp, "last_ota", lo);
    } else {
        cJSON_AddNullToObject(resp, "last_ota");
    }

    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    return api_response_success(ctx, json_str, "OK");
}

/* ==================== POST /api/v1/system/http-ota/check ==================== */

static aicam_result_t http_ota_check_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "POST")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }

    aicam_result_t ret = http_ota_service_trigger_check_async("manual");
    if (ret == AICAM_ERROR_INVALID_PARAM) {
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "OTA server URL is not configured");
    }
    if (ret == AICAM_ERROR_BUSY) {
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "HTTP OTA check already in progress");
    }
    if (ret != AICAM_OK) {
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "Failed to start HTTP OTA check");
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    cJSON_AddBoolToObject(resp, "success", 1);
    cJSON_AddStringToObject(resp, "message", "Check started");
    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    return api_response_success(ctx, json_str, "Check started");
}

/* ==================== CA Certificate Endpoints ==================== */

static aicam_result_t http_ota_ca_cert_get_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "GET")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }

    char *ca_cert = NULL;
    size_t ca_cert_len = 0;
    if (json_config_get_http_ota_ca_cert(&ca_cert, &ca_cert_len) != AICAM_OK || !ca_cert) {
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "No CA certificate configured");
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        buffer_free(ca_cert);
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    }
    cJSON_AddStringToObject(resp, "ca_cert_data", ca_cert);
    cJSON_AddNumberToObject(resp, "ca_cert_length", (double)ca_cert_len);
    buffer_free(ca_cert);

    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    return api_response_success(ctx, json_str, "OK");
}

static aicam_result_t http_ota_ca_cert_set_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "POST")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }
    if (!web_api_verify_content_type(ctx, "application/json")) {
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "Invalid Content-Type");
    }

    cJSON *req = web_api_parse_body(ctx);
    if (!req) return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "Invalid JSON");

    cJSON *item = cJSON_GetObjectItem(req, "ca_cert_data");
    if (!item || !cJSON_IsString(item) || strlen(item->valuestring) == 0) {
        cJSON_Delete(req);
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "Missing or empty ca_cert_data");
    }

    const char *cert_data = item->valuestring;
    size_t cert_len = strlen(cert_data);
    if (strncmp(cert_data, "-----BEGIN", 10) != 0) {
        cJSON_Delete(req);
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "Invalid PEM format");
    }
    if (cert_len > 8192u) {
        cJSON_Delete(req);
        return api_response_error(ctx, API_ERROR_INVALID_REQUEST, "CA certificate too large (max 8KB)");
    }

    aicam_result_t ret = json_config_set_http_ota_ca_cert(cert_data, cert_len);
    cJSON_Delete(req);
    if (ret != AICAM_OK) {
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "Failed to save CA certificate");
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    cJSON_AddBoolToObject(resp, "success", 1);
    cJSON_AddStringToObject(resp, "message", "CA certificate saved");
    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    return api_response_success(ctx, json_str, "CA certificate saved");
}

static aicam_result_t http_ota_ca_cert_delete_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "DELETE")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }
    if (json_config_delete_http_ota_ca_cert() != AICAM_OK) {
        return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "Failed to delete CA certificate");
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    cJSON_AddBoolToObject(resp, "success", 1);
    cJSON_AddStringToObject(resp, "message", "CA certificate deleted");
    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    return api_response_success(ctx, json_str, "CA certificate deleted");
}

/* ==================== POST /api/v1/system/http-ota/clear-blacklist ==================== */

static aicam_result_t http_ota_clear_bl_handler(http_handler_context_t *ctx)
{
    if (!web_api_verify_method(ctx, "POST")) {
        return api_response_error(ctx, API_ERROR_METHOD_NOT_ALLOWED, "Method Not Allowed");
    }
    http_ota_service_clear_blacklist();

    cJSON *resp = cJSON_CreateObject();
    if (!resp) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    cJSON_AddBoolToObject(resp, "success", 1);
    cJSON_AddStringToObject(resp, "message", "Blacklist cleared");
    char *json_str = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (!json_str) return api_response_error(ctx, API_ERROR_INTERNAL_ERROR, "OOM");
    return api_response_success(ctx, json_str, "Blacklist cleared");
}

/* ==================== Module Registration ==================== */

aicam_result_t web_api_register_http_ota_module(void)
{
    api_route_t routes[] = {
        {
            .path = API_PATH_PREFIX "/system/http-ota/config",
            .method = "GET",
            .handler = http_ota_config_get_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/config",
            .method = "POST",
            .handler = http_ota_config_set_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/config",
            .method = "PUT",
            .handler = http_ota_config_set_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/status",
            .method = "GET",
            .handler = http_ota_status_get_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/check",
            .method = "POST",
            .handler = http_ota_check_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/ca-cert",
            .method = "GET",
            .handler = http_ota_ca_cert_get_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/ca-cert",
            .method = "POST",
            .handler = http_ota_ca_cert_set_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/ca-cert",
            .method = "DELETE",
            .handler = http_ota_ca_cert_delete_handler,
            .require_auth = AICAM_TRUE
        },
        {
            .path = API_PATH_PREFIX "/system/http-ota/clear-blacklist",
            .method = "POST",
            .handler = http_ota_clear_bl_handler,
            .require_auth = AICAM_TRUE
        },
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        aicam_result_t ret = http_server_register_route(&routes[i]);
        if (ret != AICAM_OK) return ret;
    }
    return AICAM_OK;
}
