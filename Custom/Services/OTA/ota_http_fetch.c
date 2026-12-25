/**
 * @file ota_http_fetch.c
 * @brief Shared HTTP/HTTPS streaming OTA download, verification, and flash engine.
 */

#include "ota_http_fetch.h"
#include "ota_header.h"
#include "http_client.h"
#include "webhook_service.h"
#include "buffer_mgr.h"
#include "debug.h"
#include "drtc.h"
#include "cmsis_os2.h"
#include "storage.h"
#include "json_config_mgr.h"
#include "system_service.h"
#include "device_service.h"
#include "ai_service.h"
#include "wifi.h"
#include "web_recovery.h"
#include "mem_map.h"
#include "common_utils.h"
#include "mbedtls/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define OTA_HTTP_URL_BUF_MAX        2048u
#define OTA_HTTP_MAX_REDIRECTS      5u
#define OTA_HTTP_READ_CHUNK         4096u
#define OTA_HTTP_WRITE_BUF_SIZE     4096u
#define OTA_HTTP_DEFAULT_TIMEOUT_MS 180000
#define OTA_HTTP_IO_TIMEOUT_MS      30000
#define OTA_HTTP_DEFAULT_MAX_PKG    (16u * 1024u * 1024u)

/* Single shared 4KB Flash write page buffer (callers hold ota_try_claim_external_busy). */
static uint8_t s_ota_http_page_buf[OTA_HTTP_WRITE_BUF_SIZE] ALIGN_32 IN_PSRAM;

/* ==================== URL & Origin Helpers ==================== */

static aicam_bool_t ota_http_extract_origin(const char *url, char *out, size_t out_sz)
{
    if (!url || !out || out_sz < 16) return AICAM_FALSE;
    const char *p = strstr(url, "://");
    if (!p) return AICAM_FALSE;
    aicam_bool_t is_https = (strncasecmp(url, "https://", 8) == 0) ? AICAM_TRUE : AICAM_FALSE;
    const char *host_start = p + 3;
    const char *auth_end = host_start;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        auth_end++;
    }
    if (auth_end == host_start) return AICAM_FALSE;

    /* Strip redundant default port (:80 for http, :443 for https) for canonical origin match. */
    size_t auth_len = (size_t)(auth_end - host_start);
    const char *def_port = is_https ? ":443" : ":80";
    size_t def_len = strlen(def_port);
    if (auth_len > def_len &&
        strncmp(auth_end - def_len, def_port, def_len) == 0) {
        auth_len -= def_len;
    }

    int n = snprintf(out, out_sz, "%s://%.*s",
                     is_https ? "https" : "http",
                     (int)auth_len, host_start);
    if (n <= 0 || (size_t)n >= out_sz) return AICAM_FALSE;
    return AICAM_TRUE;
}

aicam_bool_t ota_http_same_origin(const char *a, const char *b)
{
    char oa[256], ob[256];
    if (!ota_http_extract_origin(a, oa, sizeof(oa))) return AICAM_FALSE;
    if (!ota_http_extract_origin(b, ob, sizeof(ob))) return AICAM_FALSE;
    return (strcasecmp(oa, ob) == 0) ? AICAM_TRUE : AICAM_FALSE;
}

aicam_bool_t ota_http_resolve_url(const char *base_url,
                                  const char *loc,
                                  char *out_url,
                                  size_t out_cap,
                                  aicam_bool_t forbid_downgrade,
                                  const char **fail_msg)
{
    if (!loc || !loc[0] || !out_url || out_cap < 16) {
        if (fail_msg) *fail_msg = "redirect missing location";
        return AICAM_FALSE;
    }
    aicam_bool_t base_https = (base_url && strncasecmp(base_url, "https://", 8) == 0)
                                  ? AICAM_TRUE : AICAM_FALSE;

    if (strncasecmp(loc, "https://", 8) == 0 || strncasecmp(loc, "http://", 7) == 0) {
        if (forbid_downgrade && base_https && strncasecmp(loc, "http://", 7) == 0) {
            if (fail_msg) *fail_msg = "refused https to http downgrade";
            return AICAM_FALSE;
        }
        size_t len = strlen(loc);
        if (len >= out_cap) {
            if (fail_msg) *fail_msg = "redirect url too long";
            return AICAM_FALSE;
        }
        memcpy(out_url, loc, len + 1);
        return AICAM_TRUE;
    }

    if (!base_url || !base_url[0]) {
        if (fail_msg) *fail_msg = "missing base url";
        return AICAM_FALSE;
    }

    if (strncmp(loc, "//", 2) == 0) {
        int n = snprintf(out_url, out_cap, "%s%s", base_https ? "https:" : "http:", loc);
        if (n <= 0 || (size_t)n >= out_cap) {
            if (fail_msg) *fail_msg = "redirect url too long";
            return AICAM_FALSE;
        }
        return AICAM_TRUE;
    }

    if (loc[0] == '/') {
        char origin[256];
        if (!ota_http_extract_origin(base_url, origin, sizeof(origin))) {
            if (fail_msg) *fail_msg = "invalid base url";
            return AICAM_FALSE;
        }
        int n = snprintf(out_url, out_cap, "%s%s", origin, loc);
        if (n <= 0 || (size_t)n >= out_cap) {
            if (fail_msg) *fail_msg = "redirect url too long";
            return AICAM_FALSE;
        }
        return AICAM_TRUE;
    }

    /* Directory-relative reference: strip query/fragment before finding last '/'. */
    const char *scheme_end = strstr(base_url, "://");
    if (!scheme_end) {
        if (fail_msg) *fail_msg = "invalid base url";
        return AICAM_FALSE;
    }
    const char *path_end = scheme_end + 3;
    while (*path_end && *path_end != '?' && *path_end != '#') path_end++;
    const char *first_slash = scheme_end + 3;
    while (first_slash < path_end && *first_slash != '/') first_slash++;

    size_t prefix_len = 0;
    if (first_slash >= path_end) {
        int n = snprintf(out_url, out_cap, "%.*s/%s",
                         (int)(path_end - base_url), base_url, loc);
        if (n <= 0 || (size_t)n >= out_cap) {
            if (fail_msg) *fail_msg = "redirect url too long";
            return AICAM_FALSE;
        }
        return AICAM_TRUE;
    }
    const char *last_slash = first_slash;
    for (const char *q = first_slash; q < path_end; q++) {
        if (*q == '/') last_slash = q;
    }
    prefix_len = (size_t)(last_slash - base_url + 1);
    size_t loc_len = strlen(loc);
    if (prefix_len + loc_len >= out_cap) {
        if (fail_msg) *fail_msg = "redirect url too long";
        return AICAM_FALSE;
    }
    memcpy(out_url, base_url, prefix_len);
    memcpy(out_url + prefix_len, loc, loc_len + 1);
    return AICAM_TRUE;
}

/* ==================== Camera / AI Quiesce & Restore ==================== */

void ota_http_quiesce_for_flash(ota_http_quiesce_ctx_t *ctx)
{
    if (!ctx) return;
    if (!ctx->stopped_ai && ai_pipeline_is_running()) {
        (void)ai_pipeline_stop();
        ctx->stopped_ai = AICAM_TRUE;
        LOG_SVC_INFO("[OTA_FETCH] AI pipeline stopped for flash");
    }
    if (system_service_capture_in_progress()) {
        uint32_t t0 = osKernelGetTickCount();
        while (system_service_capture_in_progress() &&
               (osKernelGetTickCount() - t0) < 30000u) {
            osDelay(250);
        }
    }
    if (!ctx->stopped_camera) {
        camera_config_t cam_cfg;
        if (device_service_camera_get_config(&cam_cfg) == AICAM_OK && cam_cfg.enabled) {
            if (device_service_camera_stop() == AICAM_OK) {
                ctx->stopped_camera = AICAM_TRUE;
                LOG_SVC_INFO("[OTA_FETCH] camera stopped for flash");
            }
        }
    }
}

void ota_http_restore_after_flash(ota_http_quiesce_ctx_t *ctx, aicam_bool_t is_lp_fast_wake)
{
    if (!ctx) return;
    if (is_lp_fast_wake) {
        ctx->stopped_camera = AICAM_FALSE;
        ctx->stopped_ai = AICAM_FALSE;
        ctx->ai_flash_touched = AICAM_FALSE;
        return;
    }
    if (ctx->stopped_camera) {
        (void)device_service_camera_start();
        ctx->stopped_camera = AICAM_FALSE;
        LOG_SVC_INFO("[OTA_FETCH] camera restored");
    }
    if (ctx->stopped_ai) {
        if (!ctx->ai_flash_touched) {
            (void)ai_pipeline_start();
            LOG_SVC_INFO("[OTA_FETCH] AI pipeline restored");
        } else {
            LOG_SVC_WARN("[OTA_FETCH] AI flash updated; skipping AI pipeline restart");
        }
        ctx->stopped_ai = AICAM_FALSE;
    }
    ctx->ai_flash_touched = AICAM_FALSE;
}

void ota_http_quiesce_discard(ota_http_quiesce_ctx_t *ctx)
{
    if (!ctx) return;
    ctx->stopped_camera = AICAM_FALSE;
    ctx->stopped_ai = AICAM_FALSE;
    ctx->ai_flash_touched = AICAM_FALSE;
}

/* ==================== Internal Checksum / Flash / TLS Helpers ==================== */

static uint32_t ota_http_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc;
}

static void ota_http_sha256_to_hex(const uint8_t digest[32], char hex[65])
{
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
        hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    hex[64] = '\0';
}

static int ota_http_flash_write_buffered(upgrade_handle_t *handle,
                                         const uint8_t *data,
                                         size_t len,
                                         uint8_t *page_buf,
                                         size_t *page_pos)
{
    size_t off = 0;
    while (off < len) {
        size_t take = OTA_HTTP_WRITE_BUF_SIZE - *page_pos;
        if (take > (len - off)) take = len - off;
        memcpy(page_buf + *page_pos, data + off, take);
        *page_pos += take;
        off += take;
        if (*page_pos == OTA_HTTP_WRITE_BUF_SIZE) {
            if (ota_upgrade_write_chunk(handle, page_buf, OTA_HTTP_WRITE_BUF_SIZE) != 0) {
                return -1;
            }
            *page_pos = 0;
        }
    }
    return 0;
}

static int ota_http_flash_flush_buffered(upgrade_handle_t *handle,
                                         uint8_t *page_buf,
                                         size_t *page_pos)
{
    if (*page_pos == 0) return 0;
    int r = ota_upgrade_write_chunk(handle, page_buf, *page_pos);
    *page_pos = 0;
    return r;
}

static aicam_result_t ota_http_verify_flash_crc(uint32_t base_offset,
                                                aicam_bool_t header_in_flash,
                                                uint32_t payload_size,
                                                uint32_t expect_crc)
{
    uint8_t *buf = (uint8_t *)buffer_calloc(1, 1024);
    if (!buf) return AICAM_ERROR_NO_MEMORY;

    uint32_t addr = base_offset + (header_in_flash ? (uint32_t)sizeof(ota_header_t) : 0u);
    uint32_t rem = payload_size;
    uint32_t crc = 0xFFFFFFFFu;
    while (rem > 0) {
        uint32_t n = (rem > 1024u) ? 1024u : rem;
        if (storage_flash_read(addr, buf, n) != 0) {
            buffer_free(buf);
            return AICAM_ERROR_IO;
        }
        crc = ota_http_crc32_update(crc, buf, n);
        addr += n;
        rem -= n;
    }
    buffer_free(buf);
    crc ^= 0xFFFFFFFFu;
    if (crc != expect_crc) {
        LOG_SVC_ERROR("[OTA_FETCH] flash readback CRC mismatch: calc=0x%08lX expect=0x%08lX",
                      (unsigned long)crc, (unsigned long)expect_crc);
        return AICAM_ERROR_CHECKSUM;
    }
    return AICAM_OK;
}

static const network_tls_config_t *ota_http_prepare_tls(const char *url,
                                                        const char *custom_ca_data,
                                                        size_t custom_ca_len,
                                                        network_tls_config_t *tls_cfg)
{
    if (!url || strncasecmp(url, "https://", 8) != 0) {
        return NULL;
    }
    memset(tls_cfg, 0, sizeof(*tls_cfg));
    if (custom_ca_data && custom_ca_len > 0) {
        tls_cfg->ca_data = (char *)custom_ca_data;
        tls_cfg->ca_len = custom_ca_len + 1u;
    } else {
        tls_cfg->ca_data = (char *)webhook_service_get_builtin_ca_bundle();
        tls_cfg->ca_len = 0;
    }
    tls_cfg->is_verify_hostname = 0;
    return tls_cfg;
}

static http_client_handle_t ota_http_open_get(const ota_http_fetch_params_t *params,
                                              network_tls_config_t *tls_cfg,
                                              const char **fail_msg,
                                              int *fail_http_code,
                                              aicam_result_t *fail_status)
{
    if (fail_http_code) *fail_http_code = 502;
    if (fail_status) *fail_status = AICAM_ERROR_NETWORK;

    if (!params || !params->url || !params->url[0] ||
        strlen(params->url) >= OTA_HTTP_URL_BUF_MAX) {
        if (fail_msg) *fail_msg = "invalid ota url";
        if (fail_http_code) *fail_http_code = 400;
        if (fail_status) *fail_status = AICAM_ERROR_INVALID_PARAM;
        return NULL;
    }

    char *cur_url = (char *)buffer_calloc(1, OTA_HTTP_URL_BUF_MAX);
    char *next_url = (char *)buffer_calloc(1, OTA_HTTP_URL_BUF_MAX);
    if (!cur_url || !next_url) {
        buffer_free(cur_url);
        buffer_free(next_url);
        if (fail_msg) *fail_msg = "oom for ota url";
        if (fail_http_code) *fail_http_code = 500;
        if (fail_status) *fail_status = AICAM_ERROR_NO_MEMORY;
        return NULL;
    }
    snprintf(cur_url, OTA_HTTP_URL_BUF_MAX, "%s", params->url);

    int total_to = (params->timeout_ms > 0) ? params->timeout_ms : OTA_HTTP_DEFAULT_TIMEOUT_MS;
    int io_timeout_ms = (total_to > OTA_HTTP_IO_TIMEOUT_MS) ? OTA_HTTP_IO_TIMEOUT_MS : total_to;
    aicam_bool_t has_auth = (params->auth_header && params->auth_header[0]) ? AICAM_TRUE : AICAM_FALSE;

    for (uint32_t hop = 0; hop <= OTA_HTTP_MAX_REDIRECTS; hop++) {
        const network_tls_config_t *tls_ptr =
            ota_http_prepare_tls(cur_url, params->custom_ca_data, params->custom_ca_len, tls_cfg);

        http_client_config_t hc = {
            .url         = cur_url,
            .method      = HTTP_METHOD_GET,
            .user_agent  = params->user_agent,
            .timeout_ms  = io_timeout_ms,
            .buffer_size = OTA_HTTP_READ_CHUNK,
            .tls_config  = tls_ptr,
        };
        http_client_handle_t client = http_client_init(&hc);
        if (!client) {
            if (fail_msg) *fail_msg = "http client init failed";
            break;
        }
        if (has_auth && (hop == 0 || !params->auth_same_origin ||
                         ota_http_same_origin(params->url, cur_url))) {
            (void)http_client_set_header(client, "Authorization", params->auth_header);
        }

        int perf = http_client_perform(client);
        if (perf != 0) {
            LOG_SVC_WARN("[OTA_FETCH] GET perform failed (%d), retrying once in 1s", perf);
            osDelay(1000);
            perf = http_client_perform(client);
        }
        if (perf != 0) {
            http_client_cleanup(client);
            if (fail_msg) *fail_msg = "http download connect/perform failed";
            break;
        }

        int status = http_client_get_status_code(client);
        if (status >= 200 && status < 300) {
            buffer_free(cur_url);
            buffer_free(next_url);
            return client;
        }

        if (status == 301 || status == 302 || status == 303 ||
            status == 307 || status == 308) {
            const char *loc = http_client_get_location(client);
            if (hop >= OTA_HTTP_MAX_REDIRECTS) {
                http_client_cleanup(client);
                if (fail_msg) *fail_msg = "too many redirects";
                if (fail_status) *fail_status = AICAM_ERROR_NOT_FOUND;
                break;
            }
            if (!ota_http_resolve_url(cur_url, loc, next_url, OTA_HTTP_URL_BUF_MAX,
                                      AICAM_TRUE, fail_msg)) {
                http_client_cleanup(client);
                if (fail_status) *fail_status = AICAM_ERROR_NOT_FOUND;
                break;
            }
            LOG_SVC_INFO("[OTA_FETCH] redirect %d (%u/%u, loc_len=%u)",
                         status, (unsigned)(hop + 1u), (unsigned)OTA_HTTP_MAX_REDIRECTS,
                         (unsigned)strlen(next_url));
            http_client_cleanup(client);
            memcpy(cur_url, next_url, OTA_HTTP_URL_BUF_MAX);
            continue;
        }

        http_client_cleanup(client);
        if (fail_msg) {
            *fail_msg = (status == 401 || status == 403)
                            ? "download auth rejected"
                            : "download http status not 2xx";
        }
        if (fail_http_code) *fail_http_code = (status == 401 || status == 403) ? 401 : 502;
        if (fail_status) *fail_status = AICAM_ERROR_NOT_FOUND;
        break;
    }

    buffer_free(cur_url);
    buffer_free(next_url);
    return NULL;
}

static aicam_bool_t ota_http_read_exact(http_client_handle_t client, uint8_t *dst, size_t len)
{
    size_t got = 0;
    while (got < len) {
        int rd = http_client_read(client, (char *)dst + got, (int)(len - got));
        if (rd <= 0) return AICAM_FALSE;
        got += (size_t)rd;
    }
    return AICAM_TRUE;
}

static aicam_result_t ota_http_set_err(ota_http_fetch_result_t *res,
                                       aicam_result_t status,
                                       int http_code,
                                       const char *msg)
{
    if (res) {
        res->status = status;
        res->http_code = http_code;
        snprintf(res->message, sizeof(res->message), "%s", msg ? msg : "OTA failed");
    }
    return status;
}

/* ==================== Shared Fetch & Flash Engine ==================== */

aicam_result_t ota_http_fetch_and_flash(const ota_http_fetch_params_t *params,
                                        ota_http_quiesce_ctx_t *quiesce,
                                        ota_http_fetch_result_t *out_res)
{
    if (!params || !out_res) {
        return AICAM_ERROR_INVALID_PARAM;
    }
    memset(out_res, 0, sizeof(*out_res));
    out_res->status = AICAM_ERROR;
    out_res->http_code = 500;

    aicam_result_t final_ret = AICAM_ERROR;
    http_client_handle_t client = NULL;
    ota_header_t *hdr = NULL;
    uint8_t *hdr2 = NULL;
    uint8_t *stage = NULL;
    char *chunk = NULL;
    aicam_bool_t sha_active = AICAM_FALSE;
    mbedtls_sha256_context sha_ctx;

    const char *fail_msg = NULL;
    int fail_code = 502;
    aicam_result_t fail_status = AICAM_ERROR_NETWORK;
    network_tls_config_t tls_cfg;

    hdr = (ota_header_t *)buffer_calloc(1, sizeof(ota_header_t));
    if (!hdr) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_NO_MEMORY, 500, "OOM for OTAU header");
        goto cleanup;
    }
    uint8_t *hdr_raw = (uint8_t *)hdr;

    client = ota_http_open_get(params, &tls_cfg, &fail_msg, &fail_code, &fail_status);
    if (!client) {
        final_ret = ota_http_set_err(out_res, fail_status, fail_code,
                                     fail_msg ? fail_msg : "download failed");
        goto cleanup;
    }

    if (!ota_http_read_exact(client, hdr_raw, sizeof(ota_header_t))) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_NETWORK, 502, "header read failed");
        goto cleanup;
    }

    if (ota_header_verify(hdr) != 0) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422, "invalid OTAU header");
        goto cleanup;
    }

    /* Cross-model anti-misflash guard (AI models are cross-model within N6 family). */
    if (hdr->fw_type != OTA_FW_TYPE_AI_MODEL &&
        hdr->device_model != 0 &&
        hdr->device_model != OTA_DEVICE_MODEL) {
        LOG_SVC_ERROR("[OTA_FETCH] model mismatch: pkg=0x%04X dev=0x%04X",
                      (unsigned)hdr->device_model, (unsigned)OTA_DEVICE_MODEL);
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                     "package device_model mismatch");
        goto cleanup;
    }

    aicam_bool_t type_ok = AICAM_FALSE;
    if (hdr->fw_type == OTA_FW_TYPE_AI_MODEL || hdr->fw_type == OTA_FW_TYPE_CONFIG) {
        type_ok = (params->fw_type == FIRMWARE_AI_1 || params->fw_type == FIRMWARE_AI_2)
                      ? AICAM_TRUE : AICAM_FALSE;
    } else {
        FirmwareType hdr_ft = FIRMWARE_TYPE_COUNT;
        switch (hdr->fw_type) {
            case OTA_FW_TYPE_FSBL: hdr_ft = FIRMWARE_FSBL; break;
            case OTA_FW_TYPE_APP:  hdr_ft = FIRMWARE_APP;  break;
            case OTA_FW_TYPE_WEB:  hdr_ft = FIRMWARE_WEB;  break;
            case OTA_FW_TYPE_WIFI: hdr_ft = FIRMWARE_WIFI; break;
            default:               break;
        }
        type_ok = (hdr_ft == params->fw_type) ? AICAM_TRUE : AICAM_FALSE;
    }
    if (!type_ok) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                     "OTAU header fw_type mismatch");
        goto cleanup;
    }

    int64_t content_len = http_client_get_content_length(client);
    if (content_len > 0 && (uint64_t)content_len != (uint64_t)hdr->total_package_size) {
        LOG_SVC_ERROR("[OTA_FETCH] size mismatch: header=%u http=%lld",
                      (unsigned)hdr->total_package_size, (long long)content_len);
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                     "Content-Length mismatch vs OTAU header");
        goto cleanup;
    }
    if (params->expected_size > 0 &&
        params->expected_size != (uint64_t)hdr->total_package_size) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                     "manifest size mismatch vs OTAU header");
        goto cleanup;
    }

    uint32_t max_pkg = (params->max_package_bytes > 0)
                           ? params->max_package_bytes
                           : OTA_HTTP_DEFAULT_MAX_PKG;
    if (hdr->total_package_size < sizeof(ota_header_t) ||
        hdr->total_package_size > max_pkg) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                     "package size out of range");
        goto cleanup;
    }

    firmware_header_t fw_hdr = {0};
    fw_hdr.file_size = hdr->total_package_size;
    memcpy(fw_hdr.version, hdr->fw_ver, sizeof(fw_hdr.version));
    fw_hdr.crc32 = hdr->fw_crc32;

    ota_validation_options_t val_opts = {
        .validate_crc32          = AICAM_FALSE,
        .validate_signature      = AICAM_FALSE,
        .validate_version        = AICAM_FALSE,
        .validate_hardware       = AICAM_TRUE,
        .validate_partition_size = AICAM_TRUE,
        .allow_downgrade         = params->allow_downgrade,
        .min_version             = params->min_version,
        .max_version             = 0,
    };
    if (ota_validate_firmware_header(&fw_hdr, params->fw_type, &val_opts) != OTA_VALIDATION_OK) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                     "ota header/partition validation failed");
        goto cleanup;
    }
    {
        ota_validation_result_t sres = ota_validate_system_state(params->fw_type);
        if (sres != OTA_VALIDATION_OK) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_STATE, 412,
                                         (sres == OTA_VALIDATION_ERROR_INSUFFICIENT_POWER)
                                             ? "insufficient battery for OTA"
                                             : "system state invalid for OTA");
            goto cleanup;
        }
    }

    /* Record version string parsed from OTAU header */
    (void)ota_header_get_full_version(hdr, out_res->version, sizeof(out_res->version));
    if (!out_res->version[0]) {
        snprintf(out_res->version, sizeof(out_res->version), "%u.%u.%u.%u",
                 hdr->fw_ver[0], hdr->fw_ver[1], hdr->fw_ver[2], hdr->fw_ver[3]);
    }

    uint32_t package_total = hdr->total_package_size;
    uint32_t payload_size = package_total - (uint32_t)sizeof(ota_header_t);
    aicam_bool_t write_ota_header =
        (params->fw_type != FIRMWARE_FSBL && params->fw_type != FIRMWARE_WIFI)
            ? AICAM_TRUE : AICAM_FALSE;
    uint32_t expected_written = write_ota_header ? package_total : payload_size;
    out_res->package_total = package_total;
    out_res->expected_written = expected_written;

    aicam_bool_t check_sha256 =
        (params->expected_sha256 && params->expected_sha256[0] != '\0')
            ? AICAM_TRUE : AICAM_FALSE;
    if (check_sha256) {
        mbedtls_sha256_init(&sha_ctx);
        sha_active = AICAM_TRUE;
        (void)mbedtls_sha256_starts(&sha_ctx, 0);
        (void)mbedtls_sha256_update(&sha_ctx, hdr_raw, sizeof(ota_header_t));
    }

    uint32_t running_crc = 0xFFFFFFFFu;
    upgrade_handle_t handle = {0};
    size_t page_pos = 0;
    uint32_t written = 0;
    aicam_result_t result = AICAM_OK;

    if (params->fw_type == FIRMWARE_FSBL) {
        if (payload_size == 0 || payload_size > FSBL_SIZE) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                         "FSBL payload size out of range");
            goto cleanup;
        }
        stage = (uint8_t *)buffer_calloc_ex(1, payload_size, BUFFER_MEMORY_TYPE_PSRAM);
        if (!stage) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_NO_MEMORY, 500, "OOM staging FSBL");
            goto cleanup;
        }

        if (params->progress_cb) {
            params->progress_cb(OTA_HTTP_STAGE_DOWNLOADING,
                                (uint32_t)sizeof(ota_header_t), package_total,
                                params->progress_ctx);
        }

        uint32_t got = 0;
        uint64_t dl_start_ms = rtc_get_uptime_ms();
        uint32_t dl_budget_ms = (params->timeout_ms > 0)
                                    ? (uint32_t)params->timeout_ms
                                    : (uint32_t)OTA_HTTP_DEFAULT_TIMEOUT_MS;
        while (got < payload_size) {
            if ((rtc_get_uptime_ms() - dl_start_ms) > dl_budget_ms) {
                result = AICAM_ERROR_TIMEOUT;
                ota_http_set_err(out_res, AICAM_ERROR_TIMEOUT, 504,
                                 "FSBL download overall timeout");
                break;
            }
            uint32_t rem = payload_size - got;
            int want = (rem > OTA_HTTP_READ_CHUNK) ? (int)OTA_HTTP_READ_CHUNK : (int)rem;
            int rd = http_client_read(client, (char *)stage + got, want);
            if (rd <= 0) {
                result = AICAM_ERROR_NETWORK;
                ota_http_set_err(out_res, AICAM_ERROR_NETWORK, 502,
                                 (rd < 0) ? "FSBL HTTP read failed" : "FSBL download truncated");
                break;
            }
            if (check_sha256) {
                (void)mbedtls_sha256_update(&sha_ctx, stage + got, (size_t)rd);
            }
            running_crc = ota_http_crc32_update(running_crc, stage + got, (size_t)rd);
            got += (uint32_t)rd;
            if (params->progress_cb) {
                params->progress_cb(OTA_HTTP_STAGE_DOWNLOADING,
                                    (uint32_t)sizeof(ota_header_t) + got,
                                    package_total, params->progress_ctx);
            }
        }
        http_client_cleanup(client);
        client = NULL;

        if (result != AICAM_OK || got != payload_size) {
            final_ret = (result != AICAM_OK)
                            ? result
                            : ota_http_set_err(out_res, AICAM_ERROR_NETWORK, 502,
                                               "incomplete FSBL download; slot not switched");
            goto cleanup;
        }

        if (params->progress_cb) {
            params->progress_cb(OTA_HTTP_STAGE_VERIFYING, package_total, package_total,
                                params->progress_ctx);
        }

        running_crc ^= 0xFFFFFFFFu;
        if (running_crc != hdr->fw_crc32) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_CHECKSUM, 422,
                                         "FSBL CRC32 verification failed");
            goto cleanup;
        }
        if (check_sha256) {
            uint8_t digest[32];
            char calc_sha[65];
            (void)mbedtls_sha256_finish(&sha_ctx, digest);
            mbedtls_sha256_free(&sha_ctx);
            sha_active = AICAM_FALSE;
            ota_http_sha256_to_hex(digest, calc_sha);
            if (strcasecmp(calc_sha, params->expected_sha256) != 0) {
                final_ret = ota_http_set_err(out_res, AICAM_ERROR_CHECKSUM, 422,
                                             "FSBL SHA-256 verification failed");
                goto cleanup;
            }
        }

        LOG_SVC_INFO("[OTA_FETCH] FSBL staged OK: %u bytes, CRC 0x%08lX",
                     (unsigned)payload_size, (unsigned long)running_crc);

        if (params->progress_cb) {
            params->progress_cb(OTA_HTTP_STAGE_WRITING, 0, expected_written, params->progress_ctx);
        }
        ota_http_quiesce_for_flash(quiesce);
        if (ota_upgrade_begin(&handle, params->fw_type, &fw_hdr) != 0) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR, 500, "FSBL upgrade_begin failed");
            goto cleanup;
        }
        out_res->flash_erased = AICAM_TRUE;

        while (written < expected_written) {
            uint32_t rem = expected_written - written;
            size_t n = (rem > OTA_HTTP_READ_CHUNK) ? OTA_HTTP_READ_CHUNK : rem;
            if (ota_http_flash_write_buffered(&handle, stage + written, n,
                                              s_ota_http_page_buf, &page_pos) != 0) {
                result = AICAM_ERROR_IO;
                ota_http_set_err(out_res, AICAM_ERROR_IO, 500, "FSBL flash write failed");
                break;
            }
            written += (uint32_t)n;
            if (params->progress_cb) {
                params->progress_cb(OTA_HTTP_STAGE_WRITING, written, expected_written,
                                    params->progress_ctx);
            }
        }
        if (result == AICAM_OK &&
            ota_http_flash_flush_buffered(&handle, s_ota_http_page_buf, &page_pos) != 0) {
            result = AICAM_ERROR_IO;
            ota_http_set_err(out_res, AICAM_ERROR_IO, 500, "FSBL flash flush failed");
        }
        buffer_free(stage);
        stage = NULL;
        if (result != AICAM_OK || written != expected_written) {
            final_ret = (result != AICAM_OK)
                            ? result
                            : ota_http_set_err(out_res, AICAM_ERROR_IO, 500,
                                               "FSBL flash write incomplete");
            goto cleanup;
        }
    } else {
        /* Non-FSBL: close probe GET #1, quiesce + erase, stream GET #2 directly to Flash. */
        http_client_cleanup(client);
        client = NULL;

        LOG_SVC_INFO("[OTA_FETCH] erase-before-stream: type=%d pkg=%u",
                     (int)params->fw_type, (unsigned)package_total);

        if (params->progress_cb) {
            params->progress_cb(OTA_HTTP_STAGE_WRITING, 0, expected_written, params->progress_ctx);
        }
        ota_http_quiesce_for_flash(quiesce);
        if (params->fw_type == FIRMWARE_AI_1 || params->fw_type == FIRMWARE_AI_2) {
            /* Single-slot XIP AI partition: unload model before erasing so a failed
             * transfer can never restart NPU inference against erased 0xFF flash. */
            ai_unload_model();
            if (quiesce) quiesce->ai_flash_touched = AICAM_TRUE;
        }
        if (ota_upgrade_begin(&handle, params->fw_type, &fw_hdr) != 0) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR, 500, "upgrade_begin failed");
            goto cleanup;
        }
        out_res->flash_erased = AICAM_TRUE;

        fail_msg = NULL;
        fail_code = 502;
        fail_status = AICAM_ERROR_IO;
        client = ota_http_open_get(params, &tls_cfg, &fail_msg, &fail_code, &fail_status);
        if (!client) {
            aicam_result_t st = (fail_status == AICAM_ERROR_NETWORK) ? AICAM_ERROR_IO : fail_status;
            final_ret = ota_http_set_err(out_res, st, fail_code,
                                         fail_msg ? fail_msg : "re-GET failed");
            goto cleanup;
        }

        hdr2 = (uint8_t *)buffer_calloc(1, sizeof(ota_header_t));
        if (!hdr2) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_NO_MEMORY, 500,
                                         "OOM for re-GET header");
            goto cleanup;
        }
        if (!ota_http_read_exact(client, hdr2, sizeof(ota_header_t)) ||
            memcmp(hdr2, hdr_raw, sizeof(ota_header_t)) != 0) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                         "header changed or failed on re-GET");
            goto cleanup;
        }
        buffer_free(hdr2);
        hdr2 = NULL;

        if (write_ota_header) {
            if (ota_http_flash_write_buffered(&handle, hdr_raw, sizeof(ota_header_t),
                                              s_ota_http_page_buf, &page_pos) != 0) {
                final_ret = ota_http_set_err(out_res, AICAM_ERROR_IO, 500,
                                             "write OTAU header failed");
                goto cleanup;
            }
            written = (uint32_t)sizeof(ota_header_t);
        }

        chunk = (char *)buffer_calloc(1, OTA_HTTP_READ_CHUNK);
        if (!chunk) {
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_NO_MEMORY, 500, "OOM for read chunk");
            goto cleanup;
        }

        int rd = 0;
        uint64_t dl_start_ms = rtc_get_uptime_ms();
        uint32_t dl_budget_ms = (params->timeout_ms > 0)
                                    ? (uint32_t)params->timeout_ms
                                    : (uint32_t)OTA_HTTP_DEFAULT_TIMEOUT_MS;
        while ((rd = http_client_read(client, chunk, (int)OTA_HTTP_READ_CHUNK)) > 0) {
            if ((rtc_get_uptime_ms() - dl_start_ms) > dl_budget_ms) {
                result = AICAM_ERROR_TIMEOUT;
                ota_http_set_err(out_res, AICAM_ERROR_TIMEOUT, 504,
                                 "download overall timeout");
                break;
            }
            if ((uint32_t)rd > (expected_written - written)) {
                result = AICAM_ERROR_INVALID_DATA;
                ota_http_set_err(out_res, AICAM_ERROR_INVALID_DATA, 422,
                                 "stream exceeded package size");
                break;
            }
            if (check_sha256) {
                (void)mbedtls_sha256_update(&sha_ctx, (const uint8_t *)chunk, (size_t)rd);
            }
            running_crc = ota_http_crc32_update(running_crc, (const uint8_t *)chunk, (size_t)rd);
            if (ota_http_flash_write_buffered(&handle, (const uint8_t *)chunk, (size_t)rd,
                                              s_ota_http_page_buf, &page_pos) != 0) {
                result = AICAM_ERROR_IO;
                ota_http_set_err(out_res, AICAM_ERROR_IO, 500, "flash write chunk failed");
                break;
            }
            written += (uint32_t)rd;
            if (params->progress_cb) {
                params->progress_cb(OTA_HTTP_STAGE_WRITING, written, expected_written,
                                    params->progress_ctx);
            }
        }
        if (result == AICAM_OK &&
            ota_http_flash_flush_buffered(&handle, s_ota_http_page_buf, &page_pos) != 0) {
            result = AICAM_ERROR_IO;
            ota_http_set_err(out_res, AICAM_ERROR_IO, 500, "flash flush failed");
        }
        buffer_free(chunk);
        chunk = NULL;
        http_client_cleanup(client);
        client = NULL;

        char calc_sha[65] = {0};
        if (check_sha256) {
            uint8_t digest[32];
            (void)mbedtls_sha256_finish(&sha_ctx, digest);
            mbedtls_sha256_free(&sha_ctx);
            sha_active = AICAM_FALSE;
            ota_http_sha256_to_hex(digest, calc_sha);
        }

        if (result != AICAM_OK || rd < 0 || written != expected_written) {
            if (result == AICAM_OK) {
                char msg[96];
                snprintf(msg, sizeof(msg), "incomplete download (%lu/%lu); slot not switched",
                         (unsigned long)written, (unsigned long)expected_written);
                final_ret = ota_http_set_err(out_res, AICAM_ERROR_IO, 502, msg);
            } else {
                final_ret = result;
            }
            goto cleanup;
        }

        if (params->progress_cb) {
            params->progress_cb(OTA_HTTP_STAGE_VERIFYING, expected_written, expected_written,
                                params->progress_ctx);
        }

        running_crc ^= 0xFFFFFFFFu;
        if (running_crc != hdr->fw_crc32) {
            LOG_SVC_ERROR("[OTA_FETCH] CRC32 mismatch: calc=0x%08lX header=0x%08lX",
                          (unsigned long)running_crc, (unsigned long)hdr->fw_crc32);
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_CHECKSUM, 422,
                                         "CRC32 mismatch; slot not switched");
            goto cleanup;
        }
        if (check_sha256 && strcasecmp(calc_sha, params->expected_sha256) != 0) {
            LOG_SVC_ERROR("[OTA_FETCH] SHA-256 mismatch: calc=%s expect=%s",
                          calc_sha, params->expected_sha256);
            final_ret = ota_http_set_err(out_res, AICAM_ERROR_CHECKSUM, 422,
                                         "SHA-256 mismatch; slot not switched");
            goto cleanup;
        }
    }

    if (ota_http_verify_flash_crc(handle.base_offset, write_ota_header,
                                  payload_size, hdr->fw_crc32) != AICAM_OK) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR_CHECKSUM, 422,
                                     "flash readback CRC failed; slot not switched");
        goto cleanup;
    }

    if (ota_upgrade_finish(&handle) != 0) {
        final_ret = ota_http_set_err(out_res, AICAM_ERROR, 500, "ota_upgrade_finish failed");
        goto cleanup;
    }

    /* Post-write component hooks */
    if (params->fw_type == FIRMWARE_AI_2) {
        /* Inverted NVS naming: ai_1_active == TRUE selects AI_2 (user OTA model slot). */
        (void)json_config_set_ai_1_active(AICAM_TRUE);
        if (ai_reload_model() == AICAM_OK) {
            if (quiesce) quiesce->ai_flash_touched = AICAM_FALSE;
        } else {
            LOG_SVC_WARN("[OTA_FETCH] ai_reload_model failed after AI OTA; keeping AI stopped until reboot");
        }
    } else if (params->fw_type == FIRMWARE_WEB) {
        (void)web_recovery_reload_assets();
    } else if (params->fw_type == FIRMWARE_WIFI) {
        wifi_mark_update_pending();
    }

    out_res->bytes_written = written;
    out_res->status = AICAM_OK;
    out_res->http_code = 200;
    snprintf(out_res->message, sizeof(out_res->message), "Package written and verified");
    final_ret = AICAM_OK;

cleanup:
    if (sha_active) {
        mbedtls_sha256_free(&sha_ctx);
        sha_active = AICAM_FALSE;
    }
    if (client) {
        http_client_cleanup(client);
        client = NULL;
    }
    if (chunk) {
        buffer_free(chunk);
        chunk = NULL;
    }
    if (stage) {
        buffer_free(stage);
        stage = NULL;
    }
    if (hdr2) {
        buffer_free(hdr2);
        hdr2 = NULL;
    }
    if (hdr) {
        buffer_free(hdr);
        hdr = NULL;
    }
    return final_ret;
}
