/**
 * @file http_ota_service.h
 * @brief Standalone HTTP/HTTPS OTA Version Management Service (CT-OTA/1)
 *
 * Independent of MQTT / persistent connections. Supports:
 *   - Fixed time-of-day scheduled check-ins (with deterministic jitter)
 *   - Server-driven one-shot defer (survives intermediate unrelated wakes)
 *   - Opportunistic piggyback check on business wakes (blocked during active defer)
 *   - On-demand manual check (Web UI / CLI)
 *   - Streaming OTAU download with CRC32 + SHA-256 + flash readback verification
 *   - Safe multi-package execution (web -> ai -> wifi -> fsbl -> app -> single reboot)
 *   - Tiered progress & terminal reporting + post-reboot boot_confirmed / rolled_back
 *   - Persistent per-component anti-loop blacklist
 */

#ifndef HTTP_OTA_SERVICE_H
#define HTTP_OTA_SERVICE_H

#include "aicam_types.h"
#include "service_interfaces.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HTTP_OTA_STATE_IDLE = 0,
    HTTP_OTA_STATE_CHECKING,
    HTTP_OTA_STATE_DOWNLOADING,
    HTTP_OTA_STATE_VERIFYING,
    HTTP_OTA_STATE_REBOOTING,
} http_ota_run_state_t;

typedef struct {
    http_ota_run_state_t state;
    uint8_t              percent;
    char                 active_type[16];
    char                 active_version[32];
    char                 active_release_id[64];

    uint64_t             last_check_at;
    char                 last_action[16];     /* "none" | "defer" | "upgrade" | "error" | "" */
    int32_t              last_http_status;
    char                 last_message[96];

    uint64_t             next_check_at;       /* UTC unix sec, 0 if disabled/none */
    uint64_t             defer_due_at;        /* UTC unix sec, 0 if no active defer */

    aicam_bool_t         last_ota_valid;
    char                 last_ota_release_id[64];
    char                 last_ota_type[16];
    char                 last_ota_from_ver[32];
    char                 last_ota_to_ver[32];
    char                 last_ota_phase[24];
    int32_t              last_ota_code;
    uint64_t             last_ota_ts;

    aicam_bool_t         boot_report_pending;
    aicam_bool_t         has_custom_ca;
} http_ota_status_t;

/* ==================== Service Lifecycle ==================== */

aicam_result_t http_ota_service_init(void *config);
aicam_result_t http_ota_service_start(void);
aicam_result_t http_ota_service_stop(void);
aicam_result_t http_ota_service_deinit(void);
service_state_t http_ota_service_get_state(void);

/* ==================== Trigger & Scheduling Integration ==================== */

/**
 * @brief Enqueue an asynchronous HTTP OTA check on the background worker.
 * @param trigger "manual" | "scheduled" | "piggyback"
 * @return AICAM_OK if queued, AICAM_ERROR_BUSY if already running,
 *         AICAM_ERROR_INVALID_PARAM if URL is empty.
 */
aicam_result_t http_ota_service_trigger_check_async(const char *trigger);

/**
 * @brief Run an HTTP OTA check synchronously on the caller's thread
 *        (used by low-power RTC wake handler before returning to sleep).
 * @param trigger "scheduled" | "piggyback" | "manual"
 * @param wait_net_ms Max milliseconds to wait for STA network readiness.
 */
aicam_result_t http_ota_service_run_check_sync(const char *trigger, uint32_t wait_net_ms);

/**
 * @brief Opportunistic piggyback check called from prepare_for_sleep().
 *        Only runs when network is ALREADY up, HTTP OTA is enabled, no OTA
 *        check ran this boot, no server defer is active, and the next regular
 *        node falls within (now, now + piggyback_window_sec].
 */
void http_ota_service_try_piggyback(void);

/**
 * @brief Called by service_start() in LOW_POWER essential-only wakes to decide
 *        whether communication_service must be brought up even when capture
 *        upload does not need network.
 *        Returns TRUE if:
 *          1. A post-reboot boot_confirmed/rolled_back report is pending (and
 *             within wake retry budget), OR
 *          2. HTTP OTA is enabled and a scheduled or deferred check is due now.
 */
aicam_bool_t http_ota_service_needs_network_this_wake(void);

/**
 * @brief Send pending post-reboot boot_confirmed / rolled_back report synchronously
 *        (used on LP RTC wake before sleep). No-op if none pending.
 */
void http_ota_service_send_boot_report_sync(uint32_t wait_net_ms);

/**
 * @brief Enqueue pending post-reboot boot report on the async worker once STA is ready
 *        (used in full-speed / awake poll path). No-op if none pending or already queued.
 */
void http_ota_service_kick_boot_report_async(void);

/**
 * @brief Wait for any in-flight HTTP OTA check/download before entering sleep.
 * @return AICAM_OK when idle, AICAM_ERROR_TIMEOUT if still flashing/busy.
 */
aicam_result_t http_ota_service_before_sleep(void);

/**
 * @brief Returns TRUE if an LP fast-wake OTA just wrote a reboot-required
 *        package and wants enter_sleep_mode() to do a short 5s U0 power-cycle
 *        so FSBL cold-boots into the new slot and reports boot_confirmed.
 */
aicam_bool_t http_ota_service_needs_confirm_reboot_wake(void);

/**
 * @brief Read current runtime + persisted HTTP OTA status snapshot.
 */
aicam_result_t http_ota_service_get_status(http_ota_status_t *out);

/**
 * @brief Notify service that http_ota_config was modified (clears stale defer/handled).
 */
void http_ota_service_on_config_changed(void);

/**
 * @brief Clear all anti-loop blacklist entries.
 */
void http_ota_service_clear_blacklist(void);

/**
 * @brief Register debug CLI commands (`http_ota ...`).
 */
void http_ota_register_debug_commands(void);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_OTA_SERVICE_H */
