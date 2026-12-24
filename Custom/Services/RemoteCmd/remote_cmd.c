/**
 * @file remote_cmd.c
 * @brief Async worker for MQTT remote commands (config / OTA)
 */

#include "remote_cmd.h"
#include "json_config_mgr.h"
#include "mqtt_service.h"
#include "ota_service.h"
#include "ota_header.h"
#include "api_ota_module.h"
#include "http_client.h"
#include "buffer_mgr.h"
#include "debug.h"
#include "cmsis_os2.h"
#include "tx_api.h"
#include "storage.h"
#include "core_init.h"
#include "drtc.h"
#include "cJSON.h"
#include "stm32n6xx_hal.h"
#include "common_utils.h"
#include "system_service.h"
#include "device_service.h"
#include "ai_service.h"
#include "Services/Video/video_stream_hub.h"
#include "wifi.h"
#include "web_recovery.h"
#include "mem_map.h"
#include "fsbl_app_common.h"
#include "board_hw.h"
#include "camera.h"
#include "usb_cherry.h"
#include "upload_coordinator.h"
#include "rtsp_service.h"
#include "rtmp_service.h"
#include "webhook_service.h"
#include "auth_mgr.h"
#include "netif_manager.h"
#include "communication_service.h"
#include "sl_net_netif.h"
#if NETIF_WIFI_HALOW_IS_ENABLE
#include "mm_halow_netif.h"
#endif
#if ENABLE_U0_MODULE
#include "u0_module.h"
#endif

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define REMOTE_CMD_QUEUE_DEPTH   4
#define REMOTE_CMD_TASK_STACK    (4096 * 4)
#define REMOTE_CMD_TASK_PRIO     osPriorityBelowNormal
#define REMOTE_CMD_LISTEN_MAX_MS 15000u
#define REMOTE_CMD_CFG_WAIT_MS   30000u
#define REMOTE_CMD_CAP_WAIT_MS   90000u
#define REMOTE_CMD_OTA_WAIT_MS   (5u * 60u * 1000u)
#define REMOTE_CMD_OTA_URL_MAX   1024
#define REMOTE_CMD_OTA_REDIRECT_URL_MAX 2048u
#define REMOTE_CMD_OTA_MAX_REDIRECTS 5u
#define REMOTE_CMD_READ_CHUNK    4096
#define REMOTE_CMD_OTA_HTTP_TRIES 3u
#define REMOTE_CMD_OTA_RETRY_DELAY_MS 2000u
#define REMOTE_CMD_OTA_PROGRESS_STEP 5u  /* publish at least every N percent */
#define REMOTE_CMD_OTA_PROGRESS_MIN_MS 1000u /* min interval between intermediate progress publishes */
#define REMOTE_CMD_OTA_PROGRESS_MAX_MS 5000u /* slow-link heartbeat if >=1% advanced */
#define REMOTE_CMD_OTA_HTTP_TIMEOUT_MS 180000
#define REMOTE_CMD_OTA_RPT_WAKE_MAX 5u
#define REMOTE_CMD_OTA_REBOOT_DELAY_MS 2000u
#define REMOTE_CMD_RECENT_RID_CAP 16u
#define REMOTE_CMD_SUBACK_GRACE_MS 200u
#define REMOTE_CMD_SUBACK_WAIT_MAX_MS 1000u
#define NVS_KEY_OTA_RPT          "ota_rpt"

/* Fixed-size 4K buffered writes (match Web / NOR erase sector). Raw TCP-sized
 * write_chunk after erase-before-stream caused IWDG / A/B rollback. */
#define REMOTE_OTA_WRITE_BUF_SIZE         4096

/* Single OTA worker — keep 4K write page off the task stack. */
static uint8_t s_remote_ota_page_buf[REMOTE_OTA_WRITE_BUF_SIZE] ALIGN_32 IN_PSRAM;

static uint8_t remote_cmd_task_stack[REMOTE_CMD_TASK_STACK] ALIGN_32 IN_PSRAM;
static TX_QUEUE remote_cmd_queue_cb __attribute__((aligned(8)));
static uint8_t remote_cmd_queue_mem[REMOTE_CMD_QUEUE_DEPTH * sizeof(ULONG)]
    __attribute__((aligned(8)));
static const osMessageQueueAttr_t remote_cmd_queue_attr = {
    .name = "remote_cmd_q",
    .cb_mem = &remote_cmd_queue_cb,
    .cb_size = sizeof(remote_cmd_queue_cb),
    .mq_mem = remote_cmd_queue_mem,
    .mq_size = sizeof(remote_cmd_queue_mem),
};

typedef enum {
    REMOTE_JOB_NONE = 0,
    REMOTE_JOB_CONFIG_REPORT,
    REMOTE_JOB_CONFIG_UPDATE,
    REMOTE_JOB_OTA_UPDATE,
    REMOTE_JOB_BOOT_REPORT,
    REMOTE_JOB_CAPTURE,
    REMOTE_JOB_REBOOT,
    REMOTE_JOB_CAPS_REPORT,
    REMOTE_JOB_PRESENCE_BIRTH
} remote_job_type_t;

typedef struct {
    remote_job_type_t type;
    char cmd_name[32];
    char request_id[64];
    char *owned_payload;          /* config JSON or freed after use */
    size_t owned_payload_len;
    char sections_csv[256];       /* optional config_get section filter */
    char ota_url[REMOTE_CMD_OTA_URL_MAX];
    char firmware_type[16];
    aicam_bool_t cap_enable_ai;
    uint32_t cap_chunk_size;
    aicam_bool_t cap_store_to_sd;
    char response_topic[128];
    uint32_t reboot_delay_sec;
    aicam_bool_t from_retain;
} remote_job_t;

typedef struct {
    uint8_t pending;              /* 1 = need boot_confirmed publish */
    uint8_t success;              /* pre-reboot write result */
    uint8_t fw_type;
    uint8_t wake_tries;           /* LP wakes that forced network for pending */
    char version[32];
    char request_id[64];
} ota_report_nvs_t;

static struct {
    service_state_t state;
    aicam_bool_t enable;
    uint32_t listen_ms;
    volatile int32_t pending_jobs; /* queued + running; sleep waits on this */
    volatile aicam_bool_t submit_blocked; /* set by before_sleep; cleared on wake */
    volatile aicam_bool_t retain_dirty; /* true only when a RETAIN==1 cmd arrived */
    volatile uint32_t retain_gen; /* monotonic bump on every retain arrival */
    volatile aicam_bool_t suback_received; /* set on MQTT_EVENT_SUBSCRIBED */
    volatile uint32_t suback_tick_ms;
    volatile aicam_bool_t early_sleep_requested; /* set by sleep / task_completed */
    volatile remote_job_type_t active_type;
    osMutexId_t worker_mutex;
    osMessageQueueId_t queue;
    osThreadId_t task;
    ota_report_nvs_t ota_rpt;
    aicam_bool_t ota_rpt_loaded;
    aicam_bool_t ota_stopped_ai;
    aicam_bool_t ota_stopped_camera;
    aicam_bool_t ota_ai_flash_touched; /* single-slot AI flash erased; never restart AI on old weights */
    aicam_bool_t reboot_pending; /* set by OTA/reboot; reset after queue drains */
    uint32_t reboot_delay_ms;
    char recent_rids[REMOTE_CMD_RECENT_RID_CAP][64];
    uint32_t recent_rid_next;
} g_rc;

/* ==================== Config / NVS helpers ==================== */

static void remote_cmd_load_cfg(void)
{
    mqtt_service_config_t cfg;
    if (json_config_get_mqtt_service_config(&cfg) == AICAM_OK) {
        g_rc.enable = cfg.remote_cmd_enable ? AICAM_TRUE : AICAM_FALSE;
        g_rc.listen_ms = cfg.remote_cmd_listen_ms;
        if (g_rc.listen_ms > REMOTE_CMD_LISTEN_MAX_MS) {
            g_rc.listen_ms = REMOTE_CMD_LISTEN_MAX_MS;
        }
    } else {
        g_rc.enable = MQTT_REMOTE_CMD_ENABLE_DEFAULT;
        g_rc.listen_ms = MQTT_REMOTE_CMD_LISTEN_MS_DEFAULT;
    }
}

static void remote_cmd_load_ota_nvs(void)
{
    ota_report_nvs_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    int n = storage_nvs_read(NVS_USER, NVS_KEY_OTA_RPT, &tmp, sizeof(tmp));
    if (n == (int)sizeof(tmp) && tmp.pending) {
        g_rc.ota_rpt = tmp;
    } else {
        memset(&g_rc.ota_rpt, 0, sizeof(g_rc.ota_rpt));
    }
    g_rc.ota_rpt_loaded = AICAM_TRUE;
}

static aicam_result_t remote_cmd_save_ota_nvs(const ota_report_nvs_t *rpt)
{
    if (!rpt) {
        return AICAM_ERROR_INVALID_PARAM;
    }
    if (storage_nvs_write(NVS_USER, NVS_KEY_OTA_RPT, rpt, sizeof(*rpt)) < 0) {
        return AICAM_ERROR;
    }
    g_rc.ota_rpt = *rpt;
    return AICAM_OK;
}

static void remote_cmd_clear_ota_nvs(void)
{
    ota_report_nvs_t z;
    memset(&z, 0, sizeof(z));
    (void)storage_nvs_write(NVS_USER, NVS_KEY_OTA_RPT, &z, sizeof(z));
    memset(&g_rc.ota_rpt, 0, sizeof(g_rc.ota_rpt));
}

static aicam_bool_t remote_cmd_parse_fw_type(const char *s, FirmwareType *out)
{
    if (!out) {
        return AICAM_FALSE;
    }
    if (!s || !s[0] || strcmp(s, "app") == 0) {
        *out = FIRMWARE_APP;
        return AICAM_TRUE;
    }
    if (strcmp(s, "web") == 0) { *out = FIRMWARE_WEB; return AICAM_TRUE; }
    if (strcmp(s, "fsbl") == 0) { *out = FIRMWARE_FSBL; return AICAM_TRUE; }
    if (strcmp(s, "wifi") == 0) { *out = FIRMWARE_WIFI; return AICAM_TRUE; }
    if (strcmp(s, "ai") == 0 || strcmp(s, "ai_2") == 0) {
        *out = FIRMWARE_AI_2;
        return AICAM_TRUE;
    }
    if (strcmp(s, "ai_1") == 0 || strcmp(s, "ai_default") == 0) {
        *out = FIRMWARE_AI_1;
        return AICAM_TRUE;
    }
    return AICAM_FALSE;
}

static const char *remote_cmd_fw_type_str(FirmwareType t)
{
    switch (t) {
        case FIRMWARE_FSBL: return "fsbl";
        case FIRMWARE_APP:  return "app";
        case FIRMWARE_WEB:  return "web";
        case FIRMWARE_WIFI: return "wifi";
        case FIRMWARE_AI_1: return "ai_1";
        case FIRMWARE_AI_2: return "ai_2";
        default:            return "app";
    }
}

/* ==================== MQTT progress / ACK ==================== */

static aicam_result_t remote_cmd_publish_json_to(const char *topic_override, cJSON *obj)
{
    if (!obj) {
        return AICAM_ERROR_INVALID_PARAM;
    }
    char *s = cJSON_PrintUnformatted(obj);
    if (!s) {
        return AICAM_ERROR_NO_MEMORY;
    }
    mqtt_service_topic_config_t tc;
    const char *topic = (topic_override && topic_override[0]) ? topic_override : NULL;
    int qos = 1;
    aicam_result_t r = AICAM_ERROR;
    if (mqtt_service_get_topic_config(&tc) == AICAM_OK) {
        if (!topic && tc.data_report_topic[0]) {
            topic = tc.data_report_topic;
        }
        qos = tc.data_report_qos;
    }
    if (topic) {
        r = (mqtt_service_publish_string(topic, s, qos, 0) < 0) ? AICAM_ERROR : AICAM_OK;
    }
    buffer_free(s);
    return r;
}

static aicam_result_t remote_cmd_publish_json(cJSON *obj)
{
    return remote_cmd_publish_json_to(NULL, obj);
}

static void remote_cmd_publish_status_code(const remote_job_t *job, const char *phase,
                                           aicam_bool_t success, int http_code,
                                           const char *message, cJSON *extra)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return;
    }
    const char *cmd = (job && job->cmd_name[0]) ? job->cmd_name : "unknown";
    if (!job || !job->cmd_name[0]) {
        switch (job ? job->type : REMOTE_JOB_NONE) {
            case REMOTE_JOB_CONFIG_REPORT: cmd = "config_report"; break;
            case REMOTE_JOB_CONFIG_UPDATE: cmd = "config_update"; break;
            case REMOTE_JOB_OTA_UPDATE:
            case REMOTE_JOB_BOOT_REPORT:   cmd = "ota_update"; break;
            case REMOTE_JOB_REBOOT:        cmd = "reboot"; break;
            case REMOTE_JOB_CAPS_REPORT:   cmd = "caps_report"; break;
            case REMOTE_JOB_CAPTURE:       cmd = "capture"; break;
            default: break;
        }
    }
    cJSON_AddNumberToObject(o, "ver", 1);
    cJSON_AddStringToObject(o, "cmd", cmd);
    if (job && job->request_id[0]) {
        cJSON_AddStringToObject(o, "request_id", job->request_id);
    }
    if (phase) {
        cJSON_AddStringToObject(o, "phase", phase);
    }
    cJSON_AddBoolToObject(o, "success", success ? 1 : 0);
    cJSON_AddNumberToObject(o, "code", http_code);
    if (message) {
        cJSON_AddStringToObject(o, "message", message);
    }
    double ts = (double)rtc_get_timeStamp();
    cJSON_AddNumberToObject(o, "ts", ts);
    cJSON_AddNumberToObject(o, "timestamp", ts);
    if (extra) {
        cJSON_AddItemToObject(o, "data", cJSON_Duplicate(extra, 1));
        /* Mirror key flags to top-level for simpler cloud UI parsers. */
        cJSON *pct = cJSON_GetObjectItem(extra, "percent");
        if (cJSON_IsNumber(pct)) {
            cJSON_AddNumberToObject(o, "percent", pct->valuedouble);
        }
        cJSON *rr = cJSON_GetObjectItem(extra, "reboot_required");
        if (cJSON_IsBool(rr)) {
            cJSON_AddBoolToObject(o, "reboot_required", cJSON_IsTrue(rr) ? 1 : 0);
        }
        cJSON *rb = cJSON_GetObjectItem(extra, "rebooting");
        if (cJSON_IsBool(rb)) {
            cJSON_AddBoolToObject(o, "rebooting", cJSON_IsTrue(rb) ? 1 : 0);
        }
        cJSON *def = cJSON_GetObjectItem(extra, "deferred_to_next_wake");
        if (cJSON_IsBool(def)) {
            cJSON_AddBoolToObject(o, "deferred_to_next_wake", cJSON_IsTrue(def) ? 1 : 0);
        }
    }
    remote_cmd_publish_json_to(job ? job->response_topic : NULL, o);
    cJSON_Delete(o);
}

static void remote_cmd_publish_status(const remote_job_t *job, const char *phase,
                                     aicam_bool_t success, const char *message,
                                     cJSON *extra)
{
    remote_cmd_publish_status_code(job, phase, success, success ? 200 : 500, message, extra);
}

static void remote_cmd_publish_ota_progress(const remote_job_t *job,
                                           const char *phase,
                                           uint32_t written,
                                           uint32_t total,
                                           uint32_t *last_reported_pct,
                                           uint32_t *last_reported_ms)
{
    if (!job || !last_reported_pct || !last_reported_ms || total == 0) {
        return;
    }
    uint32_t pct = (uint32_t)((written * 100ull) / total);
    if (pct > 100u) {
        pct = 100u;
    }
    uint32_t now_ms = (uint32_t)rtc_get_uptime_ms();
    aicam_bool_t is_final = (written >= total || pct >= 100u) ? AICAM_TRUE : AICAM_FALSE;
    if (is_final) {
        if (*last_reported_pct >= 100u) {
            return;
        }
        pct = 100u;
    } else {
        uint32_t elapsed = now_ms - *last_reported_ms;
        if (elapsed < REMOTE_CMD_OTA_PROGRESS_MIN_MS) {
            return;
        }
        if (pct < (*last_reported_pct + REMOTE_CMD_OTA_PROGRESS_STEP) &&
            !(pct > *last_reported_pct && elapsed >= REMOTE_CMD_OTA_PROGRESS_MAX_MS)) {
            return;
        }
    }
    *last_reported_pct = pct;
    *last_reported_ms = now_ms;

    cJSON *extra = cJSON_CreateObject();
    if (!extra) {
        return;
    }
    cJSON_AddNumberToObject(extra, "percent", pct);
    cJSON_AddNumberToObject(extra, "bytes", written);
    cJSON_AddNumberToObject(extra, "total", total);
    remote_cmd_publish_status(job, phase ? phase : "writing", AICAM_TRUE,
                              "OTA progress", extra);
    cJSON_Delete(extra);
}

/* Same bit-reflected poly as web stream OTA (api_ota_module.c). */
static uint32_t remote_cmd_crc32_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

static aicam_bool_t remote_cmd_clear_control_retain(void);
static void remote_cmd_drain_mqtt_outbox(uint32_t timeout_ms);

static aicam_bool_t remote_cmd_is_lp_essential_wake(void)
{
    power_mode_t power = system_service_get_current_power_mode();
    wakeup_source_type_t wake = system_service_get_wakeup_source_type();
    return ((power == POWER_MODE_LOW_POWER) &&
            (system_service_requires_only_essential_services(wake) ||
             system_service_requires_time_optimized_mode(wake)))
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_is_lp_fast_wake(void)
{
    power_mode_t power = system_service_get_current_power_mode();
    wakeup_source_type_t wake = system_service_get_wakeup_source_type();
    return ((power == POWER_MODE_LOW_POWER) &&
            system_service_requires_time_optimized_mode(wake))
               ? AICAM_TRUE : AICAM_FALSE;
}

/** Stop AI then camera before flash erase/program (reduce concurrent NOR
 * traffic while writing). Keep MQTT up so cloud can receive writing progress —
 * unlike web OTA which stops MQTT. */
static void remote_cmd_ota_quiesce_for_flash(void)
{
    g_rc.ota_stopped_ai = AICAM_FALSE;
    g_rc.ota_stopped_camera = AICAM_FALSE;

    if (ai_pipeline_is_running()) {
        (void)ai_pipeline_stop();
        g_rc.ota_stopped_ai = AICAM_TRUE;
        LOG_SVC_INFO("remote_cmd OTA: AI pipeline stopped");
    }
    if (system_service_capture_in_progress()) {
        uint32_t wait_start = osKernelGetTickCount();
        while (system_service_capture_in_progress() &&
               (osKernelGetTickCount() - wait_start) < 30000u) {
            osDelay(500);
        }
    }
    /* Match Web OTA: only stop & mark restore-needed if camera was enabled. */
    {
        camera_config_t cam_cfg;
        aicam_bool_t cam_was_enabled =
            (device_service_camera_get_config(&cam_cfg) == AICAM_OK && cam_cfg.enabled);
        if (cam_was_enabled && device_service_camera_stop() == AICAM_OK) {
            g_rc.ota_stopped_camera = AICAM_TRUE;
            LOG_SVC_INFO("remote_cmd OTA: camera stopped");
        }
    }
}

static void remote_cmd_ota_restore_after_flash(void)
{
    /* LP fast-wake (RTC/PIR/short-press): capture stack is not needed for the
     * rest of this wake — do not bring camera/AI back just to tear them down
     * again at sleep. Full-speed / LP config-mode restores what we stopped. */
    if (remote_cmd_is_lp_fast_wake()) {
        g_rc.ota_stopped_camera = AICAM_FALSE;
        g_rc.ota_stopped_ai = AICAM_FALSE;
        LOG_SVC_INFO("remote_cmd OTA: skip camera/AI restore on LP fast-wake");
        return;
    }
    if (g_rc.ota_stopped_camera) {
        (void)device_service_camera_start();
        g_rc.ota_stopped_camera = AICAM_FALSE;
        LOG_SVC_INFO("remote_cmd OTA: camera restored");
    }
    if (g_rc.ota_stopped_ai) {
        if (g_rc.ota_ai_flash_touched) {
            LOG_SVC_WARN("remote_cmd OTA: skip AI pipeline restart (AI flash was erased)");
        } else {
            (void)ai_pipeline_start();
            LOG_SVC_INFO("remote_cmd OTA: AI pipeline restored");
        }
        g_rc.ota_stopped_ai = AICAM_FALSE;
    }
}

/** Reboot only after the remote_cmd queue is empty so sibling jobs can finish
 * and publish. Blocks further submits so the drain cannot be extended forever. */
static void remote_cmd_request_reboot_after_drain_delay(uint32_t delay_ms)
{
    g_rc.reboot_delay_ms = (delay_ms >= 1500u) ? delay_ms : REMOTE_CMD_OTA_REBOOT_DELAY_MS;
    g_rc.reboot_pending = AICAM_TRUE;
    g_rc.submit_blocked = AICAM_TRUE;
    LOG_SVC_INFO("remote_cmd: reboot armed (delay=%u ms); drain queue then reset",
                 (unsigned)g_rc.reboot_delay_ms);
}

static void remote_cmd_request_reboot_after_drain(void)
{
    remote_cmd_request_reboot_after_drain_delay(REMOTE_CMD_OTA_REBOOT_DELAY_MS);
}

static void remote_cmd_maybe_reboot_after_drain(void)
{
    uint32_t queued = 0;

    if (!g_rc.reboot_pending) {
        return;
    }
    if (g_rc.queue) {
        queued = (uint32_t)osMessageQueueGetCount(g_rc.queue);
    }
    if (g_rc.pending_jobs > 0 || queued > 0) {
        LOG_SVC_INFO("remote_cmd: reboot wait (pending=%ld queued=%u)",
                     (long)g_rc.pending_jobs, queued);
        return;
    }

    /* CT-Remote/1 §5.1: clear broker retain before reset ONLY if a retained
     * command was actually received (avoids extra publish for retain=0 commands). */
    if (g_rc.retain_dirty) {
        uint32_t gen = g_rc.retain_gen;
        if (remote_cmd_clear_control_retain()) {
            uint32_t primask = __get_PRIMASK();
            __disable_irq();
            if (g_rc.retain_gen == gen) {
                g_rc.retain_dirty = AICAM_FALSE;
            }
            if (!primask) {
                __enable_irq();
            }
        }
    }
    remote_cmd_drain_mqtt_outbox(2000u);
    osDelay(g_rc.reboot_delay_ms ? g_rc.reboot_delay_ms : REMOTE_CMD_OTA_REBOOT_DELAY_MS);
#if ENABLE_U0_MODULE
    u0_module_clear_wakeup_flag();
    u0_module_reset_chip_n6();
#endif
    HAL_NVIC_SystemReset();
}

/** Read back payload from NOR and verify CRC before switching boot slot.
 * Defense-in-depth after the fixed-size 4K write path; root cause of prior
 * IWDG/A/B rollback was non-fixed write sizes, not MQTT/XSPI page corruption. */
static aicam_result_t remote_cmd_ota_verify_flash_crc(uint32_t base_offset,
                                                      aicam_bool_t header_in_flash,
                                                      uint32_t payload_size,
                                                      uint32_t expect_crc)
{
    uint8_t *buf = (uint8_t *)buffer_calloc(1, 1024);
    if (!buf) {
        return AICAM_ERROR_NO_MEMORY;
    }
    uint32_t off = base_offset + (header_in_flash ? (uint32_t)sizeof(ota_header_t) : 0);
    uint32_t remain = payload_size;
    uint32_t crc = 0xFFFFFFFFu;
    while (remain > 0) {
        uint32_t n = (remain > 1024u) ? 1024u : remain;
        if (storage_flash_read(off, buf, n) != 0) {
            buffer_free(buf);
            LOG_SVC_ERROR("remote_cmd OTA flash readback failed at off=0x%x", off);
            return AICAM_ERROR;
        }
        crc = remote_cmd_crc32_update(crc, buf, n);
        off += n;
        remain -= n;
    }
    buffer_free(buf);
    crc ^= 0xFFFFFFFFu;
    if (crc != expect_crc) {
        LOG_SVC_ERROR("remote_cmd OTA flash CRC mismatch: read=0x%08X expect=0x%08X",
                      crc, expect_crc);
        return AICAM_ERROR_CHECKSUM;
    }
    LOG_SVC_INFO("remote_cmd OTA flash readback CRC OK: 0x%08X (%u bytes)",
                 crc, payload_size);
    return AICAM_OK;
}

/** Flush write helper: same 4KB buffered writes as web stream OTA. */
static int remote_cmd_ota_flash_write(upgrade_handle_t *handle,
                                      const uint8_t *data, size_t len,
                                      uint8_t *page_buf, size_t *page_pos)
{
    size_t remaining = len;
    const uint8_t *p = data;
    while (remaining > 0) {
        size_t space = REMOTE_OTA_WRITE_BUF_SIZE - *page_pos;
        size_t chunk = (remaining < space) ? remaining : space;
        memcpy(page_buf + *page_pos, p, chunk);
        *page_pos += chunk;
        p += chunk;
        remaining -= chunk;
        if (*page_pos == REMOTE_OTA_WRITE_BUF_SIZE) {
            if (ota_upgrade_write_chunk(handle, page_buf,
                                        REMOTE_OTA_WRITE_BUF_SIZE) != 0) {
                return -1;
            }
            *page_pos = 0;
        }
    }
    return 0;
}

static int remote_cmd_ota_flash_flush(upgrade_handle_t *handle,
                                      uint8_t *page_buf, size_t *page_pos)
{
    if (*page_pos == 0) {
        return 0;
    }
    if (ota_upgrade_write_chunk(handle, page_buf, *page_pos) != 0) {
        return -1;
    }
    *page_pos = 0;
    return 0;
}

static aicam_bool_t remote_cmd_clear_control_retain(void)
{
    mqtt_service_topic_config_t tc;
    if (!mqtt_service_is_connected() ||
        mqtt_service_get_topic_config(&tc) != AICAM_OK ||
        !tc.data_receive_topic[0]) {
        return AICAM_FALSE;
    }
    /* Empty retain payload clears the retained control command on the broker. */
    int rc = mqtt_service_publish(tc.data_receive_topic, (const uint8_t *)"", 0,
                                  tc.data_receive_qos, 1);
    return (rc >= 0) ? AICAM_TRUE : AICAM_FALSE;
}

static void remote_cmd_drain_mqtt_outbox(uint32_t timeout_ms)
{
    uint32_t t0 = (uint32_t)rtc_get_uptime_ms();
    while (mqtt_service_is_connected() && mqtt_service_get_outbox_size() > 0) {
        if (((uint32_t)rtc_get_uptime_ms() - t0) >= timeout_ms) {
            LOG_SVC_WARN("remote_cmd: MQTT outbox drain timeout (remaining=%d)",
                         mqtt_service_get_outbox_size());
            break;
        }
        osDelay(25);
    }
    /* Brief settle window for QoS 0 / offloaded socket TX flush before power cut. */
    if (mqtt_service_is_connected()) {
        osDelay(50);
    }
}

/** Clear retained control ONLY when a RETAIN==1 command was received and no
 *  other remote_cmd jobs remain (CT-Remote/1 §5.1). */
static void remote_cmd_clear_control_retain_if_idle(void)
{
    if (!g_rc.retain_dirty) {
        return;
    }
    uint32_t queued = 0;
    if (g_rc.queue) {
        queued = (uint32_t)osMessageQueueGetCount(g_rc.queue);
    }
    /* pending_jobs includes the job currently finishing; wait until only us. */
    if (queued == 0 && g_rc.pending_jobs <= 1) {
        uint32_t gen = g_rc.retain_gen;
        if (remote_cmd_clear_control_retain()) {
            uint32_t primask = __get_PRIMASK();
            __disable_irq();
            if (g_rc.retain_gen == gen) {
                g_rc.retain_dirty = AICAM_FALSE;
            }
            if (!primask) {
                __enable_irq();
            }
        }
    } else {
        LOG_SVC_INFO("remote_cmd: skip retain clear (%u queued, pending=%ld)",
                     queued, (long)g_rc.pending_jobs);
    }
}

static void remote_cmd_job_begin(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    g_rc.pending_jobs++;
    if (!primask) {
        __enable_irq();
    }
}

static void remote_cmd_job_end(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (g_rc.pending_jobs > 0) {
        g_rc.pending_jobs--;
    }
    if (!primask) {
        __enable_irq();
    }
}

static aicam_bool_t remote_cmd_ota_is_retryable(aicam_result_t r)
{
    /* Only pre-erase transport failures. Post-erase errors must not retry
     * (would call upgrade_begin / erase again). */
    return (r == AICAM_ERROR_NETWORK) ? AICAM_TRUE : AICAM_FALSE;
}

/* ==================== Job runners ==================== */

static void remote_cmd_free_job(remote_job_t *job)
{
    if (!job) {
        return;
    }
    if (job->owned_payload) {
        buffer_free(job->owned_payload);
        job->owned_payload = NULL;
    }
    buffer_free(job);
}

static cJSON *remote_cmd_build_capabilities_json(void)
{
    cJSON *caps = cJSON_CreateObject();
    if (!caps) {
        return NULL;
    }
    char fw[64] = {0};
    (void)core_system_get_version(fw, sizeof(fw));
    power_mode_t pwr = system_service_get_current_power_mode();
    const char *conn = (pwr == POWER_MODE_LOW_POWER) ? "sleep_wakeup" : "always_online";

    cJSON_AddStringToObject(caps, "model", "NE302");
    cJSON_AddStringToObject(caps, "fw", fw[0] ? fw : "unknown");
    cJSON_AddStringToObject(caps, "connectivity", conn);

    static const char *const k_cmds[] = {
        "caps_report", "capture", "sleep", "task_completed",
        "config_get", "config_report", "config_set", "config_update",
        "ota_update", "reboot", "restart"
    };
    cJSON *cmds = cJSON_CreateArray();
    for (size_t i = 0; i < sizeof(k_cmds) / sizeof(k_cmds[0]); i++) {
        cJSON_AddItemToArray(cmds, cJSON_CreateString(k_cmds[i]));
    }
    cJSON_AddItemToObject(caps, "commands", cmds);

    static const char *const k_ota[] = {"app", "web", "fsbl", "wifi", "ai_1", "ai_2"};
    cJSON *ota = cJSON_CreateArray();
    for (size_t i = 0; i < sizeof(k_ota) / sizeof(k_ota[0]); i++) {
        cJSON_AddItemToArray(ota, cJSON_CreateString(k_ota[i]));
    }
    cJSON_AddItemToObject(caps, "ota_types", ota);

    cJSON_AddStringToObject(caps, "config_schema", "ne301-full-v1");

    static const char *const k_secs[] = {
        "log_config", "ai_debug", "power_mode_config", "device_info",
        "device_service", "usb_config", "network_service", "mqtt_service",
        "work_mode_config", "webhook_config", "capture_upload_config",
        "video_stream_config", "auth_mgr", "sys_clk_profile"
    };
    cJSON *secs = cJSON_CreateArray();
    for (size_t i = 0; i < sizeof(k_secs) / sizeof(k_secs[0]); i++) {
        cJSON_AddItemToArray(secs, cJSON_CreateString(k_secs[i]));
    }
    cJSON_AddItemToObject(caps, "config_sections", secs);

    static const char *const k_feats[] = {"ttl", "section_config", "chunked_uplink", "presence"};
    cJSON *feats = cJSON_CreateArray();
    for (size_t i = 0; i < sizeof(k_feats) / sizeof(k_feats[0]); i++) {
        cJSON_AddItemToArray(feats, cJSON_CreateString(k_feats[i]));
    }
    cJSON_AddItemToObject(caps, "features", feats);
    return caps;
}

static aicam_result_t remote_cmd_publish_presence_state(const char *state, const char *connectivity,
                                                        aicam_bool_t include_caps)
{
    if (!mqtt_service_is_connected()) {
        return AICAM_ERROR_INVALID_STATE;
    }
    char state_topic[MAX_TOPIC_LENGTH] = {0};
    if (mqtt_service_get_state_topic(state_topic, sizeof(state_topic)) != AICAM_OK) {
        return AICAM_ERROR;
    }

    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return AICAM_ERROR_NO_MEMORY;
    }
    char fw[64] = {0};
    (void)core_system_get_version(fw, sizeof(fw));
    mqtt_service_config_t mcfg;
    uint32_t keepalive_s = 180;
    if (json_config_get_mqtt_service_config(&mcfg) == AICAM_OK && mcfg.base_config.keepalive > 0) {
        keepalive_s = mcfg.base_config.keepalive;
    }

    cJSON_AddNumberToObject(o, "ver", 1);
    cJSON_AddStringToObject(o, "state", state ? state : "online");
    cJSON_AddStringToObject(o, "connectivity", connectivity ? connectivity : "always_online");
    cJSON_AddNumberToObject(o, "keepalive_s", (double)keepalive_s);
    cJSON_AddStringToObject(o, "model", "NE302");
    cJSON_AddStringToObject(o, "fw", fw[0] ? fw : "unknown");
    double ts = (double)rtc_get_timeStamp();
    cJSON_AddNumberToObject(o, "ts", ts);
    if (include_caps) {
        cJSON *caps = remote_cmd_build_capabilities_json();
        if (caps) {
            cJSON_AddItemToObject(o, "caps", caps);
        }
    }

    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!s) {
        return AICAM_ERROR_NO_MEMORY;
    }
    int pr = mqtt_service_publish_string(state_topic, s, 1, 1);
    buffer_free(s);
    if (pr < 0) {
        LOG_SVC_WARN("CT-Remote/1 presence publish failed (%d) on %s", pr, state_topic);
        return AICAM_ERROR;
    }
    LOG_SVC_INFO("CT-Remote/1 presence published: state=%s conn=%s topic=%s",
                 state ? state : "online", connectivity ? connectivity : "always_online",
                 state_topic);
    return AICAM_OK;
}

static aicam_result_t remote_cmd_do_caps_report(remote_job_t *job)
{
    cJSON *caps = remote_cmd_build_capabilities_json();
    if (!caps) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 500, "oom", NULL);
        return AICAM_ERROR_NO_MEMORY;
    }
    remote_cmd_clear_control_retain_if_idle();
    remote_cmd_publish_status_code(job, "done", AICAM_TRUE, 200, "Capabilities reported", caps);
    cJSON_Delete(caps);
    return AICAM_OK;
}

static aicam_result_t remote_cmd_do_presence_birth(remote_job_t *job)
{
    (void)job;
    /* Only emit Birth when in always_online mode (never on LP deep-sleep wakes). */
    if (!g_rc.enable || remote_cmd_is_lp_essential_wake() ||
        system_service_get_current_power_mode() == POWER_MODE_LOW_POWER) {
        return AICAM_OK;
    }
    return remote_cmd_publish_presence_state("online", "always_online", AICAM_TRUE);
}

static aicam_bool_t remote_cmd_section_requested(const char *csv, const char *key)
{
    if (!csv || !csv[0] || !key || !key[0]) {
        return AICAM_TRUE;
    }
    size_t klen = strlen(key);
    const char *p = csv;
    while (*p) {
        while (*p == ' ' || *p == ',') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && end[-1] == ' ') end--;
        if ((size_t)(end - start) == klen && strncmp(start, key, klen) == 0) {
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

static aicam_result_t remote_cmd_do_config_report(remote_job_t *job)
{
    /* ~8.5KB struct — keep off the 16KB task stack. */
    aicam_global_config_t *cfg = (aicam_global_config_t *)buffer_calloc(1, sizeof(*cfg));
    if (!cfg) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "oom", NULL);
        return AICAM_ERROR_NO_MEMORY;
    }

    aicam_result_t r = json_config_get_config(cfg);
    if (r != AICAM_OK) {
        buffer_free(cfg);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "get_config failed", NULL);
        return r;
    }

    char *buf = buffer_calloc(1, JSON_CONFIG_MAX_BUFFER_SIZE);
    if (!buf) {
        buffer_free(cfg);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "oom", NULL);
        return AICAM_ERROR_NO_MEMORY;
    }
    r = json_config_serialize_to_string(cfg, buf, JSON_CONFIG_MAX_BUFFER_SIZE);
    buffer_free(cfg);
    cfg = NULL;
    if (r != AICAM_OK) {
        buffer_free(buf);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "serialize failed", NULL);
        return r;
    }

    cJSON *config_obj = cJSON_Parse(buf);
    buffer_free(buf);
    if (!config_obj) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "parse serialized config failed", NULL);
        return AICAM_ERROR;
    }

    /* Match Web export: attach sys_clk_profile when explicitly set (1..4). */
    {
        sys_clk_config_t sysclk_cfg = {0};
        if (fsbl_app_read_sys_clk_config(&sysclk_cfg) == 0 &&
            sysclk_cfg.sys_clk_profile >= FSBL_APP_SYSCLK_PROFILE_HSE_200MHZ &&
            sysclk_cfg.sys_clk_profile <= FSBL_APP_SYSCLK_PROFILE_HSE_800MHZ) {
            cJSON_AddNumberToObject(config_obj, "sys_clk_profile",
                                    (double)sysclk_cfg.sys_clk_profile);
        }
    }

    /* CT-Remote/1 §7.5: optional section filtering for narrowband / partial reads */
    aicam_bool_t is_partial = (job->sections_csv[0] != '\0') ? AICAM_TRUE : AICAM_FALSE;
    if (is_partial) {
        cJSON *filtered = cJSON_CreateObject();
        if (!filtered) {
            cJSON_Delete(config_obj);
            remote_cmd_clear_control_retain_if_idle();
            remote_cmd_publish_status(job, "failed", AICAM_FALSE, "oom", NULL);
            return AICAM_ERROR_NO_MEMORY;
        }
        cJSON *child = config_obj->child;
        while (child) {
            cJSON *next = child->next;
            if (child->string && remote_cmd_section_requested(job->sections_csv, child->string)) {
                cJSON *detached = cJSON_DetachItemViaPointer(config_obj, child);
                if (detached) {
                    cJSON_AddItemToObject(filtered, detached->string, detached);
                }
            }
            child = next;
        }
        cJSON_Delete(config_obj);
        config_obj = filtered;
    }

    cJSON *wrap = cJSON_CreateObject();
    if (!wrap) {
        cJSON_Delete(config_obj);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "oom", NULL);
        return AICAM_ERROR_NO_MEMORY;
    }
    cJSON_AddNumberToObject(wrap, "ver", 1);
    cJSON_AddStringToObject(wrap, "cmd", job->cmd_name[0] ? job->cmd_name : "config_report");
    if (job->request_id[0]) {
        cJSON_AddStringToObject(wrap, "request_id", job->request_id);
    }
    cJSON_AddStringToObject(wrap, "phase", "done");
    cJSON_AddBoolToObject(wrap, "success", 1);
    cJSON_AddNumberToObject(wrap, "code", 200);
    cJSON_AddStringToObject(wrap, "export_version", "1.0");
    cJSON_AddStringToObject(wrap, "config_schema", "ne301-full-v1");
    cJSON_AddBoolToObject(wrap, "partial", is_partial ? 1 : 0);
    double ts = (double)rtc_get_timeStamp();
    cJSON_AddNumberToObject(wrap, "ts", ts);
    cJSON_AddNumberToObject(wrap, "timestamp", ts);
    cJSON_AddItemToObject(wrap, "config", config_obj);

    if (mqtt_service_is_connected()) {
        remote_cmd_clear_control_retain_if_idle();
    }
    aicam_result_t pub = remote_cmd_publish_json_to(job->response_topic, wrap);
    cJSON_Delete(wrap);
    if (pub != AICAM_OK) {
        LOG_SVC_WARN("remote_cmd config_report publish failed (%d)", (int)pub);
        return pub;
    }
    return AICAM_OK;
}

static void remote_cmd_add_unique_str(cJSON *arr, const char *val)
{
    if (!arr || !val || !val[0]) {
        return;
    }
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, val) == 0) {
            return;
        }
    }
    cJSON_AddItemToArray(arr, cJSON_CreateString(val));
}

static aicam_bool_t remote_cmd_mqtt_base_changed(const mqtt_base_config_t *a,
                                                 const mqtt_base_config_t *b)
{
    return (a->protocol_ver != b->protocol_ver ||
            strcmp(a->hostname, b->hostname) != 0 ||
            a->port != b->port ||
            strcmp(a->client_id, b->client_id) != 0 ||
            a->clean_session != b->clean_session ||
            a->keepalive != b->keepalive ||
            strcmp(a->username, b->username) != 0 ||
            strcmp(a->password, b->password) != 0 ||
            strcmp(a->ca_cert_path, b->ca_cert_path) != 0 ||
            a->ca_cert_len != b->ca_cert_len ||
            strcmp(a->client_cert_path, b->client_cert_path) != 0 ||
            a->client_cert_len != b->client_cert_len ||
            strcmp(a->client_key_path, b->client_key_path) != 0 ||
            a->client_key_len != b->client_key_len ||
            a->verify_hostname != b->verify_hostname ||
            strcmp(a->lwt_topic, b->lwt_topic) != 0 ||
            strcmp(a->lwt_message, b->lwt_message) != 0 ||
            a->lwt_msg_len != b->lwt_msg_len ||
            a->lwt_qos != b->lwt_qos ||
            a->lwt_retain != b->lwt_retain ||
            a->task_priority != b->task_priority ||
            a->task_stack_size != b->task_stack_size ||
            a->disable_auto_reconnect != b->disable_auto_reconnect ||
            a->outbox_limit != b->outbox_limit ||
            a->outbox_resend_interval_ms != b->outbox_resend_interval_ms ||
            a->outbox_expired_timeout_ms != b->outbox_expired_timeout_ms ||
            a->reconnect_interval_ms != b->reconnect_interval_ms ||
            a->timeout_ms != b->timeout_ms ||
            a->buffer_size != b->buffer_size ||
            a->tx_buf_size != b->tx_buf_size ||
            a->rx_buf_size != b->rx_buf_size)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_usb_changed(const usb_config_t *a, const usb_config_t *b)
{
    return (a->device_enable != b->device_enable ||
            a->follow_ap != b->follow_ap ||
            strcmp(a->ip, b->ip) != 0 ||
            strcmp(a->netmask, b->netmask) != 0)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_webhook_changed(const webhook_config_t *a,
                                               const webhook_config_t *b)
{
    return (a->enable != b->enable ||
            strcmp(a->url, b->url) != 0 ||
            strcmp(a->auth_type, b->auth_type) != 0 ||
            strcmp(a->secret, b->secret) != 0)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_auth_changed(const auth_mgr_config_t *a,
                                            const auth_mgr_config_t *b)
{
    return (a->session_timeout_ms != b->session_timeout_ms ||
            a->enable_session_timeout != b->enable_session_timeout ||
            strcmp(a->admin_password, b->admin_password) != 0)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_ntp_changed(const ntp_config_persist_t *a,
                                           const ntp_config_persist_t *b)
{
    if (a->enable != b->enable || a->server_count != b->server_count) {
        return AICAM_TRUE;
    }
    uint8_t cnt = a->server_count;
    if (cnt > NTP_SERVER_MAX_COUNT) {
        cnt = NTP_SERVER_MAX_COUNT;
    }
    for (uint8_t i = 0; i < cnt; i++) {
        if (strcmp(a->servers[i], b->servers[i]) != 0) {
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

static aicam_bool_t remote_cmd_cellular_changed(const cellular_config_persist_t *a,
                                                const cellular_config_persist_t *b)
{
    return (strcmp(a->apn, b->apn) != 0 ||
            strcmp(a->username, b->username) != 0 ||
            strcmp(a->password, b->password) != 0 ||
            strcmp(a->pin_code, b->pin_code) != 0 ||
            a->authentication != b->authentication ||
            a->enable_roaming != b->enable_roaming ||
            a->operator != b->operator ||
            strcmp(a->plmn, b->plmn) != 0)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_poe_changed(const poe_config_persist_t *a,
                                           const poe_config_persist_t *b)
{
    return (a->ip_mode != b->ip_mode ||
            memcmp(a->ip_addr, b->ip_addr, sizeof(a->ip_addr)) != 0 ||
            memcmp(a->netmask, b->netmask, sizeof(a->netmask)) != 0 ||
            memcmp(a->gateway, b->gateway, sizeof(a->gateway)) != 0 ||
            memcmp(a->dns_primary, b->dns_primary, sizeof(a->dns_primary)) != 0 ||
            memcmp(a->dns_secondary, b->dns_secondary, sizeof(a->dns_secondary)) != 0 ||
            strcmp(a->hostname, b->hostname) != 0 ||
            a->dhcp_timeout_ms != b->dhcp_timeout_ms ||
            a->dhcp_retry_count != b->dhcp_retry_count ||
            a->dhcp_retry_interval_ms != b->dhcp_retry_interval_ms ||
            a->power_recovery_delay_ms != b->power_recovery_delay_ms ||
            a->auto_reconnect != b->auto_reconnect ||
            a->persist_last_ip != b->persist_last_ip ||
            a->validate_gateway != b->validate_gateway ||
            a->detect_ip_conflict != b->detect_ip_conflict)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_capture_upload_changed(const capture_upload_config_t *a,
                                                      const capture_upload_config_t *b)
{
    if (a->version != b->version ||
        a->mode != b->mode ||
        a->storage != b->storage ||
        a->policy != b->policy ||
        a->upload_protocol != b->upload_protocol ||
        a->retry_enable != b->retry_enable ||
        a->retry_max_attempts != b->retry_max_attempts ||
        a->batch_count != b->batch_count ||
        a->schedule_node_count != b->schedule_node_count ||
        a->keep_sent_hours != b->keep_sent_hours ||
        a->max_pending_records != b->max_pending_records ||
        a->flash_max_records != b->flash_max_records ||
        a->upload_comm_type != b->upload_comm_type ||
        a->ai_filter_enable != b->ai_filter_enable ||
        a->ai_filter_threshold != b->ai_filter_threshold ||
        strcmp(a->ai_filter_labels, b->ai_filter_labels) != 0) {
        return AICAM_TRUE;
    }
    uint8_t n = a->schedule_node_count;
    if (n > CAPTURE_SCHEDULE_MAX_NODES) {
        n = CAPTURE_SCHEDULE_MAX_NODES;
    }
    for (uint8_t i = 0; i < n; i++) {
        if (a->schedule_minutes[i] != b->schedule_minutes[i]) {
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

static aicam_bool_t remote_cmd_isp_changed(const isp_config_t *a, const isp_config_t *b)
{
    if (a->valid != b->valid ||
        a->stat_removal_enable != b->stat_removal_enable ||
        a->stat_removal_head_lines != b->stat_removal_head_lines ||
        a->stat_removal_valid_lines != b->stat_removal_valid_lines ||
        a->demosaic_enable != b->demosaic_enable ||
        a->demosaic_type != b->demosaic_type ||
        a->demosaic_peak != b->demosaic_peak ||
        a->demosaic_line_v != b->demosaic_line_v ||
        a->demosaic_line_h != b->demosaic_line_h ||
        a->demosaic_edge != b->demosaic_edge ||
        a->contrast_enable != b->contrast_enable ||
        memcmp(a->contrast_lut, b->contrast_lut, sizeof(a->contrast_lut)) != 0 ||
        a->stat_area_x != b->stat_area_x ||
        a->stat_area_y != b->stat_area_y ||
        a->stat_area_width != b->stat_area_width ||
        a->stat_area_height != b->stat_area_height ||
        a->sensor_gain != b->sensor_gain ||
        a->sensor_exposure != b->sensor_exposure ||
        a->bad_pixel_algo_enable != b->bad_pixel_algo_enable ||
        a->bad_pixel_algo_threshold != b->bad_pixel_algo_threshold ||
        a->bad_pixel_enable != b->bad_pixel_enable ||
        a->bad_pixel_strength != b->bad_pixel_strength ||
        a->black_level_enable != b->black_level_enable ||
        a->black_level_r != b->black_level_r ||
        a->black_level_g != b->black_level_g ||
        a->black_level_b != b->black_level_b ||
        a->aec_enable != b->aec_enable ||
        a->aec_exposure_compensation != b->aec_exposure_compensation ||
        a->aec_anti_flicker_freq != b->aec_anti_flicker_freq ||
        a->awb_enable != b->awb_enable ||
        memcmp(a->awb_ref_color_temp, b->awb_ref_color_temp, sizeof(a->awb_ref_color_temp)) != 0 ||
        memcmp(a->awb_gain_r, b->awb_gain_r, sizeof(a->awb_gain_r)) != 0 ||
        memcmp(a->awb_gain_g, b->awb_gain_g, sizeof(a->awb_gain_g)) != 0 ||
        memcmp(a->awb_gain_b, b->awb_gain_b, sizeof(a->awb_gain_b)) != 0 ||
        memcmp(a->awb_ccm, b->awb_ccm, sizeof(a->awb_ccm)) != 0 ||
        memcmp(a->awb_ref_rgb, b->awb_ref_rgb, sizeof(a->awb_ref_rgb)) != 0 ||
        a->isp_gain_enable != b->isp_gain_enable ||
        a->isp_gain_r != b->isp_gain_r ||
        a->isp_gain_g != b->isp_gain_g ||
        a->isp_gain_b != b->isp_gain_b ||
        a->color_conv_enable != b->color_conv_enable ||
        memcmp(a->color_conv_matrix, b->color_conv_matrix, sizeof(a->color_conv_matrix)) != 0 ||
        a->gamma_enable != b->gamma_enable ||
        a->sensor_delay != b->sensor_delay ||
        a->lux_hl_ref != b->lux_hl_ref ||
        a->lux_hl_expo1 != b->lux_hl_expo1 ||
        a->lux_hl_lum1 != b->lux_hl_lum1 ||
        a->lux_hl_expo2 != b->lux_hl_expo2 ||
        a->lux_hl_lum2 != b->lux_hl_lum2 ||
        a->lux_ll_ref != b->lux_ll_ref ||
        a->lux_ll_expo1 != b->lux_ll_expo1 ||
        a->lux_ll_lum1 != b->lux_ll_lum1 ||
        a->lux_ll_expo2 != b->lux_ll_expo2 ||
        a->lux_ll_lum2 != b->lux_ll_lum2 ||
        a->lux_calib_factor != b->lux_calib_factor) {
        return AICAM_TRUE;
    }
    for (int i = 0; i < ISP_AWB_PROFILES_MAX; i++) {
        if (strcmp(a->awb_label[i], b->awb_label[i]) != 0) {
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

static aicam_bool_t remote_cmd_pir_changed(const pir_trigger_config_t *a,
                                           const pir_trigger_config_t *b)
{
    return (a->enable != b->enable ||
            a->pin_number != b->pin_number ||
            a->trigger_type != b->trigger_type ||
            a->device_type != b->device_type ||
            a->sensitivity_level != b->sensitivity_level ||
            a->ignore_time_s != b->ignore_time_s ||
            a->pulse_count != b->pulse_count ||
            a->window_time_s != b->window_time_s ||
            a->disable_in_preview != b->disable_in_preview)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_timer_changed(const timer_trigger_config_t *a,
                                             const timer_trigger_config_t *b)
{
    return (a->enable != b->enable ||
            a->capture_mode != b->capture_mode ||
            a->interval_sec != b->interval_sec ||
            a->time_node_count != b->time_node_count ||
            memcmp(a->time_node, b->time_node, sizeof(a->time_node)) != 0 ||
            memcmp(a->weekdays, b->weekdays, sizeof(a->weekdays)) != 0 ||
            a->interval_mode != b->interval_mode ||
            a->start_time != b->start_time ||
            a->end_time != b->end_time ||
            a->anchor_time != b->anchor_time)
               ? AICAM_TRUE : AICAM_FALSE;
}

static aicam_bool_t remote_cmd_work_core_changed(const work_mode_config_t *a,
                                                 const work_mode_config_t *b)
{
    if (a->work_mode != b->work_mode ||
        a->image_mode.enable != b->image_mode.enable ||
        a->remote_trigger.enable != b->remote_trigger.enable ||
        remote_cmd_timer_changed(&a->timer_trigger, &b->timer_trigger) ||
        remote_cmd_pir_changed(&a->pir_trigger, &b->pir_trigger)) {
        return AICAM_TRUE;
    }
    for (int i = 0; i < IO_TRIGGER_MAX; i++) {
        if (a->io_trigger[i].pin_number != b->io_trigger[i].pin_number ||
            a->io_trigger[i].enable != b->io_trigger[i].enable ||
            a->io_trigger[i].input_enable != b->io_trigger[i].input_enable ||
            a->io_trigger[i].output_enable != b->io_trigger[i].output_enable ||
            a->io_trigger[i].input_trigger_type != b->io_trigger[i].input_trigger_type ||
            a->io_trigger[i].output_trigger_type != b->io_trigger[i].output_trigger_type) {
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

static aicam_bool_t remote_cmd_known_networks_changed(const network_service_config_t *old_n,
                                                      const network_service_config_t *new_n)
{
    if (old_n->known_network_count != new_n->known_network_count) {
        return AICAM_TRUE;
    }
    uint32_t cnt = new_n->known_network_count;
    if (cnt > 16u) {
        cnt = 16u;
    }
    for (uint32_t i = 0; i < cnt; i++) {
        if (strcmp(old_n->known_networks[i].ssid, new_n->known_networks[i].ssid) != 0 ||
            strcmp(old_n->known_networks[i].bssid, new_n->known_networks[i].bssid) != 0 ||
            strcmp(old_n->known_networks[i].password, new_n->known_networks[i].password) != 0 ||
            old_n->known_networks[i].security != new_n->known_networks[i].security) {
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

static void remote_cmd_apply_config_live(const aicam_global_config_t *old_cfg,
                                         const aicam_global_config_t *new_cfg,
                                         aicam_bool_t sysclk_changed,
                                         cJSON *applied_live,
                                         cJSON *reboot_reasons)
{
    aicam_bool_t is_lp_fast = remote_cmd_is_lp_fast_wake();

    /* 1. Log configuration */
    if (memcmp(&old_cfg->log_config, &new_cfg->log_config, sizeof(log_config_t)) != 0) {
        (void)debug_update_config();
        remote_cmd_add_unique_str(applied_live, "log_config");
    }

    /* 2. AI debug parameters */
    if (memcmp(&old_cfg->ai_debug, &new_cfg->ai_debug, sizeof(ai_debug_config_t)) != 0) {
        if (is_lp_fast) {
            remote_cmd_add_unique_str(reboot_reasons, "ai_debug");
        } else {
            aicam_bool_t ok = AICAM_TRUE;
            if (old_cfg->ai_debug.ai_enabled != new_cfg->ai_debug.ai_enabled) {
                if (ai_set_inference_enabled(new_cfg->ai_debug.ai_enabled) != AICAM_OK) ok = AICAM_FALSE;
            }
            if (old_cfg->ai_debug.confidence_threshold != new_cfg->ai_debug.confidence_threshold) {
                if (ai_set_confidence_threshold(new_cfg->ai_debug.confidence_threshold) != AICAM_OK) ok = AICAM_FALSE;
            }
            if (old_cfg->ai_debug.nms_threshold != new_cfg->ai_debug.nms_threshold) {
                if (ai_set_nms_threshold(new_cfg->ai_debug.nms_threshold) != AICAM_OK) ok = AICAM_FALSE;
            }
            if (old_cfg->ai_debug.overlay_results != new_cfg->ai_debug.overlay_results) {
                if (ai_set_overlay_results(new_cfg->ai_debug.overlay_results) != AICAM_OK) ok = AICAM_FALSE;
            }
            if (old_cfg->ai_debug.inference_interval_ms != new_cfg->ai_debug.inference_interval_ms) {
                if (ai_set_inference_interval_ms(new_cfg->ai_debug.inference_interval_ms) != AICAM_OK) ok = AICAM_FALSE;
            }
            if (ok) {
                remote_cmd_add_unique_str(applied_live, "ai_debug");
            } else {
                remote_cmd_add_unique_str(reboot_reasons, "ai_debug");
            }
            if (old_cfg->ai_debug.ai_1_active != new_cfg->ai_debug.ai_1_active) {
                if (ai_reload_model() == AICAM_OK) {
                    remote_cmd_add_unique_str(applied_live, "ai_model");
                } else {
                    remote_cmd_add_unique_str(reboot_reasons, "ai_model");
                }
            }
        }
    }

    /* 3. Power mode configuration (ignore volatile last_activity_time / switch_count) */
    {
        aicam_bool_t pwr_meta_changed =
            (old_cfg->power_mode_config.default_mode != new_cfg->power_mode_config.default_mode) ||
            (old_cfg->power_mode_config.low_power_timeout_ms != new_cfg->power_mode_config.low_power_timeout_ms);
        aicam_bool_t pwr_mode_changed =
            (old_cfg->power_mode_config.current_mode != new_cfg->power_mode_config.current_mode);
        if (pwr_meta_changed || pwr_mode_changed) {
            aicam_bool_t ok = AICAM_TRUE;
            if (pwr_meta_changed) {
                power_mode_config_t tmp = new_cfg->power_mode_config;
                tmp.current_mode = old_cfg->power_mode_config.current_mode;
                if (system_service_set_power_mode_config(&tmp) != AICAM_OK) {
                    ok = AICAM_FALSE;
                }
            }
            if (pwr_mode_changed) {
                if (system_service_set_current_power_mode(
                        (power_mode_t)new_cfg->power_mode_config.current_mode,
                        POWER_TRIGGER_MANUAL) != AICAM_OK) {
                    ok = AICAM_FALSE;
                } else {
                    /* CT-Remote/1 §6.1: 1-shot presence transition when switching
                     * between always_online (full_speed) and sleep_wakeup (low_power). */
                    remote_cmd_publish_presence_mode_change(
                        (new_cfg->power_mode_config.current_mode == POWER_MODE_LOW_POWER)
                            ? AICAM_TRUE : AICAM_FALSE);
                }
            }
            if (ok) {
                remote_cmd_add_unique_str(applied_live, "power_mode_config");
            } else {
                remote_cmd_add_unique_str(reboot_reasons, "power_mode_config");
            }
        }
    }

    /* 4. Device service: ISP, Image, Light, Day/Night */
    {
        aicam_bool_t isp_changed =
            remote_cmd_isp_changed(&old_cfg->device_service.isp_config,
                                   &new_cfg->device_service.isp_config);
        aicam_bool_t img_changed =
            (memcmp(&old_cfg->device_service.image_config,
                    &new_cfg->device_service.image_config, sizeof(image_config_t)) != 0);
        if (isp_changed) {
            if (is_lp_fast) {
                remote_cmd_add_unique_str(reboot_reasons, "isp_config");
            } else if (device_service_reload_isp_config_from_storage() == AICAM_OK) {
                remote_cmd_add_unique_str(applied_live, "isp_config");
            } else {
                remote_cmd_add_unique_str(reboot_reasons, "isp_config");
            }
        }
        if (img_changed ||
            (isp_changed && !is_lp_fast && board_is_ir() != AICAM_TRUE &&
             new_cfg->device_service.image_config.isp_mode == IMAGE_ISP_MODE_CUSTOM)) {
            if (is_lp_fast) {
                remote_cmd_add_unique_str(reboot_reasons, "image_config");
            } else {
                const image_config_t *oi = &old_cfg->device_service.image_config;
                const image_config_t *ni = &new_cfg->device_service.image_config;
                aicam_bool_t sensor_changed =
                    (oi->brightness != ni->brightness ||
                     oi->contrast != ni->contrast ||
                     oi->horizontal_flip != ni->horizontal_flip ||
                     oi->vertical_flip != ni->vertical_flip ||
                     oi->aec != ni->aec)
                        ? AICAM_TRUE : AICAM_FALSE;
                aicam_bool_t pipe_was_running = AICAM_FALSE;
                if (sensor_changed) {
                    ai_pipeline_reconfig_enter();
                    pipe_was_running = ai_pipeline_is_running();
                    if (pipe_was_running) {
                        (void)ai_pipeline_stop();
                    }
                }
                aicam_result_t ir = device_service_image_set_config(ni);
                if (ir == AICAM_OK) {
                    (void)camera_exposure_cap_set(ni->exposure_cap_us);
                    if (img_changed) {
                        remote_cmd_add_unique_str(applied_live, "image_config");
                    }
                } else {
                    remote_cmd_add_unique_str(reboot_reasons, "image_config");
                }
                if (sensor_changed) {
                    if (pipe_was_running ||
                        (video_hub_is_initialized() && video_hub_has_subscribers())) {
                        (void)ai_pipeline_start();
                    }
                    ai_pipeline_reconfig_exit();
                }
            }
        }
        if (memcmp(&old_cfg->device_service.light_config,
                   &new_cfg->device_service.light_config, sizeof(light_config_t)) != 0) {
            if (is_lp_fast) {
                remote_cmd_add_unique_str(reboot_reasons, "light_config");
            } else if (device_service_light_set_config(&new_cfg->device_service.light_config) == AICAM_OK) {
                remote_cmd_add_unique_str(applied_live, "light_config");
            } else {
                remote_cmd_add_unique_str(reboot_reasons, "light_config");
            }
        }
        if (memcmp(&old_cfg->device_service.day_night_config,
                   &new_cfg->device_service.day_night_config, sizeof(day_night_config_t)) != 0) {
            if (board_is_ir() == AICAM_TRUE) {
                if (is_lp_fast) {
                    remote_cmd_add_unique_str(reboot_reasons, "day_night_config");
                } else if (device_service_day_night_set_config(&new_cfg->device_service.day_night_config) == AICAM_OK) {
                    remote_cmd_add_unique_str(applied_live, "day_night_config");
                } else {
                    remote_cmd_add_unique_str(reboot_reasons, "day_night_config");
                }
            } else {
                remote_cmd_add_unique_str(applied_live, "day_night_config");
            }
        }
    }

    /* 5. USB configuration */
    if (remote_cmd_usb_changed(&old_cfg->usb_config, &new_cfg->usb_config)) {
        if (is_lp_fast) {
            remote_cmd_add_unique_str(reboot_reasons, "usb_config");
        } else {
            const usb_config_t *ou = &old_cfg->usb_config;
            const usb_config_t *nu = &new_cfg->usb_config;
            aicam_bool_t addr_changed =
                (ou->follow_ap != nu->follow_ap ||
                 strcmp(ou->ip, nu->ip) != 0 ||
                 strcmp(ou->netmask, nu->netmask) != 0);
            if (!nu->device_enable) {
                (void)usb_cherry_device_deinit();
                remote_cmd_add_unique_str(applied_live, "usb_config");
            } else if (!usb_cherry_device_is_inited()) {
                if (usb_cherry_device_init_ex(1) == 0) {
                    remote_cmd_add_unique_str(applied_live, "usb_config");
                } else {
                    remote_cmd_add_unique_str(reboot_reasons, "usb_config");
                }
            } else if (addr_changed) {
                if (usb_cherry_device_apply_ip_config() == 0) {
                    remote_cmd_add_unique_str(applied_live, "usb_config");
                } else {
                    remote_cmd_add_unique_str(reboot_reasons, "usb_config");
                }
            } else {
                remote_cmd_add_unique_str(applied_live, "usb_config");
            }
        }
    }

    /* 6. Capture upload configuration */
    if (remote_cmd_capture_upload_changed(&old_cfg->capture_upload, &new_cfg->capture_upload)) {
        (void)upload_coordinator_reload_config();
        remote_cmd_add_unique_str(applied_live, "capture_upload_config");
    }

    /* 7. Webhook configuration (read dynamically on push) */
    if (remote_cmd_webhook_changed(&old_cfg->webhook_config, &new_cfg->webhook_config)) {
        remote_cmd_add_unique_str(applied_live, "webhook_config");
    }

    /* 8. Video stream parameters */
    if (memcmp(&old_cfg->video_stream, &new_cfg->video_stream,
               sizeof(video_stream_param_t)) != 0) {
        if (is_lp_fast) {
            remote_cmd_add_unique_str(reboot_reasons, "video_stream_config");
        } else if (ai_service_apply_stream_params(&new_cfg->video_stream) == AICAM_OK) {
            remote_cmd_add_unique_str(applied_live, "video_stream_config");
        } else {
            remote_cmd_add_unique_str(reboot_reasons, "video_stream_config");
        }
    }

    /* 9. Work mode, triggers, RTSP & RTMP */
    {
        const work_mode_config_t *ow = &old_cfg->work_mode_config;
        const work_mode_config_t *nw = &new_cfg->work_mode_config;

        aicam_bool_t core_changed = remote_cmd_work_core_changed(ow, nw);

        if (core_changed) {
            aicam_bool_t skip_pir =
                remote_cmd_pir_changed(&ow->pir_trigger, &nw->pir_trigger)
                    ? AICAM_FALSE : AICAM_TRUE;
            system_controller_t *ctrl = system_service_get_controller();
            if (ctrl && system_controller_set_work_config(ctrl, nw, NULL, skip_pir) == AICAM_OK) {
                remote_cmd_add_unique_str(applied_live, "work_mode_config");
            } else {
                remote_cmd_add_unique_str(reboot_reasons, "work_mode_config");
            }
        }

        const video_stream_mode_config_t *ov = &ow->video_stream_mode;
        const video_stream_mode_config_t *nv = &nw->video_stream_mode;

        aicam_bool_t rtsp_changed =
            (ov->rtsp_enable != nv->rtsp_enable) ||
            (ov->rtsp_port != nv->rtsp_port) ||
            (strcmp(ov->rtsp_auth_mode, nv->rtsp_auth_mode) != 0) ||
            (strcmp(ov->rtsp_username, nv->rtsp_username) != 0) ||
            (strcmp(ov->rtsp_password, nv->rtsp_password) != 0);
        if (rtsp_changed) {
            if (is_lp_fast) {
                remote_cmd_add_unique_str(reboot_reasons, "rtsp_config");
            } else {
                if (nv->rtsp_enable && !ov->rtsp_enable) {
                    (void)rtsp_service_start();
                } else if (!nv->rtsp_enable && ov->rtsp_enable) {
                    (void)rtsp_service_stop();
                } else if (nv->rtsp_enable && ov->rtsp_enable) {
                    (void)rtsp_service_stop();
                    (void)rtsp_service_start();
                }
                remote_cmd_add_unique_str(applied_live, "rtsp_config");
            }
        }

        aicam_bool_t rtmp_url_changed =
            (strcmp(ov->rtmp_url, nv->rtmp_url) != 0) ||
            (strcmp(ov->rtmp_stream_key, nv->rtmp_stream_key) != 0);
        aicam_bool_t rtmp_changed = (ov->rtmp_enable != nv->rtmp_enable) || rtmp_url_changed;
        if (rtmp_changed) {
            if (is_lp_fast) {
                remote_cmd_add_unique_str(reboot_reasons, "rtmp_config");
            } else {
                if (nv->rtmp_enable && !ov->rtmp_enable && rtsp_service_is_running()) {
                    (void)rtsp_service_stop();
                }
                if (rtmp_url_changed && rtmp_service_is_streaming()) {
                    remote_cmd_add_unique_str(reboot_reasons, "rtmp_config");
                } else {
                    if (rtmp_service_is_initialized()) {
                        (void)rtmp_service_set_url(nv->rtmp_url);
                        (void)rtmp_service_set_stream_key(nv->rtmp_stream_key);
                    }
                    remote_cmd_add_unique_str(applied_live, "rtmp_config");
                }
            }
        }
    }

    /* 10. Auth manager (admin password & session timeout) */
    if (remote_cmd_auth_changed(&old_cfg->auth_mgr, &new_cfg->auth_mgr)) {
        if (auth_mgr_apply_config(new_cfg->auth_mgr.admin_password,
                                  new_cfg->auth_mgr.session_timeout_ms,
                                  new_cfg->auth_mgr.enable_session_timeout) == AUTH_RESULT_SUCCESS) {
            remote_cmd_add_unique_str(applied_live, "auth_mgr");
        } else {
            remote_cmd_add_unique_str(reboot_reasons, "auth_mgr");
        }
    }

    /* 11. MQTT service: hot-apply advanced & telemetry/report mode; mark
     *     connection/control-topic changes as reboot_required so we never tear
     *     down the active MQTT link before publishing this ACK. */
    {
        const mqtt_service_config_t *om = &old_cfg->mqtt_service;
        const mqtt_service_config_t *nm = &new_cfg->mqtt_service;

        aicam_bool_t adv_changed =
            (om->remote_cmd_enable != nm->remote_cmd_enable) ||
            (om->remote_cmd_listen_ms != nm->remote_cmd_listen_ms) ||
            (om->chunk_enable != nm->chunk_enable) ||
            (om->chunk_threshold != nm->chunk_threshold) ||
            (om->chunk_size != nm->chunk_size);
        if (adv_changed) {
            mqtt_service_reload_advanced_config();
            remote_cmd_reload_config();
            remote_cmd_add_unique_str(applied_live, "mqtt_advanced");
        }

        aicam_bool_t telem_changed =
            (om->report_content != nm->report_content) ||
            (om->telemetry_enabled != nm->telemetry_enabled) ||
            (strcmp(om->telemetry_topic, nm->telemetry_topic) != 0) ||
            (om->telemetry_qos != nm->telemetry_qos) ||
            (om->telemetry_format != nm->telemetry_format) ||
            (om->telemetry_batch_ms != nm->telemetry_batch_ms) ||
            (om->telemetry_batch_bytes != nm->telemetry_batch_bytes);
        aicam_bool_t rt_topic_changed =
            telem_changed ||
            (strcmp(om->status_topic, nm->status_topic) != 0) ||
            (om->status_qos != nm->status_qos);
        if (rt_topic_changed) {
            mqtt_service_topic_config_t tc;
            if (mqtt_service_get_topic_config(&tc) == AICAM_OK) {
                tc.report_content = nm->report_content;
                tc.telemetry_enabled = nm->telemetry_enabled;
                strncpy(tc.telemetry_topic, nm->telemetry_topic, sizeof(tc.telemetry_topic) - 1);
                tc.telemetry_topic[sizeof(tc.telemetry_topic) - 1] = '\0';
                tc.telemetry_qos = nm->telemetry_qos;
                tc.telemetry_format = nm->telemetry_format;
                tc.telemetry_batch_ms = nm->telemetry_batch_ms;
                tc.telemetry_batch_bytes = nm->telemetry_batch_bytes;
                strncpy(tc.status_topic, nm->status_topic, sizeof(tc.status_topic) - 1);
                tc.status_topic[sizeof(tc.status_topic) - 1] = '\0';
                tc.status_qos = nm->status_qos;
                if (mqtt_service_set_topic_config(&tc) == AICAM_OK) {
                    if (telem_changed) {
                        remote_cmd_add_unique_str(applied_live, "mqtt_telemetry");
                    }
                } else if (telem_changed) {
                    remote_cmd_add_unique_str(reboot_reasons, "mqtt_telemetry");
                }
            } else if (telem_changed) {
                remote_cmd_add_unique_str(reboot_reasons, "mqtt_telemetry");
            }
        }

        if (remote_cmd_mqtt_base_changed(&om->base_config, &nm->base_config)) {
            remote_cmd_add_unique_str(reboot_reasons, "mqtt_connection");
        }
        if (strcmp(om->data_receive_topic, nm->data_receive_topic) != 0 ||
            strcmp(om->data_report_topic, nm->data_report_topic) != 0 ||
            strcmp(om->status_topic, nm->status_topic) != 0 ||
            om->data_receive_qos != nm->data_receive_qos ||
            om->data_report_qos != nm->data_report_qos ||
            om->auto_subscribe_receive != nm->auto_subscribe_receive) {
            remote_cmd_add_unique_str(reboot_reasons, "mqtt_topics");
        }
    }

    /* 12. Network service: hot-apply NTP, comm preference, cellular/HaLow RF;
     *     mark active interface/link changes as reboot_required. */
    {
        const network_service_config_t *on = &old_cfg->network_service;
        const network_service_config_t *nn = &new_cfg->network_service;

        if (remote_cmd_ntp_changed(&on->ntp, &nn->ntp)) {
            (void)nm_sntp_apply_config(nn->ntp.servers, nn->ntp.server_count, nn->ntp.enable);
            remote_cmd_add_unique_str(applied_live, "ntp");
        }

        if (on->preferred_comm_type != nn->preferred_comm_type ||
            on->enable_auto_priority != nn->enable_auto_priority) {
            if (on->preferred_comm_type != nn->preferred_comm_type) {
                (void)communication_set_preferred_type((communication_type_t)nn->preferred_comm_type);
            }
            if (on->enable_auto_priority != nn->enable_auto_priority) {
                (void)communication_set_auto_priority(nn->enable_auto_priority);
            }
            remote_cmd_add_unique_str(applied_live, "comm_preference");
        }

        if (remote_cmd_cellular_changed(&on->cellular, &nn->cellular)) {
            if (communication_cellular_is_available()) {
                cellular_connection_settings_t cs;
                memset(&cs, 0, sizeof(cs));
                strncpy(cs.apn, nn->cellular.apn, sizeof(cs.apn) - 1);
                strncpy(cs.username, nn->cellular.username, sizeof(cs.username) - 1);
                strncpy(cs.password, nn->cellular.password, sizeof(cs.password) - 1);
                strncpy(cs.pin_code, nn->cellular.pin_code, sizeof(cs.pin_code) - 1);
                cs.authentication = (cellular_auth_type_t)nn->cellular.authentication;
                cs.enable_roaming = nn->cellular.enable_roaming;
                cs.operator = nn->cellular.operator;
                strncpy(cs.plmn, nn->cellular.plmn, sizeof(cs.plmn) - 1);
                if (communication_cellular_set_settings(&cs) == AICAM_OK) {
                    remote_cmd_add_unique_str(applied_live, "cellular");
                } else {
                    remote_cmd_add_unique_str(reboot_reasons, "cellular");
                }
            } else {
                remote_cmd_add_unique_str(applied_live, "cellular");
            }
        }

#if NETIF_WIFI_HALOW_IS_ENABLE
        if (on->halow_tx_power_dbm != nn->halow_tx_power_dbm ||
            on->halow_rc_mcs != nn->halow_rc_mcs ||
            on->halow_rc_bw_mhz != nn->halow_rc_bw_mhz ||
            on->halow_rc_gi != nn->halow_rc_gi ||
            on->halow_scan_dwell_ms != nn->halow_scan_dwell_ms ||
            on->halow_ps_mode != nn->halow_ps_mode) {
            (void)mm_halow_set_tx_power(nn->halow_tx_power_dbm);
            (void)mm_halow_set_rate_override((int8_t)nn->halow_rc_mcs,
                                             (int8_t)nn->halow_rc_bw_mhz,
                                             (int8_t)nn->halow_rc_gi);
            (void)mm_halow_set_power_save(nn->halow_ps_mode);
            remote_cmd_add_unique_str(applied_live, "halow_rf");
        }
#endif

        if (strcmp(on->wifi_country_code, nn->wifi_country_code) != 0) {
            if (nn->wifi_country_code[0] != '\0' &&
                sl_net_wifi_set_region_code(nn->wifi_country_code) == SL_STATUS_OK) {
                remote_cmd_add_unique_str(applied_live, "wifi_country_code");
            } else {
                remote_cmd_add_unique_str(reboot_reasons, "wifi_country_code");
            }
        }

        if (on->ap_sleep_time != nn->ap_sleep_time ||
            strcmp(on->ssid, nn->ssid) != 0 ||
            strcmp(on->password, nn->password) != 0 ||
            strcmp(on->wifi_ap_ip, nn->wifi_ap_ip) != 0 ||
            strcmp(on->wifi_ap_netmask, nn->wifi_ap_netmask) != 0) {
            remote_cmd_add_unique_str(reboot_reasons, "wifi_ap");
        }

        if (remote_cmd_known_networks_changed(on, nn)) {
            remote_cmd_add_unique_str(reboot_reasons, "wifi_sta");
        }

        if (remote_cmd_poe_changed(&on->poe, &nn->poe)) {
            remote_cmd_add_unique_str(reboot_reasons, "poe");
        }

        if (strcmp(on->halow_ssid, nn->halow_ssid) != 0 ||
            strcmp(on->halow_password, nn->halow_password) != 0 ||
            on->halow_security != nn->halow_security ||
            strcmp(on->halow_country_code, nn->halow_country_code) != 0 ||
            strcmp(on->halow_bssid, nn->halow_bssid) != 0 ||
            on->halow_ip_mode != nn->halow_ip_mode ||
            memcmp(on->halow_ip_addr, nn->halow_ip_addr, sizeof(on->halow_ip_addr)) != 0 ||
            memcmp(on->halow_netmask, nn->halow_netmask, sizeof(on->halow_netmask)) != 0 ||
            memcmp(on->halow_gateway, nn->halow_gateway, sizeof(on->halow_gateway)) != 0) {
            remote_cmd_add_unique_str(reboot_reasons, "halow");
        }
    }

    /* 13. FSBL sys_clk_profile always requires a cold boot / reset */
    if (sysclk_changed) {
        remote_cmd_add_unique_str(reboot_reasons, "sys_clk_profile");
    }
}

static aicam_result_t remote_cmd_do_config_update(remote_job_t *job)
{
    if (!job->owned_payload || job->owned_payload_len == 0) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 400, "missing config", NULL);
        return AICAM_ERROR_INVALID_PARAM;
    }

    /* ~8.5KB each — heap, not task stack (16KB). */
    aicam_global_config_t *old_cfg = (aicam_global_config_t *)buffer_calloc(1, sizeof(*old_cfg));
    aicam_global_config_t *new_cfg = (aicam_global_config_t *)buffer_calloc(1, sizeof(*new_cfg));
    if (!old_cfg || !new_cfg) {
        if (old_cfg) buffer_free(old_cfg);
        if (new_cfg) buffer_free(new_cfg);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "oom", NULL);
        return AICAM_ERROR_NO_MEMORY;
    }

    aicam_result_t r = json_config_get_config(old_cfg);
    if (r != AICAM_OK) {
        buffer_free(old_cfg);
        buffer_free(new_cfg);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "get current config failed", NULL);
        return r;
    }

    json_config_validation_options_t opts = {
        .validate_json_syntax = AICAM_TRUE,
        .validate_data_types = AICAM_TRUE,
        .validate_value_ranges = AICAM_TRUE,
        .validate_checksum = AICAM_FALSE,
        .strict_mode = AICAM_FALSE
    };

    r = json_config_parse_from_string(job->owned_payload, new_cfg, &opts);
    if (r != AICAM_OK) {
        buffer_free(old_cfg);
        buffer_free(new_cfg);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 422, "parse config failed", NULL);
        return r;
    }

    new_cfg->timestamp = rtc_get_timeStamp();
    new_cfg->config_version = JSON_CONFIG_VERSION_CURRENT;
    uint32_t checksum = 0;
    json_config_calculate_checksum(new_cfg, &checksum);
    new_cfg->checksum = checksum;

    /* sys_clk_profile rides in the JSON but lives in FSBL config area. */
    int sys_clk_profile = -1;
    uint32_t old_sysclk_profile = 0;
    {
        sys_clk_config_t cur_clk = {0};
        if (fsbl_app_read_sys_clk_config(&cur_clk) == 0) {
            old_sysclk_profile = cur_clk.sys_clk_profile;
        }
        cJSON *cfg_root = cJSON_Parse(job->owned_payload);
        if (cfg_root) {
            cJSON *prof_item = cJSON_GetObjectItem(cfg_root, "sys_clk_profile");
            if (prof_item) {
                double profile = cJSON_IsNumber(prof_item) ? cJSON_GetNumberValue(prof_item) : -1.0;
                if (profile < 0
                    || profile > (double)FSBL_APP_SYSCLK_PROFILE_HSE_800MHZ
                    || profile != (double)(uint32_t)profile) {
                    cJSON_Delete(cfg_root);
                    buffer_free(old_cfg);
                    buffer_free(new_cfg);
                    remote_cmd_clear_control_retain_if_idle();
                    remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 400,
                                                   "invalid sys_clk_profile", NULL);
                    return AICAM_ERROR_INVALID_PARAM;
                }
                if (profile != 0) {
                    sys_clk_profile = (int)profile;
                }
            }
            cJSON_Delete(cfg_root);
        }
    }

    r = json_config_set_config(new_cfg);
    if (r != AICAM_OK) {
        buffer_free(old_cfg);
        buffer_free(new_cfg);
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "failed", AICAM_FALSE, "apply config failed", NULL);
        return r;
    }

    aicam_bool_t sysclk_changed = AICAM_FALSE;
    if (sys_clk_profile > 0 && (uint32_t)sys_clk_profile != old_sysclk_profile) {
        sys_clk_config_t sysclk_cfg = {0};
        sysclk_cfg.sys_clk_profile = (uint32_t)sys_clk_profile;
        if (fsbl_app_write_sys_clk_config(&sysclk_cfg) != 0) {
            buffer_free(old_cfg);
            buffer_free(new_cfg);
            remote_cmd_clear_control_retain_if_idle();
            remote_cmd_publish_status(job, "failed", AICAM_FALSE,
                                      "config saved but sys_clk_profile write failed", NULL);
            return AICAM_ERROR;
        }
        sysclk_changed = AICAM_TRUE;
    }

    cJSON *applied_live = cJSON_CreateArray();
    cJSON *reboot_reasons = cJSON_CreateArray();
    aicam_bool_t deferred_to_next_wake = AICAM_FALSE;
    aicam_bool_t auto_reboot = AICAM_FALSE;

    /* Power-mode-aware apply strategy:
     * 1. low_power (sleep-wakeup essential-only/time-optimized path) -> full_speed:
     *    on a low-power sleep wake many services/modules (web_service, Wi-Fi AP,
     *    RTSP/RTMP, camera/AI stream, USB RNDIS) were never initialized or already
     *    closed, and U0 still holds the wake flag. Do NOT attempt partial in-place
     *    hot-reload; clear the U0 wakeup flag and perform a clean reboot so all
     *    full-speed services start fresh.
     * 2. low_power -> low_power: device will sleep shortly and the next wake is
     *    a cold reset that loads everything from NVS/FSBL — skip heavy
     *    peripheral hot-reloads, only syncing lightweight RAM state needed
     *    before sleep (MQTT/remote_cmd knobs, upload schedule, work_config so
     *    prepare_for_sleep()->system_service_save_config() does not overwrite
     *    the updated work_mode_config and sleep arms the new timer/PIR wake).
     * 3. full_speed (or low_power already in full config/runtime mode switching
     *    to full_speed, where all services are already initialized & running):
     *    follow the Web API live hot-apply path (including switching power mode
     *    live via system_service_set_current_power_mode) and report any
     *    non-hot-applicable sections via reboot_required=true without forcing
     *    an unsolicited reboot. */
    power_mode_t cur_pwr = system_service_get_current_power_mode();
    power_mode_t new_pwr = (power_mode_t)new_cfg->power_mode_config.current_mode;
    aicam_bool_t lp_wake_to_full =
        (remote_cmd_is_lp_essential_wake() && new_pwr == POWER_MODE_FULL_SPEED)
            ? AICAM_TRUE : AICAM_FALSE;
    aicam_bool_t stay_low_power =
        (cur_pwr == POWER_MODE_LOW_POWER && new_pwr == POWER_MODE_LOW_POWER)
            ? AICAM_TRUE : AICAM_FALSE;

    if (lp_wake_to_full) {
        remote_cmd_add_unique_str(reboot_reasons, "power_mode_switch");
        if (!ota_is_upload_in_progress() && !ota_is_bundle_active()) {
            auto_reboot = AICAM_TRUE;
        }
    } else if (stay_low_power) {
        /* Refresh lightweight in-RAM knobs needed for the rest of this wake
         * and for arming the upcoming sleep cycle cleanly. */
        remote_cmd_reload_config();
        mqtt_service_reload_advanced_config();
        if (remote_cmd_capture_upload_changed(&old_cfg->capture_upload,
                                              &new_cfg->capture_upload)) {
            (void)upload_coordinator_reload_config();
        }
        if (old_cfg->power_mode_config.default_mode != new_cfg->power_mode_config.default_mode ||
            old_cfg->power_mode_config.low_power_timeout_ms !=
                new_cfg->power_mode_config.low_power_timeout_ms) {
            power_mode_config_t tmp = new_cfg->power_mode_config;
            tmp.current_mode = POWER_MODE_LOW_POWER;
            (void)system_service_set_power_mode_config(&tmp);
        }
        if (remote_cmd_work_core_changed(&old_cfg->work_mode_config,
                                         &new_cfg->work_mode_config)) {
            aicam_bool_t skip_pir =
                remote_cmd_pir_changed(&old_cfg->work_mode_config.pir_trigger,
                                       &new_cfg->work_mode_config.pir_trigger)
                    ? AICAM_FALSE : AICAM_TRUE;
            system_controller_t *ctrl = system_service_get_controller();
            if (ctrl) {
                (void)system_controller_set_work_config(ctrl, &new_cfg->work_mode_config,
                                                        NULL, skip_pir);
            }
        }
        deferred_to_next_wake = AICAM_TRUE;
    } else {
        remote_cmd_apply_config_live(old_cfg, new_cfg, sysclk_changed,
                                     applied_live, reboot_reasons);
    }

    buffer_free(old_cfg);
    buffer_free(new_cfg);
    old_cfg = NULL;
    new_cfg = NULL;

    aicam_bool_t need_reboot =
        (!deferred_to_next_wake && reboot_reasons && cJSON_GetArraySize(reboot_reasons) > 0)
            ? AICAM_TRUE : AICAM_FALSE;
    int applied_cnt = applied_live ? cJSON_GetArraySize(applied_live) : 0;

    cJSON *extra = cJSON_CreateObject();
    if (extra) {
        cJSON_AddBoolToObject(extra, "reboot_required", need_reboot ? 1 : 0);
        cJSON_AddBoolToObject(extra, "rebooting", auto_reboot ? 1 : 0);
        cJSON_AddBoolToObject(extra, "deferred_to_next_wake", deferred_to_next_wake ? 1 : 0);
        cJSON_AddItemToObject(extra, "applied_live",
                              applied_live ? applied_live : cJSON_CreateArray());
        cJSON_AddItemToObject(extra, "reboot_reasons",
                              reboot_reasons ? reboot_reasons : cJSON_CreateArray());
    } else {
        if (applied_live) cJSON_Delete(applied_live);
        if (reboot_reasons) cJSON_Delete(reboot_reasons);
    }

    const char *msg = "Configuration unchanged";
    if (auto_reboot) {
        msg = "Switching from low_power to full_speed; clearing wakeup flag and rebooting cleanly";
    } else if (deferred_to_next_wake) {
        msg = "Configuration saved (low-power mode); applies on next wake";
    } else if (need_reboot) {
        msg = "Configuration saved; reboot required to apply some changes";
    } else if (applied_cnt > 0) {
        msg = "Configuration applied live";
    }

    /* Clear retain BEFORE publishing terminal "done" (even when auto_reboot is
     * armed) so cloud queue promotion cannot race a later reboot-drain clear. */
    remote_cmd_clear_control_retain_if_idle();
    remote_cmd_publish_status(job, "done", AICAM_TRUE, msg, extra);
    if (extra) {
        cJSON_Delete(extra);
    }
    if (auto_reboot) {
        /* Clear wakeup flag & perform a clean cold-like reset after draining
         * queued jobs and clearing retained control (remote_cmd_maybe_reboot_after_drain). */
        remote_cmd_request_reboot_after_drain();
    }
    return AICAM_OK;
}

static aicam_result_t remote_cmd_do_reboot(remote_job_t *job)
{
    if (ota_is_upload_in_progress() || ota_is_bundle_active()) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 503,
                                       "OTA in progress; reboot rejected", NULL);
        return AICAM_ERROR_BUSY;
    }

    cJSON *extra = cJSON_CreateObject();
    if (extra) {
        cJSON_AddNumberToObject(extra, "delay_seconds", (double)job->reboot_delay_sec);
    }
    remote_cmd_clear_control_retain_if_idle();
    remote_cmd_publish_status(job, "rebooting", AICAM_TRUE, "Rebooting device", extra);
    if (extra) {
        cJSON_Delete(extra);
    }

    uint32_t delay_ms = (job->reboot_delay_sec > 0)
                            ? (job->reboot_delay_sec * 1000u)
                            : REMOTE_CMD_OTA_REBOOT_DELAY_MS;
    remote_cmd_request_reboot_after_drain_delay(delay_ms);
    return AICAM_OK;
}

static aicam_bool_t remote_cmd_ota_resolve_redirect(const char *base_url,
                                                    const char *location,
                                                    char *out_url,
                                                    size_t out_cap,
                                                    const char **fail_msg)
{
    if (!base_url || !location || !location[0] || !out_url || out_cap < 16) {
        if (fail_msg) *fail_msg = "redirect missing location";
        return AICAM_FALSE;
    }

    aicam_bool_t base_https = (strncmp(base_url, "https://", 8) == 0) ? AICAM_TRUE : AICAM_FALSE;

    if (strncmp(location, "https://", 8) == 0 || strncmp(location, "http://", 7) == 0) {
        if (base_https && strncmp(location, "http://", 7) == 0) {
            if (fail_msg) *fail_msg = "refused https to http redirect";
            return AICAM_FALSE;
        }
        size_t len = strlen(location);
        if (len >= out_cap) {
            if (fail_msg) *fail_msg = "redirect url too long";
            return AICAM_FALSE;
        }
        memcpy(out_url, location, len + 1);
        return AICAM_TRUE;
    }

    if (strncmp(location, "//", 2) == 0) {
        const char *scheme = base_https ? "https:" : "http:";
        int n = snprintf(out_url, out_cap, "%s%s", scheme, location);
        if (n <= 0 || (size_t)n >= out_cap) {
            if (fail_msg) *fail_msg = "redirect url too long";
            return AICAM_FALSE;
        }
        return AICAM_TRUE;
    }

    if (location[0] == '/') {
        const char *scheme_end = strstr(base_url, "://");
        if (!scheme_end) {
            if (fail_msg) *fail_msg = "invalid base url";
            return AICAM_FALSE;
        }
        const char *authority_end = strchr(scheme_end + 3, '/');
        size_t origin_len = authority_end ? (size_t)(authority_end - base_url) : strlen(base_url);
        size_t loc_len = strlen(location);
        if (origin_len + loc_len >= out_cap) {
            if (fail_msg) *fail_msg = "redirect url too long";
            return AICAM_FALSE;
        }
        memcpy(out_url, base_url, origin_len);
        memcpy(out_url + origin_len, location, loc_len + 1);
        return AICAM_TRUE;
    }

    if (fail_msg) *fail_msg = "unsupported redirect location";
    return AICAM_FALSE;
}

static http_client_handle_t remote_cmd_ota_http_open(const char *url, const char **fail_msg,
                                                    aicam_result_t *fail_code)
{
    static network_tls_config_t s_ota_tls_cfg;
    if (fail_code) {
        *fail_code = AICAM_ERROR_NETWORK;
    }
    if (!url || !url[0] || strlen(url) >= REMOTE_CMD_OTA_REDIRECT_URL_MAX) {
        if (fail_msg) *fail_msg = "invalid ota url";
        if (fail_code) *fail_code = AICAM_ERROR_INVALID_PARAM;
        return NULL;
    }

    char *cur_url = (char *)buffer_calloc(1, REMOTE_CMD_OTA_REDIRECT_URL_MAX);
    char *next_url = (char *)buffer_calloc(1, REMOTE_CMD_OTA_REDIRECT_URL_MAX);
    if (!cur_url || !next_url) {
        buffer_free(cur_url);
        buffer_free(next_url);
        if (fail_msg) *fail_msg = "oom for ota url";
        if (fail_code) *fail_code = AICAM_ERROR_NO_MEMORY;
        return NULL;
    }
    strncpy(cur_url, url, REMOTE_CMD_OTA_REDIRECT_URL_MAX - 1);

    for (uint32_t hop = 0; hop <= REMOTE_CMD_OTA_MAX_REDIRECTS; hop++) {
        const network_tls_config_t *tls_ptr = NULL;
        if (strncmp(cur_url, "https://", 8) == 0) {
            memset(&s_ota_tls_cfg, 0, sizeof(s_ota_tls_cfg));
            s_ota_tls_cfg.ca_data = (char *)webhook_service_get_builtin_ca_bundle();
            s_ota_tls_cfg.ca_len = 0;
            s_ota_tls_cfg.is_verify_hostname = 0;
            tls_ptr = &s_ota_tls_cfg;
        }
        http_client_config_t hc = {
            .url = cur_url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = REMOTE_CMD_OTA_HTTP_TIMEOUT_MS,
            .buffer_size = REMOTE_CMD_READ_CHUNK,
            .tls_config = tls_ptr
        };
        http_client_handle_t client = http_client_init(&hc);
        if (!client) {
            if (fail_msg) *fail_msg = "http client init failed";
            buffer_free(cur_url);
            buffer_free(next_url);
            return NULL;
        }
        if (http_client_perform(client) != 0) {
            http_client_cleanup(client);
            if (fail_msg) *fail_msg = "http perform failed";
            buffer_free(cur_url);
            buffer_free(next_url);
            return NULL;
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
            if (hop >= REMOTE_CMD_OTA_MAX_REDIRECTS) {
                http_client_cleanup(client);
                if (fail_msg) *fail_msg = "too many redirects";
                if (fail_code) *fail_code = AICAM_ERROR_NOT_FOUND;
                buffer_free(cur_url);
                buffer_free(next_url);
                return NULL;
            }
            if (!remote_cmd_ota_resolve_redirect(cur_url, loc, next_url,
                                                 REMOTE_CMD_OTA_REDIRECT_URL_MAX, fail_msg)) {
                http_client_cleanup(client);
                if (fail_code) *fail_code = AICAM_ERROR_NOT_FOUND;
                buffer_free(cur_url);
                buffer_free(next_url);
                return NULL;
            }
            LOG_SVC_INFO("remote_cmd OTA redirect %d (hop %u/%u, loc_len=%u)",
                         status, (unsigned)(hop + 1u), (unsigned)REMOTE_CMD_OTA_MAX_REDIRECTS,
                         (unsigned)strlen(next_url));
            http_client_cleanup(client);
            memcpy(cur_url, next_url, REMOTE_CMD_OTA_REDIRECT_URL_MAX);
            continue;
        }

        http_client_cleanup(client);
        if (fail_msg) *fail_msg = "http status not 2xx";
        /* Deterministic HTTP errors (404/403/…) — do not retry. */
        if (fail_code) *fail_code = AICAM_ERROR_NOT_FOUND;
        buffer_free(cur_url);
        buffer_free(next_url);
        return NULL;
    }

    buffer_free(cur_url);
    buffer_free(next_url);
    if (fail_msg) *fail_msg = "too many redirects";
    if (fail_code) *fail_code = AICAM_ERROR_NOT_FOUND;
    return NULL;
}

static aicam_result_t remote_cmd_ota_read_header(http_client_handle_t client,
                                                 uint8_t *hdr_raw,
                                                 const char **fail_msg)
{
    size_t hdr_got = 0;
    while (hdr_got < sizeof(ota_header_t)) {
        int n = http_client_read(client, (char *)hdr_raw + hdr_got,
                                 (int)(sizeof(ota_header_t) - hdr_got));
        if (n <= 0) {
            if (fail_msg) {
                *fail_msg = "header read failed";
            }
            return AICAM_ERROR_NETWORK;
        }
        hdr_got += (size_t)n;
    }
    return AICAM_OK;
}

static aicam_result_t remote_ota_fail(remote_job_t *job,
                                      http_client_handle_t *client,
                                      char **chunk,
                                      uint8_t **fsbl_stage,
                                      aicam_bool_t *flash_quiesced,
                                      aicam_bool_t *external_busy,
                                      const char *msg,
                                      aicam_result_t code,
                                      aicam_bool_t is_last_try)
{
    if (client && *client) {
        http_client_cleanup(*client);
        *client = NULL;
    }
    if (chunk && *chunk) {
        buffer_free(*chunk);
        *chunk = NULL;
    }
    if (fsbl_stage && *fsbl_stage) {
        buffer_free(*fsbl_stage);
        *fsbl_stage = NULL;
    }
    if (flash_quiesced && *flash_quiesced) {
        remote_cmd_ota_restore_after_flash();
        *flash_quiesced = AICAM_FALSE;
    }
    if (external_busy && *external_busy) {
        ota_set_external_busy(AICAM_FALSE);
        *external_busy = AICAM_FALSE;
    }
    if (!is_last_try && remote_cmd_ota_is_retryable(code)) {
        remote_cmd_publish_status_code(job, "downloading", AICAM_TRUE, 200,
                                       msg ? msg : "HTTP transient error; retrying", NULL);
    } else {
        int http_code = 500;
        if (code == AICAM_ERROR_INVALID_PARAM) http_code = 400;
        else if (code == AICAM_ERROR_TIMEOUT) http_code = 408;
        else if (code == AICAM_ERROR_INVALID_STATE) http_code = 412;
        else if (code == AICAM_ERROR_INVALID_DATA || code == AICAM_ERROR_CHECKSUM) http_code = 422;
        else if (code == AICAM_ERROR_NOT_FOUND) http_code = 502;
        else if (code == AICAM_ERROR_BUSY) http_code = 503;
        else if (code == AICAM_ERROR_NOT_SUPPORTED) http_code = 501;
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, http_code,
                                       msg ? msg : "OTA failed", NULL);
    }
    return code;
}

static aicam_result_t remote_cmd_do_ota_update(remote_job_t *job, aicam_bool_t is_last_try)
{
    if (!job->ota_url[0]) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 400, "missing url", NULL);
        return AICAM_ERROR_INVALID_PARAM;
    }

    FirmwareType fw_type = FIRMWARE_APP;
    if (!remote_cmd_parse_fw_type(job->firmware_type, &fw_type)) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 501,
                                       "unsupported firmware_type", NULL);
        return AICAM_ERROR_NOT_SUPPORTED;
    }

    if (!ota_try_claim_external_busy()) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status_code(job, "failed", AICAM_FALSE, 503,
                                       "OTA already in progress", NULL);
        return AICAM_ERROR_BUSY;
    }
    aicam_bool_t external_busy = AICAM_TRUE;
    aicam_bool_t flash_quiesced = AICAM_FALSE;

    {
        cJSON *extra = cJSON_CreateObject();
        if (extra) {
            cJSON_AddNumberToObject(extra, "percent", 0);
        }
        remote_cmd_publish_status(job, "downloading", AICAM_TRUE, "HTTP download started", extra);
        if (extra) {
            cJSON_Delete(extra);
        }
    }

    const char *fail_msg = NULL;
    aicam_result_t http_fail = AICAM_ERROR_NETWORK;
    http_client_handle_t client = remote_cmd_ota_http_open(job->ota_url, &fail_msg, &http_fail);
    if (!client) {
        return remote_ota_fail(job, NULL, NULL, NULL, &flash_quiesced, &external_busy,
                               fail_msg, http_fail, is_last_try);
    }

    ota_header_t hdr_aligned;
    uint8_t *hdr_raw = (uint8_t *)&hdr_aligned;
    if (remote_cmd_ota_read_header(client, hdr_raw, &fail_msg) != AICAM_OK) {
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               fail_msg, AICAM_ERROR_NETWORK, is_last_try);
    }

    ota_header_t *header = &hdr_aligned;
    if (ota_header_verify(header) != 0) {
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "invalid ota header", AICAM_ERROR_INVALID_DATA, is_last_try);
    }

    /* Align with Web: reject cross-model firmware packages (0 = legacy OK).
     * AI model packages are cross-model compatible within the N6 family. */
    if (header->fw_type != OTA_FW_TYPE_AI_MODEL &&
        header->device_model != 0 &&
        header->device_model != OTA_DEVICE_MODEL) {
        LOG_SVC_ERROR("remote_cmd OTA model mismatch: package 0x%04X, device 0x%04X",
                      (unsigned)header->device_model, (unsigned)OTA_DEVICE_MODEL);
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "firmware model mismatch", AICAM_ERROR_INVALID_DATA, is_last_try);
    }

    aicam_bool_t type_ok = AICAM_FALSE;
    if (header->fw_type == OTA_FW_TYPE_AI_MODEL || header->fw_type == OTA_FW_TYPE_CONFIG) {
        type_ok = (fw_type == FIRMWARE_AI_1 || fw_type == FIRMWARE_AI_2)
                      ? AICAM_TRUE : AICAM_FALSE;
    } else {
        FirmwareType hdr_type = FIRMWARE_TYPE_COUNT;
        switch (header->fw_type) {
            case OTA_FW_TYPE_FSBL: hdr_type = FIRMWARE_FSBL; break;
            case OTA_FW_TYPE_APP:  hdr_type = FIRMWARE_APP;  break;
            case OTA_FW_TYPE_WEB:  hdr_type = FIRMWARE_WEB;  break;
            case OTA_FW_TYPE_WIFI: hdr_type = FIRMWARE_WIFI; break;
            default:               hdr_type = FIRMWARE_TYPE_COUNT; break;
        }
        type_ok = (hdr_type == fw_type) ? AICAM_TRUE : AICAM_FALSE;
    }
    if (!type_ok) {
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "firmware type mismatch", AICAM_ERROR_INVALID_DATA, is_last_try);
    }

    int64_t content_len = http_client_get_content_length(client);
    if (content_len > 0 &&
        (uint32_t)content_len != header->total_package_size) {
        LOG_SVC_ERROR("remote_cmd OTA size mismatch: header=%u http=%ld",
                      header->total_package_size, (long)content_len);
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "package size mismatch vs Content-Length",
                               AICAM_ERROR_INVALID_DATA, is_last_try);
    }
    if (header->total_package_size < sizeof(ota_header_t)) {
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "invalid total_package_size", AICAM_ERROR_INVALID_DATA, is_last_try);
    }

    firmware_header_t fw_header = {0};
    fw_header.file_size = header->total_package_size;
    memcpy(fw_header.version, header->fw_ver, sizeof(fw_header.version));
    fw_header.crc32 = header->fw_crc32;

    ota_validation_options_t options = {
        .validate_crc32 = AICAM_FALSE,
        .validate_signature = AICAM_FALSE,
        .validate_version = AICAM_FALSE,
        .validate_hardware = AICAM_TRUE,
        .validate_partition_size = AICAM_TRUE,
        .allow_downgrade = AICAM_FALSE,
        .min_version = 1,
        .max_version = 0,
    };
    if (ota_validate_firmware_header(&fw_header, fw_type, &options) != OTA_VALIDATION_OK) {
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "ota validation failed", AICAM_ERROR_INVALID_DATA, is_last_try);
    }
    {
        ota_validation_result_t sys_res = ota_validate_system_state(fw_type);
        if (sys_res != OTA_VALIDATION_OK) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   (sys_res == OTA_VALIDATION_ERROR_INSUFFICIENT_POWER)
                                       ? "insufficient battery for OTA"
                                       : "ota validation failed",
                                   AICAM_ERROR_INVALID_STATE, is_last_try);
        }
    }

    uint32_t package_total = header->total_package_size;
    uint32_t payload_size = package_total - (uint32_t)sizeof(ota_header_t);
    aicam_bool_t write_ota_header =
        (fw_type != FIRMWARE_FSBL && fw_type != FIRMWARE_WIFI);
    uint32_t expected_written = write_ota_header ? package_total : payload_size;
    uint32_t written = 0;
    uint32_t last_pct = 0;
    uint32_t last_progress_ms = (uint32_t)rtc_get_uptime_ms();
    uint32_t running_crc = 0xFFFFFFFFu;
    aicam_result_t result = AICAM_OK;
    upgrade_handle_t handle = {0};
    char *chunk = NULL;
    uint8_t *fsbl_stage = NULL;
    uint8_t *page_buf = s_remote_ota_page_buf;
    size_t page_pos = 0;

    if (fw_type == FIRMWARE_FSBL) {
        if (payload_size == 0 || payload_size > FSBL_SIZE) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   "FSBL payload size out of range",
                                   AICAM_ERROR_INVALID_DATA, is_last_try);
        }
        fsbl_stage = (uint8_t *)buffer_calloc_ex(1, payload_size, BUFFER_MEMORY_TYPE_PSRAM);
        if (!fsbl_stage) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   "oom staging FSBL", AICAM_ERROR_NO_MEMORY, is_last_try);
        }

        uint32_t got = 0;
        last_pct = 0;
        last_progress_ms = (uint32_t)rtc_get_uptime_ms();
        remote_cmd_publish_ota_progress(job, "downloading",
                                        (uint32_t)sizeof(ota_header_t), package_total,
                                        &last_pct, &last_progress_ms);
        while (got < payload_size) {
            uint32_t remain = payload_size - got;
            int want = (remain > REMOTE_CMD_READ_CHUNK) ? REMOTE_CMD_READ_CHUNK : (int)remain;
            int rd = http_client_read(client, (char *)fsbl_stage + got, want);
            if (rd <= 0) {
                fail_msg = (rd < 0) ? "HTTP read failed" : "incomplete download; slot not switched";
                result = AICAM_ERROR_NETWORK;
                break;
            }
            got += (uint32_t)rd;
            remote_cmd_publish_ota_progress(job, "downloading",
                                            (uint32_t)sizeof(ota_header_t) + got,
                                            package_total, &last_pct, &last_progress_ms);
        }
        http_client_cleanup(client);
        client = NULL;

        if (result != AICAM_OK || got != payload_size) {
            return remote_ota_fail(job, &client, NULL, &fsbl_stage, &flash_quiesced, &external_busy,
                                   fail_msg ? fail_msg : "incomplete download; slot not switched",
                                   AICAM_ERROR_NETWORK, is_last_try);
        }

        running_crc = remote_cmd_crc32_update(running_crc, fsbl_stage, payload_size);
        running_crc ^= 0xFFFFFFFFu;
        if (running_crc != header->fw_crc32) {
            return remote_ota_fail(job, &client, NULL, &fsbl_stage, &flash_quiesced, &external_busy,
                                   "CRC32 verification failed", AICAM_ERROR_CHECKSUM, is_last_try);
        }
        LOG_SVC_INFO("remote_cmd FSBL staged OK: %u bytes, CRC 0x%08X",
                     payload_size, running_crc);

        {
            cJSON *extra = cJSON_CreateObject();
            if (extra) {
                cJSON_AddNumberToObject(extra, "percent", 0);
                cJSON_AddNumberToObject(extra, "total", expected_written);
            }
            remote_cmd_publish_status(job, "writing", AICAM_TRUE, "flashing", extra);
            if (extra) {
                cJSON_Delete(extra);
            }
        }

        remote_cmd_ota_quiesce_for_flash();
        flash_quiesced = AICAM_TRUE;
        if (fw_type == FIRMWARE_AI_1 || fw_type == FIRMWARE_AI_2) {
            /* Single-slot XIP AI partition: unload model before erasing so a failed
             * transfer can never restart NPU inference against erased 0xFF flash. */
            ai_unload_model();
            g_rc.ota_ai_flash_touched = AICAM_TRUE;
        }
        if (ota_upgrade_begin(&handle, fw_type, &fw_header) != 0) {
            return remote_ota_fail(job, &client, NULL, &fsbl_stage, &flash_quiesced, &external_busy,
                                   "upgrade_begin failed", AICAM_ERROR, is_last_try);
        }

        last_pct = 0;
        last_progress_ms = (uint32_t)rtc_get_uptime_ms();
        page_pos = 0;
        while (written < expected_written) {
            uint32_t remain = expected_written - written;
            size_t n = (remain > REMOTE_CMD_READ_CHUNK) ? REMOTE_CMD_READ_CHUNK : remain;
            if (remote_cmd_ota_flash_write(&handle, fsbl_stage + written, n,
                                           page_buf, &page_pos) != 0) {
                fail_msg = "write chunk failed";
                result = AICAM_ERROR_IO;
                break;
            }
            written += (uint32_t)n;
            remote_cmd_publish_ota_progress(job, "writing", written, expected_written,
                                            &last_pct, &last_progress_ms);
        }
        if (result == AICAM_OK &&
            remote_cmd_ota_flash_flush(&handle, page_buf, &page_pos) != 0) {
            fail_msg = "write chunk failed";
            result = AICAM_ERROR_IO;
        }
        buffer_free(fsbl_stage);
        fsbl_stage = NULL;

        if (result != AICAM_OK || written != expected_written) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   fail_msg ? fail_msg : "flash write incomplete",
                                   result, is_last_try);
        }
    } else {
        http_client_cleanup(client);
        client = NULL;
        LOG_SVC_INFO("remote_cmd OTA erase-before-stream: type=%d pkg=%u",
                     (int)fw_type, package_total);

        {
            cJSON *extra = cJSON_CreateObject();
            if (extra) {
                cJSON_AddNumberToObject(extra, "percent", 0);
                cJSON_AddNumberToObject(extra, "total", expected_written);
            }
            remote_cmd_publish_status(job, "writing", AICAM_TRUE, "flashing", extra);
            if (extra) {
                cJSON_Delete(extra);
            }
        }
        remote_cmd_ota_quiesce_for_flash();
        flash_quiesced = AICAM_TRUE;
        if (fw_type == FIRMWARE_AI_1 || fw_type == FIRMWARE_AI_2) {
            /* Single-slot XIP AI partition: unload model before erasing so a failed
             * transfer can never restart NPU inference against erased 0xFF flash. */
            ai_unload_model();
            g_rc.ota_ai_flash_touched = AICAM_TRUE;
        }
        if (ota_upgrade_begin(&handle, fw_type, &fw_header) != 0) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   "upgrade_begin failed", AICAM_ERROR, is_last_try);
        }

        fail_msg = NULL;
        http_fail = AICAM_ERROR_IO;
        client = remote_cmd_ota_http_open(job->ota_url, &fail_msg, &http_fail);
        if (!client) {
            /* Slot already erased — never retry (would re-erase). */
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   fail_msg,
                                   (http_fail == AICAM_ERROR_NETWORK) ? AICAM_ERROR_IO
                                                                      : http_fail,
                                   AICAM_TRUE);
        }

        uint8_t hdr2[sizeof(ota_header_t)];
        if (remote_cmd_ota_read_header(client, hdr2, &fail_msg) != AICAM_OK) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   fail_msg, AICAM_ERROR_IO, AICAM_TRUE);
        }
        if (memcmp(hdr2, hdr_raw, sizeof(ota_header_t)) != 0) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   "header changed on re-GET",
                                   AICAM_ERROR_INVALID_DATA, AICAM_TRUE);
        }

        page_pos = 0;
        if (write_ota_header) {
            if (remote_cmd_ota_flash_write(&handle, hdr_raw, sizeof(ota_header_t),
                                           page_buf, &page_pos) != 0) {
                return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                       "write header failed", AICAM_ERROR_IO, AICAM_TRUE);
            }
            written = (uint32_t)sizeof(ota_header_t);
        }
        LOG_SVC_INFO("remote_cmd OTA streaming: write_header=%d expected=%u base=0x%x",
                     (int)write_ota_header, expected_written, handle.base_offset);
        last_pct = 0;
        last_progress_ms = (uint32_t)rtc_get_uptime_ms();
        remote_cmd_publish_ota_progress(job, "writing", written, expected_written,
                                        &last_pct, &last_progress_ms);

        chunk = buffer_calloc(1, REMOTE_CMD_READ_CHUNK);
        if (!chunk) {
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   "oom", AICAM_ERROR_NO_MEMORY, AICAM_TRUE);
        }

        int rd = 0;
        while ((rd = http_client_read(client, chunk, REMOTE_CMD_READ_CHUNK)) > 0) {
            if ((uint32_t)rd > (expected_written - written)) {
                fail_msg = "received more bytes than package size";
                result = AICAM_ERROR_INVALID_DATA;
                break;
            }
            running_crc = remote_cmd_crc32_update(running_crc, (const uint8_t *)chunk, (size_t)rd);
            if (remote_cmd_ota_flash_write(&handle, (const uint8_t *)chunk, (size_t)rd,
                                           page_buf, &page_pos) != 0) {
                fail_msg = "write chunk failed";
                result = AICAM_ERROR_IO;
                break;
            }
            written += (uint32_t)rd;
            remote_cmd_publish_ota_progress(job, "writing", written, expected_written,
                                            &last_pct, &last_progress_ms);
        }
        if (result == AICAM_OK &&
            remote_cmd_ota_flash_flush(&handle, page_buf, &page_pos) != 0) {
            fail_msg = "write chunk failed";
            result = AICAM_ERROR_IO;
        }
        buffer_free(chunk);
        chunk = NULL;
        http_client_cleanup(client);
        client = NULL;

        if (result != AICAM_OK || rd < 0) {
            aicam_result_t code = (result != AICAM_OK) ? result : AICAM_ERROR_IO;
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   fail_msg ? fail_msg : "HTTP read/write failed",
                                   code, AICAM_TRUE);
        }
        if (written != expected_written) {
            LOG_SVC_ERROR("remote_cmd OTA short write: got %u expected %u",
                          written, expected_written);
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   "incomplete download; slot not switched",
                                   AICAM_ERROR_IO, AICAM_TRUE);
        }

        running_crc ^= 0xFFFFFFFFu;
        if (running_crc != header->fw_crc32) {
            LOG_SVC_ERROR("remote_cmd OTA CRC mismatch: calc=0x%08X header=0x%08X",
                          running_crc, header->fw_crc32);
            return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                                   "CRC32 verification failed",
                                   AICAM_ERROR_CHECKSUM, AICAM_TRUE);
        }
    }

    if (remote_cmd_ota_verify_flash_crc(handle.base_offset, write_ota_header,
                                        payload_size, header->fw_crc32) != AICAM_OK) {
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "flash readback CRC failed; slot not switched",
                               AICAM_ERROR_CHECKSUM, AICAM_TRUE);
    }

    if (ota_upgrade_finish(&handle) != 0) {
        return remote_ota_fail(job, &client, NULL, NULL, &flash_quiesced, &external_busy,
                               "upgrade_finish failed", AICAM_ERROR, AICAM_TRUE);
    }

    /* Inverted NVS naming: ai_1_active == TRUE selects AI_2 (user slot). */
    if (fw_type == FIRMWARE_AI_2) {
        (void)json_config_set_ai_1_active(AICAM_TRUE);
    } else if (fw_type == FIRMWARE_AI_1) {
        (void)json_config_set_ai_1_active(AICAM_FALSE);
    }
    if (fw_type == FIRMWARE_WEB) {
        (void)web_recovery_reload_assets();
    }
    if (fw_type == FIRMWARE_WIFI) {
        wifi_mark_update_pending();
    }

    char ver[32] = {0};
    (void)ota_header_get_full_version(header, ver, sizeof(ver));
    if (!ver[0]) {
        snprintf(ver, sizeof(ver), "%u.%u.%u.%u",
                 header->fw_ver[0], header->fw_ver[1],
                 header->fw_ver[2], header->fw_ver[3]);
    }

    ota_report_nvs_t rpt;
    memset(&rpt, 0, sizeof(rpt));
    rpt.pending = 1;
    rpt.success = 1;
    rpt.fw_type = (uint8_t)fw_type;
    rpt.wake_tries = 0;
    strncpy(rpt.version, ver, sizeof(rpt.version) - 1);
    strncpy(rpt.request_id, job->request_id, sizeof(rpt.request_id) - 1);
    if (remote_cmd_save_ota_nvs(&rpt) != AICAM_OK) {
        LOG_SVC_WARN("OTA NVS pending flag write failed");
    }

    cJSON *extra = cJSON_CreateObject();
    if (extra) {
        cJSON_AddStringToObject(extra, "firmware_type", remote_cmd_fw_type_str(fw_type));
        cJSON_AddStringToObject(extra, "firmware_version", ver);
        cJSON_AddNumberToObject(extra, "bytes", written);
        cJSON_AddNumberToObject(extra, "total", expected_written);
        cJSON_AddNumberToObject(extra, "percent", 100);
    }

    if (!remote_cmd_is_lp_fast_wake()) {
        remote_cmd_clear_control_retain_if_idle();
        remote_cmd_publish_status(job, "rebooting", AICAM_TRUE,
                                  "OTA written; rebooting to confirm", extra);
        if (extra) {
            cJSON_Delete(extra);
        }
        /* Keep external_busy latched until HAL_NVIC_SystemReset() so no Web OTA
         * or bundle begin can race during the drain->reset window. */
        external_busy = AICAM_FALSE;
        /* Keep camera/AI stopped across the short drain->reset window. */
        g_rc.ota_stopped_camera = AICAM_FALSE;
        g_rc.ota_stopped_ai = AICAM_FALSE;
        remote_cmd_request_reboot_after_drain();
        return AICAM_OK;
    }

    /* LP fast-wake: restore helper no-ops; clear OTA mutex and finish. */
    if (flash_quiesced) {
        remote_cmd_ota_restore_after_flash();
        flash_quiesced = AICAM_FALSE;
    }
    ota_set_external_busy(AICAM_FALSE);
    external_busy = AICAM_FALSE;

    remote_cmd_clear_control_retain_if_idle();
    remote_cmd_publish_status(job, "done", AICAM_TRUE,
                              "OTA written; applies on next boot", extra);
    if (extra) {
        cJSON_Delete(extra);
    }
    return AICAM_OK;
}

static aicam_result_t remote_cmd_do_boot_report(remote_job_t *job)
{
    (void)job;
    if (!g_rc.ota_rpt_loaded) {
        remote_cmd_load_ota_nvs();
    }
    if (!g_rc.ota_rpt.pending) {
        return AICAM_OK;
    }

    char running[64] = {0};
    (void)core_system_get_version(running, sizeof(running));

    aicam_bool_t ok = g_rc.ota_rpt.success ? AICAM_TRUE : AICAM_FALSE;
    const char *message = "Running firmware after OTA reboot";
    /* APP slot rollback: NVS still says success, but running version differs. */
    if (ok && g_rc.ota_rpt.fw_type == (uint8_t)FIRMWARE_APP &&
        g_rc.ota_rpt.version[0] && running[0] &&
        strcmp(g_rc.ota_rpt.version, running) != 0) {
        ok = AICAM_FALSE;
        message = "OTA rolled back or version mismatch";
        LOG_SVC_WARN("remote_cmd boot_confirmed: expected %s running %s",
                     g_rc.ota_rpt.version, running);
    }

    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return AICAM_ERROR_NO_MEMORY;
    }
    cJSON_AddNumberToObject(o, "ver", 1);
    cJSON_AddStringToObject(o, "cmd", "ota_update");
    cJSON_AddStringToObject(o, "phase", ok ? "boot_confirmed" : "failed");
    if (g_rc.ota_rpt.request_id[0]) {
        cJSON_AddStringToObject(o, "request_id", g_rc.ota_rpt.request_id);
    }
    cJSON_AddBoolToObject(o, "success", ok ? 1 : 0);
    cJSON_AddNumberToObject(o, "code", ok ? 200 : 500);
    cJSON_AddStringToObject(o, "firmware_type",
                            remote_cmd_fw_type_str((FirmwareType)g_rc.ota_rpt.fw_type));
    cJSON_AddStringToObject(o, "firmware_version",
                            g_rc.ota_rpt.version[0] ? g_rc.ota_rpt.version : running);
    cJSON_AddStringToObject(o, "running_version", running);
    cJSON_AddStringToObject(o, "message", message);
    double ts = (double)rtc_get_timeStamp();
    cJSON_AddNumberToObject(o, "ts", ts);
    cJSON_AddNumberToObject(o, "timestamp", ts);
    cJSON *data = cJSON_CreateObject();
    if (data) {
        cJSON_AddStringToObject(data, "version", running);
        cJSON_AddStringToObject(data, "running_version", running);
        cJSON_AddStringToObject(data, "firmware_type",
                                remote_cmd_fw_type_str((FirmwareType)g_rc.ota_rpt.fw_type));
        cJSON_AddStringToObject(data, "firmware_version",
                                g_rc.ota_rpt.version[0] ? g_rc.ota_rpt.version : running);
        cJSON_AddNumberToObject(data, "percent", ok ? 100 : 0);
        cJSON_AddItemToObject(o, "data", data);
    }

    aicam_result_t pub = remote_cmd_publish_json(o);
    cJSON_Delete(o);
    if (pub != AICAM_OK) {
        LOG_SVC_WARN("remote_cmd boot_confirmed publish failed; keep ota_rpt.pending");
        return pub;
    }
    remote_cmd_drain_mqtt_outbox(3000u);
    remote_cmd_clear_ota_nvs();
    return AICAM_OK;
}

static aicam_result_t remote_cmd_do_capture(remote_job_t *job)
{
    LOG_SVC_INFO("Async capture command: enable_ai=%d, chunk_size=%u, store_to_sd=%d",
                 job->cap_enable_ai, job->cap_chunk_size, job->cap_store_to_sd);

    aicam_result_t res = system_service_capture_and_upload_mqtt(
        job->cap_enable_ai,
        job->cap_chunk_size,
        job->cap_store_to_sd,
        AICAM_CAPTURE_TRIGGER_REMOTE,
        NULL
    );

    if (res != AICAM_OK) {
        LOG_SVC_ERROR("Async capture command failed: %d", res);
    }

    cJSON *o = cJSON_CreateObject();
    if (o) {
        aicam_bool_t is_ok = (res == AICAM_OK) ? AICAM_TRUE : AICAM_FALSE;
        cJSON_AddNumberToObject(o, "ver", 1);
        cJSON_AddStringToObject(o, "cmd", "capture");
        cJSON_AddStringToObject(o, "phase", is_ok ? "done" : "failed");
        if (job->request_id[0]) {
            cJSON_AddStringToObject(o, "request_id", job->request_id);
        }
        cJSON_AddBoolToObject(o, "success", is_ok ? 1 : 0);
        cJSON_AddNumberToObject(o, "code", is_ok ? 200 : 500);
        cJSON_AddNumberToObject(o, "result_code", res);
        cJSON_AddStringToObject(o, "message",
                                is_ok ? "Command executed successfully"
                                      : "Command execution failed");
        double ts = (double)rtc_get_timeStamp();
        cJSON_AddNumberToObject(o, "ts", ts);
        cJSON_AddNumberToObject(o, "timestamp", ts);

        char *s = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (s) {
            mqtt_service_topic_config_t tc;
            const char *topic = job->response_topic[0] ? job->response_topic : NULL;
            int qos = 0;
            if (mqtt_service_get_topic_config(&tc) == AICAM_OK) {
                if (!topic && tc.data_report_topic[0]) {
                    topic = tc.data_report_topic;
                }
                qos = tc.data_report_qos;
            }
            if (topic) {
                remote_cmd_clear_control_retain_if_idle();
                (void)mqtt_service_publish_string(topic, s, qos, 0);
            } else {
                remote_cmd_clear_control_retain_if_idle();
            }
            buffer_free(s);
        } else {
            remote_cmd_clear_control_retain_if_idle();
        }
    } else {
        remote_cmd_clear_control_retain_if_idle();
    }
    return res;
}

static void remote_cmd_run_job(remote_job_t *job)
{
    if (!job) {
        return;
    }
    g_rc.active_type = job->type;

    switch (job->type) {
        case REMOTE_JOB_CONFIG_REPORT:
            (void)remote_cmd_do_config_report(job);
            break;
        case REMOTE_JOB_CONFIG_UPDATE:
            (void)remote_cmd_do_config_update(job);
            break;
        case REMOTE_JOB_OTA_UPDATE: {
            aicam_result_t ota_r = AICAM_ERROR;
            for (uint32_t try_n = 1; try_n <= REMOTE_CMD_OTA_HTTP_TRIES; try_n++) {
                aicam_bool_t is_last = (try_n == REMOTE_CMD_OTA_HTTP_TRIES) ? AICAM_TRUE : AICAM_FALSE;
                ota_r = remote_cmd_do_ota_update(job, is_last);
                if (ota_r == AICAM_OK) {
                    break;
                }
                if (!remote_cmd_ota_is_retryable(ota_r)) {
                    LOG_SVC_WARN("OTA fatal failure (%d), not retrying", (int)ota_r);
                    break;
                }
                if (!is_last) {
                    LOG_SVC_WARN("OTA attempt %u/%u failed (%d), retry in %u ms",
                                 (unsigned)try_n, (unsigned)REMOTE_CMD_OTA_HTTP_TRIES,
                                 (int)ota_r, (unsigned)REMOTE_CMD_OTA_RETRY_DELAY_MS);
                    osDelay(REMOTE_CMD_OTA_RETRY_DELAY_MS);
                }
            }
            (void)ota_r;
            break;
        }
        case REMOTE_JOB_BOOT_REPORT:
            (void)remote_cmd_do_boot_report(job);
            break;
        case REMOTE_JOB_CAPTURE:
            (void)remote_cmd_do_capture(job);
            break;
        case REMOTE_JOB_REBOOT:
            (void)remote_cmd_do_reboot(job);
            break;
        case REMOTE_JOB_CAPS_REPORT:
            (void)remote_cmd_do_caps_report(job);
            break;
        case REMOTE_JOB_PRESENCE_BIRTH:
            (void)remote_cmd_do_presence_birth(job);
            break;
        default:
            break;
    }

    g_rc.active_type = REMOTE_JOB_NONE;
    remote_cmd_job_end();
    remote_cmd_free_job(job);
    remote_cmd_maybe_reboot_after_drain();
}

static void remote_cmd_task(void *arg)
{
    (void)arg;
    for (;;) {
        remote_job_t *job = NULL;
        osStatus_t st = osMessageQueueGet(g_rc.queue, &job, NULL, osWaitForever);
        if (st != osOK || !job) {
            continue;
        }
        remote_cmd_run_job(job);
    }
}

static aicam_result_t remote_cmd_ensure_worker(void)
{
    if (g_rc.task) {
        return AICAM_OK;
    }
    if (g_rc.worker_mutex) {
        (void)osMutexAcquire(g_rc.worker_mutex, osWaitForever);
    }
    aicam_result_t res = AICAM_OK;
    if (!g_rc.task) {
        if (!g_rc.queue) {
            g_rc.queue = osMessageQueueNew(REMOTE_CMD_QUEUE_DEPTH, sizeof(remote_job_t *),
                                           &remote_cmd_queue_attr);
            if (!g_rc.queue) {
                res = AICAM_ERROR_NO_MEMORY;
            }
        }
        if (res == AICAM_OK) {
            const osThreadAttr_t attr = {
                .name = "remote_cmd",
                .stack_size = REMOTE_CMD_TASK_STACK,
                .stack_mem = remote_cmd_task_stack,
                .priority = REMOTE_CMD_TASK_PRIO
            };
            g_rc.task = osThreadNew(remote_cmd_task, NULL, &attr);
            if (!g_rc.task) {
                res = AICAM_ERROR;
            }
        }
    }
    if (g_rc.worker_mutex) {
        (void)osMutexRelease(g_rc.worker_mutex);
    }
    return res;
}

/* ==================== Public API ==================== */

aicam_result_t remote_cmd_init(void *config)
{
    (void)config;
    if (g_rc.state != SERVICE_STATE_UNINITIALIZED &&
        g_rc.state != SERVICE_STATE_SHUTDOWN) {
        return AICAM_OK;
    }
    osMutexId_t saved_mtx = g_rc.worker_mutex;
    osMessageQueueId_t saved_q = g_rc.queue;
    osThreadId_t saved_t = g_rc.task;
    memset(&g_rc, 0, sizeof(g_rc));
    g_rc.worker_mutex = saved_mtx ? saved_mtx : osMutexNew(NULL);
    g_rc.queue = saved_q;
    g_rc.task = saved_t;
    remote_cmd_load_cfg();
    remote_cmd_load_ota_nvs();
    g_rc.state = SERVICE_STATE_INITIALIZED;
    return AICAM_OK;
}

aicam_result_t remote_cmd_start(void)
{
    if (g_rc.state == SERVICE_STATE_UNINITIALIZED) {
        return AICAM_ERROR_NOT_INITIALIZED;
    }
    remote_cmd_load_cfg();
    if (!g_rc.ota_rpt_loaded) {
        remote_cmd_load_ota_nvs();
    }
    g_rc.submit_blocked = AICAM_FALSE;

    if (!g_rc.enable && !g_rc.ota_rpt.pending) {
        g_rc.state = SERVICE_STATE_RUNNING;
        return AICAM_OK;
    }

    aicam_result_t r = remote_cmd_ensure_worker();
    if (r != AICAM_OK) {
        return r;
    }
    g_rc.state = SERVICE_STATE_RUNNING;
    return AICAM_OK;
}

aicam_result_t remote_cmd_stop(void)
{
    g_rc.state = SERVICE_STATE_INITIALIZED;
    return AICAM_OK;
}

aicam_result_t remote_cmd_deinit(void)
{
    /* service_deinit() currently has no caller; leave worker alive to avoid
     * dropping live queue/thread handles via memset on a later init. */
    g_rc.state = SERVICE_STATE_SHUTDOWN;
    return AICAM_OK;
}

service_state_t remote_cmd_get_state(void)
{
    return g_rc.state;
}

void remote_cmd_reload_config(void)
{
    remote_cmd_load_cfg();
    if (g_rc.enable || g_rc.ota_rpt.pending) {
        (void)remote_cmd_ensure_worker();
    }
}

aicam_bool_t remote_cmd_is_enabled(void)
{
    return g_rc.enable;
}

aicam_bool_t remote_cmd_should_subscribe(void)
{
    if (!g_rc.ota_rpt_loaded) {
        remote_cmd_load_ota_nvs();
    }
    return (g_rc.enable || g_rc.ota_rpt.pending) ? AICAM_TRUE : AICAM_FALSE;
}

aicam_bool_t remote_cmd_is_busy(void)
{
    return (g_rc.pending_jobs > 0) ? AICAM_TRUE : AICAM_FALSE;
}

aicam_bool_t remote_cmd_ota_pending_report(void)
{
    if (!g_rc.ota_rpt_loaded) {
        remote_cmd_load_ota_nvs();
    }
    return g_rc.ota_rpt.pending ? AICAM_TRUE : AICAM_FALSE;
}

aicam_bool_t remote_cmd_ota_pending_should_wake(void)
{
    if (!g_rc.ota_rpt_loaded) {
        remote_cmd_load_ota_nvs();
    }
    if (!g_rc.ota_rpt.pending) {
        return AICAM_FALSE;
    }
    if (g_rc.ota_rpt.wake_tries >= REMOTE_CMD_OTA_RPT_WAKE_MAX) {
        LOG_SVC_WARN("ota_rpt pending but wake budget exhausted (%u)",
                     (unsigned)g_rc.ota_rpt.wake_tries);
        return AICAM_FALSE;
    }
    g_rc.ota_rpt.wake_tries++;
    (void)remote_cmd_save_ota_nvs(&g_rc.ota_rpt);
    return AICAM_TRUE;
}

aicam_result_t remote_cmd_submit(mqtt_control_cmd_t *cmd)
{
    if (!cmd) {
        return AICAM_ERROR_INVALID_PARAM;
    }

    if (!g_rc.enable) {
        LOG_SVC_WARN("remote_cmd rejected: remote_cmd_enable is off");
        return AICAM_ERROR_INVALID_STATE;
    }

    remote_job_type_t type = REMOTE_JOB_NONE;
    switch (cmd->cmd_type) {
        case MQTT_CMD_CONFIG_REPORT: type = REMOTE_JOB_CONFIG_REPORT; break;
        case MQTT_CMD_CONFIG_UPDATE: type = REMOTE_JOB_CONFIG_UPDATE; break;
        case MQTT_CMD_OTA_UPDATE:    type = REMOTE_JOB_OTA_UPDATE; break;
        case MQTT_CMD_REBOOT:        type = REMOTE_JOB_REBOOT; break;
        case MQTT_CMD_CAPS_REPORT:   type = REMOTE_JOB_CAPS_REPORT; break;
        default:
            return AICAM_ERROR_INVALID_PARAM;
    }

    if (remote_cmd_ensure_worker() != AICAM_OK) {
        return AICAM_ERROR;
    }

    remote_job_t *job = buffer_calloc(1, sizeof(*job));
    if (!job) {
        return AICAM_ERROR_NO_MEMORY;
    }
    job->type = type;
    job->from_retain = cmd->from_retain;
    strncpy(job->cmd_name, cmd->cmd_name, sizeof(job->cmd_name) - 1);
    strncpy(job->request_id, cmd->request_id, sizeof(job->request_id) - 1);
    if (cmd->reply_to[0]) {
        strncpy(job->response_topic, cmd->reply_to, sizeof(job->response_topic) - 1);
    }

    if (type == REMOTE_JOB_CONFIG_REPORT) {
        strncpy(job->sections_csv, cmd->params.config_report.sections_csv,
                sizeof(job->sections_csv) - 1);
    } else if (type == REMOTE_JOB_CONFIG_UPDATE) {
        job->owned_payload = cmd->params.config_update.config_json;
        job->owned_payload_len = cmd->params.config_update.config_json_len;
        cmd->params.config_update.config_json = NULL;
        cmd->params.config_update.config_json_len = 0;
    } else if (type == REMOTE_JOB_OTA_UPDATE) {
        strncpy(job->ota_url, cmd->params.ota_update.url, sizeof(job->ota_url) - 1);
        strncpy(job->firmware_type, cmd->params.ota_update.firmware_type,
                sizeof(job->firmware_type) - 1);
    } else if (type == REMOTE_JOB_REBOOT) {
        job->reboot_delay_sec = cmd->params.reboot.delay_seconds;
    }

    /* Atomically check submit_blocked and reserve a pending_jobs slot so
     * remote_cmd_before_sleep() cannot slip between check and enqueue. */
    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (g_rc.submit_blocked) {
            if (!primask) {
                __enable_irq();
            }
            LOG_SVC_WARN("remote_cmd rejected: submit blocked (entering sleep/reboot)");
            if (type == REMOTE_JOB_CONFIG_UPDATE && job->owned_payload) {
                cmd->params.config_update.config_json = job->owned_payload;
                cmd->params.config_update.config_json_len = job->owned_payload_len;
                job->owned_payload = NULL;
            }
            remote_cmd_free_job(job);
            return AICAM_ERROR_INVALID_STATE;
        }
        g_rc.pending_jobs++;
        if (!primask) {
            __enable_irq();
        }
    }

    if (osMessageQueuePut(g_rc.queue, &job, 0, 0) != osOK) {
        remote_cmd_job_end();
        if (type == REMOTE_JOB_CONFIG_UPDATE && job->owned_payload) {
            cmd->params.config_update.config_json = job->owned_payload;
            cmd->params.config_update.config_json_len = job->owned_payload_len;
            job->owned_payload = NULL;
        }
        remote_cmd_free_job(job);
        return AICAM_ERROR_BUSY;
    }
    return AICAM_OK;
}

aicam_result_t remote_cmd_submit_capture(const mqtt_control_cmd_t *cmd,
                                         const char *response_topic)
{
    if (!cmd || cmd->cmd_type != MQTT_CMD_CAPTURE) {
        return AICAM_ERROR_INVALID_PARAM;
    }
    /* LP fast-wake already captured and closed camera; reject immediately. */
    if (remote_cmd_is_lp_fast_wake()) {
        LOG_SVC_WARN("Capture command rejected: LP fast-wake path (camera closed)");
        return AICAM_ERROR_INVALID_STATE;
    }
    if (remote_cmd_ensure_worker() != AICAM_OK) {
        return AICAM_ERROR;
    }

    remote_job_t *job = buffer_calloc(1, sizeof(*job));
    if (!job) {
        return AICAM_ERROR_NO_MEMORY;
    }
    job->type = REMOTE_JOB_CAPTURE;
    job->from_retain = cmd->from_retain;
    strncpy(job->cmd_name, cmd->cmd_name[0] ? cmd->cmd_name : "capture",
            sizeof(job->cmd_name) - 1);
    strncpy(job->request_id, cmd->request_id, sizeof(job->request_id) - 1);
    job->cap_enable_ai = cmd->params.capture.enable_ai;
    job->cap_chunk_size = cmd->params.capture.chunk_size;
    job->cap_store_to_sd = cmd->params.capture.store_to_sd;
    if (response_topic && response_topic[0]) {
        strncpy(job->response_topic, response_topic, sizeof(job->response_topic) - 1);
    }

    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (g_rc.submit_blocked) {
            if (!primask) {
                __enable_irq();
            }
            LOG_SVC_WARN("Capture command rejected: submit blocked (entering sleep/reboot)");
            remote_cmd_free_job(job);
            return AICAM_ERROR_INVALID_STATE;
        }
        g_rc.pending_jobs++;
        if (!primask) {
            __enable_irq();
        }
    }

    if (osMessageQueuePut(g_rc.queue, &job, 0, 0) != osOK) {
        remote_cmd_job_end();
        remote_cmd_free_job(job);
        return AICAM_ERROR_BUSY;
    }
    return AICAM_OK;
}

void remote_cmd_allow_submits(void)
{
    if (!g_rc.reboot_pending) {
        g_rc.submit_blocked = AICAM_FALSE;
    }
}

aicam_result_t remote_cmd_before_sleep(void)
{
    if (g_rc.reboot_pending) {
        LOG_SVC_INFO("remote_cmd: reboot pending; aborting sleep");
        return AICAM_ERROR_TIMEOUT;
    }

    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (!g_rc.enable && g_rc.pending_jobs <= 0 && !g_rc.ota_rpt.pending) {
            g_rc.submit_blocked = AICAM_TRUE;
            if (!primask) {
                __enable_irq();
            }
            remote_cmd_drain_mqtt_outbox(1500u);
            return AICAM_OK;
        }
        if (!primask) {
            __enable_irq();
        }
    }

    if (g_rc.enable && mqtt_service_is_connected()) {
        if (g_rc.listen_ms == 0) {
            /* CT-Remote/1 §5.1 zero-wait retain path: only ensure SUBACK + brief
             * grace (usually already satisfied during the preceding image upload). */
            uint32_t t0 = (uint32_t)rtc_get_uptime_ms();
            while (!g_rc.suback_received &&
                   ((uint32_t)rtc_get_uptime_ms() - t0) < REMOTE_CMD_SUBACK_WAIT_MAX_MS) {
                if (g_rc.pending_jobs > 0 || g_rc.reboot_pending || g_rc.early_sleep_requested) {
                    break;
                }
                osDelay(25);
            }
            if (g_rc.suback_received && g_rc.pending_jobs == 0 &&
                !g_rc.reboot_pending && !g_rc.early_sleep_requested) {
                uint32_t since_sub = (uint32_t)rtc_get_uptime_ms() - g_rc.suback_tick_ms;
                if (since_sub < REMOTE_CMD_SUBACK_GRACE_MS) {
                    osDelay(REMOTE_CMD_SUBACK_GRACE_MS - since_sub);
                }
            }
        } else {
            uint32_t t0 = (uint32_t)rtc_get_uptime_ms();
            while (((uint32_t)rtc_get_uptime_ms() - t0) < g_rc.listen_ms) {
                if (g_rc.pending_jobs > 0 || g_rc.reboot_pending || g_rc.early_sleep_requested) {
                    break;
                }
                osDelay(50);
            }
        }
    }

    {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        g_rc.submit_blocked = AICAM_TRUE;
        if (!primask) {
            __enable_irq();
        }
    }
    osDelay(50);

    uint32_t t0 = (uint32_t)rtc_get_uptime_ms();
    while (g_rc.pending_jobs > 0) {
        uint32_t timeout = REMOTE_CMD_CFG_WAIT_MS;
        if (g_rc.active_type == REMOTE_JOB_OTA_UPDATE ||
            g_rc.pending_jobs > 1 ||
            g_rc.reboot_pending) {
            timeout = REMOTE_CMD_OTA_WAIT_MS;
        } else if (g_rc.active_type == REMOTE_JOB_CAPTURE) {
            timeout = REMOTE_CMD_CAP_WAIT_MS;
        }
        if (((uint32_t)rtc_get_uptime_ms() - t0) >= timeout) {
            break;
        }
        osDelay(50);
    }

    if (g_rc.pending_jobs > 0 || g_rc.reboot_pending) {
        LOG_SVC_WARN("remote_cmd still busy/rebooting (pending=%ld reboot=%d)",
                     (long)g_rc.pending_jobs, (int)g_rc.reboot_pending);
        return AICAM_ERROR_TIMEOUT;
    }
    /* Ensure any QoS>0 ACK / boot_confirmed / retain-clear clears the MQTT
     * outbox before U0 cuts power on deep sleep. */
    remote_cmd_drain_mqtt_outbox(3000u);
    return AICAM_OK;
}

aicam_result_t remote_cmd_try_boot_report(void)
{
    if (!g_rc.ota_rpt_loaded) {
        remote_cmd_load_ota_nvs();
    }
    if (!g_rc.ota_rpt.pending) {
        return AICAM_OK;
    }
    if (!mqtt_service_is_connected()) {
        return AICAM_ERROR;
    }
    if (remote_cmd_ensure_worker() != AICAM_OK) {
        return AICAM_ERROR;
    }

    remote_job_t *job = buffer_calloc(1, sizeof(*job));
    if (!job) {
        return AICAM_ERROR_NO_MEMORY;
    }
    job->type = REMOTE_JOB_BOOT_REPORT;
    strncpy(job->request_id, g_rc.ota_rpt.request_id, sizeof(job->request_id) - 1);
    remote_cmd_job_begin();
    if (osMessageQueuePut(g_rc.queue, &job, 0, 0) != osOK) {
        remote_cmd_job_end();
        remote_cmd_free_job(job);
        return AICAM_ERROR;
    }
    return AICAM_OK;
}

void remote_cmd_on_mqtt_connected(void)
{
    if (g_rc.reboot_pending) {
        return;
    }
    g_rc.suback_received = AICAM_FALSE;
    g_rc.early_sleep_requested = AICAM_FALSE;
    remote_cmd_allow_submits();
    (void)remote_cmd_try_boot_report();

    /* CT-Remote/1 §6.1: emit 1-shot Birth on state topic in always_online mode.
     * Deep-sleep LP wakes skip Birth completely (0 extra packets). */
    if (g_rc.enable &&
        !remote_cmd_is_lp_essential_wake() &&
        system_service_get_current_power_mode() != POWER_MODE_LOW_POWER &&
        remote_cmd_ensure_worker() == AICAM_OK) {
        remote_job_t *job = buffer_calloc(1, sizeof(*job));
        if (job) {
            job->type = REMOTE_JOB_PRESENCE_BIRTH;
            remote_cmd_job_begin();
            if (osMessageQueuePut(g_rc.queue, &job, 0, 0) != osOK) {
                remote_cmd_job_end();
                remote_cmd_free_job(job);
            }
        }
    }
}

void remote_cmd_on_mqtt_subscribed(void)
{
    g_rc.suback_tick_ms = (uint32_t)rtc_get_uptime_ms();
    g_rc.suback_received = AICAM_TRUE;
}

void remote_cmd_mark_retain_received(void)
{
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    g_rc.retain_gen++;
    g_rc.retain_dirty = AICAM_TRUE;
    if (!primask) {
        __enable_irq();
    }
}

void remote_cmd_clear_retain_now(void)
{
    uint32_t gen = g_rc.retain_gen;
    if (remote_cmd_clear_control_retain()) {
        uint32_t primask = __get_PRIMASK();
        __disable_irq();
        if (g_rc.retain_gen == gen) {
            g_rc.retain_dirty = AICAM_FALSE;
        }
        if (!primask) {
            __enable_irq();
        }
    }
}

void remote_cmd_notify_sleep_release(aicam_bool_t from_retain)
{
    (void)from_retain;
    g_rc.early_sleep_requested = AICAM_TRUE;
}

aicam_bool_t remote_cmd_try_begin_inline_sleep(void)
{
    uint32_t queued = 0;
    if (g_rc.queue) {
        queued = (uint32_t)osMessageQueueGetCount(g_rc.queue);
    }
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if (g_rc.submit_blocked || g_rc.reboot_pending ||
        g_rc.pending_jobs > 0 || queued > 0) {
        if (!primask) {
            __enable_irq();
        }
        return AICAM_FALSE;
    }
    g_rc.pending_jobs++;
    if (!primask) {
        __enable_irq();
    }
    return AICAM_TRUE;
}

void remote_cmd_end_inline_sleep(void)
{
    remote_cmd_job_end();
}

aicam_bool_t remote_cmd_is_duplicate_request_id(const char *request_id)
{
    if (!request_id || !request_id[0]) {
        return AICAM_FALSE;
    }
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    for (uint32_t i = 0; i < REMOTE_CMD_RECENT_RID_CAP; i++) {
        if (g_rc.recent_rids[i][0] && strcmp(g_rc.recent_rids[i], request_id) == 0) {
            if (!primask) {
                __enable_irq();
            }
            return AICAM_TRUE;
        }
    }
    if (!primask) {
        __enable_irq();
    }
    return AICAM_FALSE;
}

void remote_cmd_record_request_id(const char *request_id)
{
    if (!request_id || !request_id[0]) {
        return;
    }
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    for (uint32_t i = 0; i < REMOTE_CMD_RECENT_RID_CAP; i++) {
        if (g_rc.recent_rids[i][0] && strcmp(g_rc.recent_rids[i], request_id) == 0) {
            if (!primask) {
                __enable_irq();
            }
            return;
        }
    }
    strncpy(g_rc.recent_rids[g_rc.recent_rid_next], request_id,
            sizeof(g_rc.recent_rids[0]) - 1);
    g_rc.recent_rids[g_rc.recent_rid_next][sizeof(g_rc.recent_rids[0]) - 1] = '\0';
    g_rc.recent_rid_next = (g_rc.recent_rid_next + 1u) % REMOTE_CMD_RECENT_RID_CAP;
    if (!primask) {
        __enable_irq();
    }
}

void remote_cmd_publish_presence_mode_change(aicam_bool_t to_low_power)
{
    if (!g_rc.enable || !mqtt_service_is_connected()) {
        return;
    }
    if (to_low_power) {
        (void)remote_cmd_publish_presence_state("sleeping", "sleep_wakeup", AICAM_FALSE);
    } else {
        (void)remote_cmd_publish_presence_state("online", "always_online", AICAM_TRUE);
    }
}
