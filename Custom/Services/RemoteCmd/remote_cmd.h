/**
 * @file remote_cmd.h
 * @brief MQTT remote command worker (config_report/update, ota_update, reboot)
 *
 * Full-speed / config mode: extended commands (config_get/set, reboot, caps_report,
 * Birth/LWT) are always active by default (matching capture / sleep).
 * - remote_cmd_enable gates ONLY low-power fast-wake downlink subscription and
 *   the pre-sleep listen window (listen_ms, default 0 = zero-wait Retain path).
 * - remote_ota_enable globally gates MQTT ota_update (default false).
 * OTA boot_confirmed may still publish via try_boot_report() when ota_rpt pending.
 */

#ifndef REMOTE_CMD_H
#define REMOTE_CMD_H

#include "aicam_types.h"
#include "service_interfaces.h"
#include "mqtt_service.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

aicam_result_t remote_cmd_init(void *config);
aicam_result_t remote_cmd_start(void);
aicam_result_t remote_cmd_stop(void);
aicam_result_t remote_cmd_deinit(void);
service_state_t remote_cmd_get_state(void);

/** Reload enable/listen_ms from MQTT JSON config (after web/MQTT config save). */
void remote_cmd_reload_config(void);

/** True when low-power wake downlink subscribe (remote_cmd_enable) is set. */
aicam_bool_t remote_cmd_is_enabled(void);

/** True when MQTT remote OTA (remote_ota_enable) is allowed globally. */
aicam_bool_t remote_cmd_is_ota_enabled(void);

/**
 * Subscribe gate for LP time-optimized MQTT CONNECTED wakes: returns true when
 * remote_cmd_enable (LP wake subscribe) is enabled. Full-speed / config modes
 * always subscribe independently of this gate.
 */
aicam_bool_t remote_cmd_should_subscribe(void);

/** True while a remote_cmd job is running or queued. */
aicam_bool_t remote_cmd_is_busy(void);

/**
 * Enqueue a parsed MQTT control command (CONFIG_REPORT / UPDATE / OTA_UPDATE).
 * Takes ownership of any heap pointers inside cmd->params on success.
 */
aicam_result_t remote_cmd_submit(mqtt_control_cmd_t *cmd);

/**
 * Enqueue a legacy MQTT capture command onto the async worker so capture and
 * chunked QoS>0 publishing never block ms_mqtt_client_task's PUBACK loop.
 * Works regardless of remote_cmd_enable.
 */
aicam_result_t remote_cmd_submit_capture(const mqtt_control_cmd_t *cmd,
                                         const char *response_topic);

/**
 * Sleep gate: optional listen window (if enabled) then wait until !busy.
 * On exit, blocks further remote_cmd_submit() until remote_cmd_allow_submits()
 * (closes the check-then-sleep race). Fast-path when disabled and idle.
 */
aicam_result_t remote_cmd_before_sleep(void);

/**
 * Re-open submit after wake / MQTT reconnect / start.
 * Safe to call anytime; clears the before_sleep reject latch.
 */
void remote_cmd_allow_submits(void);

/** NVS one-shot: OTA finished and reboot pending / boot report not yet sent. */
aicam_bool_t remote_cmd_ota_pending_report(void);

/**
 * LP wake gate for pending boot_confirmed: true if network should come up,
 * with a capped wake budget so a permanently unreachable broker cannot force
 * networking every wake forever. Increments wake_tries when returning true.
 */
aicam_bool_t remote_cmd_ota_pending_should_wake(void);

/**
 * After MQTT connects: if NVS pending, publish boot_confirmed once and clear.
 * Safe to call when disabled (pending still reports).
 */
aicam_result_t remote_cmd_try_boot_report(void);

/**
 * Unified MQTT CONNECTED hook: re-opens submits, triggers pending OTA boot
 * report, and schedules a 1-shot Birth presence publish in always_online mode
 * (skipped on LP deep-sleep wakes for zero extra overhead).
 */
void remote_cmd_on_mqtt_connected(void);

/** Record SUBACK arrival for zero-wait listen_ms==0 fast sleep. */
void remote_cmd_on_mqtt_subscribed(void);

/** Notify that a retained control message arrived (RETAIN==1). */
void remote_cmd_mark_retain_received(void);

/** Immediately clear the broker retained message on data_receive_topic. */
void remote_cmd_clear_retain_now(void);

/**
 * Notify early sleep release (cloud sent sleep / task_completed) so an active
 * remote_cmd_listen_ms window can exit immediately.
 */
void remote_cmd_notify_sleep_release(aicam_bool_t from_retain);

/**
 * Atomically verify remote_cmd is idle and not entering sleep/reboot, then
 * reserve an inline job slot so remote_cmd_before_sleep() waits until an
 * inline sleep/task_completed retain-clear + ACK finishes publishing.
 */
aicam_bool_t remote_cmd_try_begin_inline_sleep(void);

/** Release the inline job slot reserved by remote_cmd_try_begin_inline_sleep(). */
void remote_cmd_end_inline_sleep(void);

/**
 * Check whether a non-empty request_id was recently accepted/executed.
 * Read-only so commands rejected with 503/412 can be safely retried.
 */
aicam_bool_t remote_cmd_is_duplicate_request_id(const char *request_id);

/** Record an accepted/executed request_id into the RAM deduplication ring. */
void remote_cmd_record_request_id(const char *request_id);

/**
 * Publish a 1-shot presence transition when power mode switches live
 * (full_speed <-> low_power). No-op if MQTT disconnected or remote_cmd disabled.
 */
void remote_cmd_publish_presence_mode_change(aicam_bool_t to_low_power);

#ifdef __cplusplus
}
#endif

#endif /* REMOTE_CMD_H */
