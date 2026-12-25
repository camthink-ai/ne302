/**
 * @file ota_http_fetch.h
 * @brief Shared HTTP/HTTPS streaming OTA download, verification, and flash engine.
 *
 * Used by both standalone HTTP/HTTPS OTA (CT-OTA/1, http_ota_service.c) and
 * MQTT remote OTA (CT-Remote/1, remote_cmd.c) so both transport control planes
 * share one battle-tested download, 3xx redirect, camera/AI quiesce, 4KB
 * buffered flash write, CRC32/SHA-256, and flash readback pipeline.
 */

#ifndef OTA_HTTP_FETCH_H
#define OTA_HTTP_FETCH_H

#include "aicam_types.h"
#include "ota_service.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_HTTP_STAGE_DOWNLOADING = 0, /* Downloading payload to staging buffer (e.g. FSBL) */
    OTA_HTTP_STAGE_WRITING,         /* Streaming/writing firmware chunks to NOR Flash */
    OTA_HTTP_STAGE_VERIFYING,       /* Verifying CRC32 / SHA-256 / Flash readback */
} ota_http_stage_t;

typedef void (*ota_http_progress_cb_t)(ota_http_stage_t stage,
                                       uint32_t done_bytes,
                                       uint32_t total_bytes,
                                       void *user_ctx);

/**
 * @brief Tracks camera/AI quiesce state across one or more OTA packages.
 *        Callers initialize to zero, pass to ota_http_fetch_and_flash(), and
 *        call ota_http_restore_after_flash() on error / non-reboot completion
 *        (or ota_http_quiesce_discard() when rebooting immediately).
 */
typedef struct {
    aicam_bool_t stopped_camera;
    aicam_bool_t stopped_ai;
    aicam_bool_t ai_flash_touched; /* Single-slot AI flash erased; never restart NPU on 0xFF */
} ota_http_quiesce_ctx_t;

typedef struct {
    const char             *url;
    FirmwareType            fw_type;
    const char             *expected_sha256;   /* Optional 64-hex SHA-256 over full OTAU pkg */
    uint64_t                expected_size;     /* Optional manifest package size; 0 = skip */
    uint32_t                max_package_bytes; /* 0 = default 16 MB cap */
    const char             *auth_header;       /* Optional Authorization header value */
    aicam_bool_t            auth_same_origin;  /* Strip Authorization on cross-origin redirect */
    const char             *custom_ca_data;    /* Optional NUL-terminated PEM CA buffer */
    size_t                  custom_ca_len;     /* PEM byte length (excluding NUL); 0 = builtin CA */
    const char             *user_agent;        /* Optional HTTP User-Agent */
    int                     timeout_ms;        /* 0 = default 180000 ms */
    aicam_bool_t            allow_downgrade;   /* Forwarded to ota_validate_firmware_header */
    uint32_t                min_version;       /* Forwarded to ota_validate_firmware_header */
    ota_http_progress_cb_t  progress_cb;       /* Optional stage/progress callback */
    void                   *progress_ctx;
} ota_http_fetch_params_t;

typedef struct {
    aicam_result_t status;
    int            http_code;        /* Semantic HTTP-style code: 200, 401, 412, 422, 500, 502 */
    aicam_bool_t   flash_erased;     /* TRUE once ota_upgrade_begin() succeeded */
    uint32_t       bytes_written;
    uint32_t       expected_written;
    uint32_t       package_total;
    char           version[32];      /* Parsed from OTAU package header */
    char           message[96];
} ota_http_fetch_result_t;

/* ==================== URL & Quiesce Helpers ==================== */

/**
 * @brief Compare URL origins (scheme + host + explicit/implicit port).
 */
aicam_bool_t ota_http_same_origin(const char *a, const char *b);

/**
 * @brief Resolve an HTTP redirect Location or relative URL against base_url.
 *        Supports http(s)://, //host/..., and /path. Refuses https->http when
 *        forbid_downgrade is AICAM_TRUE.
 */
aicam_bool_t ota_http_resolve_url(const char *base_url,
                                  const char *loc,
                                  char *out_url,
                                  size_t out_cap,
                                  aicam_bool_t forbid_downgrade,
                                  const char **fail_msg);

/**
 * @brief Stop AI pipeline, drain in-flight capture, and stop camera before Flash erase.
 */
void ota_http_quiesce_for_flash(ota_http_quiesce_ctx_t *ctx);

/**
 * @brief Restore camera/AI stopped by ota_http_quiesce_for_flash().
 *        No-ops on LP fast-wake or when ai_flash_touched is set (for AI).
 */
void ota_http_restore_after_flash(ota_http_quiesce_ctx_t *ctx, aicam_bool_t is_lp_fast_wake);

/**
 * @brief Clear quiesce bookkeeping without restarting camera/AI (before reboot).
 */
void ota_http_quiesce_discard(ota_http_quiesce_ctx_t *ctx);

/* ==================== Shared Streaming OTA Engine ==================== */

/**
 * @brief Download an OTAU package over HTTP/HTTPS, validate header/model/type/
 *        size/CRC32/optional SHA-256, write to Flash in 4KB pages, verify via
 *        Flash readback CRC32, call ota_upgrade_finish(), and run post-write
 *        component hooks (web assets reload / ai active slot / wifi pending).
 *
 * Caller MUST hold ota_try_claim_external_busy() before invoking.
 */
aicam_result_t ota_http_fetch_and_flash(const ota_http_fetch_params_t *params,
                                        ota_http_quiesce_ctx_t *quiesce,
                                        ota_http_fetch_result_t *out_res);

#ifdef __cplusplus
}
#endif

#endif /* OTA_HTTP_FETCH_H */
