/**
 * @file http_ota_service.c
 * @brief Standalone HTTP/HTTPS OTA Version Management Service (CT-OTA/1)
 */

#include "http_ota_service.h"

#include "json_config_mgr.h"
#include "wake_scheduler.h"
#include "ota_service.h"
#include "ota_http_fetch.h"
#include "api_ota_module.h"
#include "http_client.h"
#include "webhook_service.h"
#include "communication_service.h"
#include "device_service.h"
#include "system_service.h"
#include "service_init.h"
#include "buffer_mgr.h"
#include "storage.h"
#include "drtc.h"
#include "wifi.h"
#include "board_hw.h"
#include "common_utils.h"
#include "version.h"
#include "cJSON.h"
#include "debug.h"
#include "cmsis_os2.h"
#include "tx_api.h"
#include "stm32n6xx_hal.h"
#if ENABLE_U0_MODULE
#include "u0_module.h"
#endif

#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

/* ==================== Constants ==================== */

#define HOTA_PROTO_ID                 "ct-ota/1"
#define HOTA_TASK_STACK_SIZE          (16u * 1024u)
#define HOTA_TASK_PRIO                osPriorityBelowNormal
#define HOTA_QUEUE_DEPTH              4u
#define HOTA_MAX_MANIFEST_BYTES       16384u
#define HOTA_URL_BUF_MAX              1024u
#define HOTA_RPT_URL_NVS_MAX          1024u
#define HOTA_MAX_REDIRECTS            5u
#define HOTA_MAX_PACKAGES             8u
#define HOTA_HTTP_CHECK_TIMEOUT_MS    20000
#define HOTA_HTTP_REPORT_TIMEOUT_MS   10000
#define HOTA_HTTP_PROGRESS_TIMEOUT_MS 4000
#define HOTA_HTTP_DL_TIMEOUT_MS       180000
#define HOTA_DEFER_MIN_SEC            60u
#define HOTA_DEFER_MAX_SEC            (7u * 86400u)
#define HOTA_DEFER_DEFAULT_SEC        1800u
#define HOTA_BOOT_RPT_MAX_TRIES       5u
#define HOTA_MAX_PKG_BYTES            (16u * 1024u * 1024u)
#define HOTA_COMP_COUNT               5u /* app, web, fsbl, wifi, ai */

#define NVS_KEY_HOTA_RPT              "hota/rpt"
#define NVS_KEY_HOTA_LAST             "hota/last"
#define NVS_KEY_HOTA_BL               "hota/bl"
#define HOTA_NVS_MAGIC                0x484F5441u /* 'HOTA' */

/* ==================== Persistent NVS Records ==================== */

typedef struct {
    uint32_t magic;
    uint8_t  active;
    uint8_t  wake_tries;
    uint8_t  fw_type;       /* FirmwareType */
    uint8_t  pkg_index;
    uint8_t  pkg_total;
    uint8_t  expected_slot; /* FIRMWARE_APP target slot (0/1), or 0xFF = N/A */
    char     req_id[64];
    char     release_id[64];
    char     from_version[32];
    char     to_version[32];
    char     hdr_version[32];    /* OTAU header version parsed from flashed image */
    char     version_scheme[16]; /* numeric / semver */
    char     report_url[HOTA_RPT_URL_NVS_MAX];
} hota_pending_rpt_nvs_t;

typedef struct {
    uint32_t magic;
    uint64_t last_check_at;
    char     last_action[16];
    int32_t  last_http_status;
    char     last_message[96];

    uint8_t  last_ota_valid;
    char     release_id[64];
    char     type[16];
    char     from_version[32];
    char     to_version[32];
    char     phase[24];
    int32_t  code;
    uint64_t ts;
} hota_last_nvs_t;

typedef struct {
    char    release_id[64];
    char    version[32];
    uint8_t fail_count;
    uint8_t blacklisted;
} hota_bl_entry_t;

typedef struct {
    uint32_t        magic;
    hota_bl_entry_t entries[HOTA_COMP_COUNT];
} hota_bl_nvs_t;

/* ==================== Worker Job ==================== */

typedef enum {
    HOTA_JOB_CHECK = 1,
    HOTA_JOB_BOOT_REPORT = 2,
} hota_job_kind_t;

typedef struct {
    hota_job_kind_t kind;
    char            trigger[16];
} hota_job_t;

/* ==================== Parsed Package & Policy ==================== */

typedef struct {
    char         type_str[16];
    FirmwareType fw_type;
    int          comp_idx;         /* 0..4 */
    int          exec_order;       /* 0=web, 1=ai, 2=wifi, 3=fsbl, 4=app */
    char         version[32];
    char         cur_version[32];
    char         hdr_version[32];  /* Parsed from OTAU header after install */
    char         version_scheme[16];
    char         url[HOTA_URL_BUF_MAX];
    uint64_t     size;
    char         sha256[65];
    aicam_bool_t has_reboot_field;
    aicam_bool_t reboot;
    aicam_bool_t auth_inherit;
} hota_pkg_t;

typedef struct {
    char         req_id[64];
    char         release_id[64];
    char         report_url[HOTA_URL_BUF_MAX];
    aicam_bool_t report_progress;
    uint8_t      progress_step_pct;
    uint16_t     progress_min_interval_sec;
    uint32_t     max_retries;
} hota_batch_ctx_t;

/* ==================== Static Memory (Zero TX Byte-Pool Heap) ==================== */

static uint8_t  s_hota_stack[HOTA_TASK_STACK_SIZE] ALIGN_32 IN_PSRAM;
static TX_QUEUE s_hota_queue_cb __attribute__((aligned(8)));
static uint8_t  s_hota_queue_mem[HOTA_QUEUE_DEPTH * sizeof(ULONG)] __attribute__((aligned(8)));
static const osMessageQueueAttr_t s_hota_queue_attr = {
    .name    = "hota_q",
    .cb_mem  = &s_hota_queue_cb,
    .cb_size = sizeof(s_hota_queue_cb),
    .mq_mem  = s_hota_queue_mem,
    .mq_size = sizeof(s_hota_queue_mem),
};
static TX_MUTEX s_hota_mutex_cb __attribute__((aligned(8)));
static const osMutexAttr_t s_hota_mutex_attr = {
    .name    = "hota_mtx",
    .cb_mem  = &s_hota_mutex_cb,
    .cb_size = sizeof(s_hota_mutex_cb),
};
/* Fast recursive mutex protecting in-memory/NVS state (rpt, last, bl, status,
 * queue accounting). Never held across network I/O, flash erase/write, or
 * osDelay. Lock order: g_hota.mutex BEFORE s_hota_state_mtx. Kept outside
 * g_hota so init's memset never clears it and pre-init queries stay safe. */
static TX_MUTEX s_hota_state_mtx_cb __attribute__((aligned(8)));
static const osMutexAttr_t s_hota_state_mtx_attr = {
    .name      = "hota_st",
    .attr_bits = osMutexRecursive,
    .cb_mem    = &s_hota_state_mtx_cb,
    .cb_size   = sizeof(s_hota_state_mtx_cb),
};
static osMutexId_t s_hota_state_mtx = NULL;
static TX_THREAD s_hota_thread_cb __attribute__((aligned(8)));

static void hota_state_lock(void)
{
    if (osKernelGetState() != osKernelRunning) return;
    if (!s_hota_state_mtx) {
        TX_INTERRUPT_SAVE_AREA
        TX_DISABLE
        if (!s_hota_state_mtx) {
            s_hota_state_mtx = osMutexNew(&s_hota_state_mtx_attr);
        }
        TX_RESTORE
    }
    if (s_hota_state_mtx) {
        (void)osMutexAcquire(s_hota_state_mtx, osWaitForever);
    }
}

static void hota_state_unlock(void)
{
    if (osKernelGetState() != osKernelRunning) return;
    if (s_hota_state_mtx) {
        (void)osMutexRelease(s_hota_state_mtx);
    }
}

/* ==================== Global Context ==================== */

static struct {
    aicam_bool_t         initialized;
    aicam_bool_t         running;
    service_state_t      svc_state;
    osMutexId_t          mutex;
    osMessageQueueId_t   queue;
    osThreadId_t         task;

    volatile aicam_bool_t busy;
    volatile uint32_t     queued_checks;
    volatile http_ota_run_state_t run_state;
    volatile uint8_t      percent;
    char                  active_type[16];
    char                  active_version[32];
    char                  active_release_id[64];

    aicam_bool_t          checked_this_boot;
    aicam_bool_t          boot_report_kicked;
    aicam_bool_t          lp_confirm_reboot_wake;
    aicam_bool_t          rpt_deferred_to_next_boot;
    uint32_t              req_seq;

    ota_http_quiesce_ctx_t quiesce;

    aicam_bool_t          nvs_loaded;
    hota_pending_rpt_nvs_t rpt;
    hota_last_nvs_t        last;
    hota_bl_nvs_t          bl;
} g_hota;

/* ==================== NVS State Persistence ==================== */

static void hota_load_nvs(void)
{
    hota_state_lock();
    if (g_hota.nvs_loaded) {
        hota_state_unlock();
        return;
    }

    hota_pending_rpt_nvs_t rpt_tmp;
    memset(&rpt_tmp, 0, sizeof(rpt_tmp));
    if (storage_nvs_read(NVS_USER, NVS_KEY_HOTA_RPT, &rpt_tmp, sizeof(rpt_tmp)) == (int)sizeof(rpt_tmp) &&
        rpt_tmp.magic == HOTA_NVS_MAGIC) {
        g_hota.rpt = rpt_tmp;
    } else {
        memset(&g_hota.rpt, 0, sizeof(g_hota.rpt));
        g_hota.rpt.magic = HOTA_NVS_MAGIC;
    }

    hota_last_nvs_t last_tmp;
    memset(&last_tmp, 0, sizeof(last_tmp));
    if (storage_nvs_read(NVS_USER, NVS_KEY_HOTA_LAST, &last_tmp, sizeof(last_tmp)) == (int)sizeof(last_tmp) &&
        last_tmp.magic == HOTA_NVS_MAGIC) {
        g_hota.last = last_tmp;
    } else {
        memset(&g_hota.last, 0, sizeof(g_hota.last));
        g_hota.last.magic = HOTA_NVS_MAGIC;
    }

    hota_bl_nvs_t bl_tmp;
    memset(&bl_tmp, 0, sizeof(bl_tmp));
    if (storage_nvs_read(NVS_USER, NVS_KEY_HOTA_BL, &bl_tmp, sizeof(bl_tmp)) == (int)sizeof(bl_tmp) &&
        bl_tmp.magic == HOTA_NVS_MAGIC) {
        g_hota.bl = bl_tmp;
    } else {
        memset(&g_hota.bl, 0, sizeof(g_hota.bl));
        g_hota.bl.magic = HOTA_NVS_MAGIC;
    }

    g_hota.nvs_loaded = AICAM_TRUE;
    hota_state_unlock();
}

static void hota_save_rpt(void)
{
    hota_state_lock();
    g_hota.rpt.magic = HOTA_NVS_MAGIC;
    (void)storage_nvs_write(NVS_USER, NVS_KEY_HOTA_RPT, &g_hota.rpt, sizeof(g_hota.rpt));
    hota_state_unlock();
}

static void hota_save_last(void)
{
    hota_state_lock();
    g_hota.last.magic = HOTA_NVS_MAGIC;
    (void)storage_nvs_write(NVS_USER, NVS_KEY_HOTA_LAST, &g_hota.last, sizeof(g_hota.last));
    hota_state_unlock();
}

static void hota_save_bl(void)
{
    hota_state_lock();
    g_hota.bl.magic = HOTA_NVS_MAGIC;
    (void)storage_nvs_write(NVS_USER, NVS_KEY_HOTA_BL, &g_hota.bl, sizeof(g_hota.bl));
    hota_state_unlock();
}

/* ==================== Component Mapping & Identity Helpers ==================== */

static const char *hota_fw_type_str(FirmwareType t)
{
    switch (t) {
        case FIRMWARE_APP:  return "app";
        case FIRMWARE_WEB:  return "web";
        case FIRMWARE_FSBL: return "fsbl";
        case FIRMWARE_WIFI: return "wifi";
        case FIRMWARE_AI_1:
        case FIRMWARE_AI_2: return "ai";
        default:            return "unknown";
    }
}

static aicam_bool_t hota_parse_comp_type(const char *s, FirmwareType *out_fw,
                                         int *out_idx, int *out_order)
{
    if (!s) return AICAM_FALSE;
    if (strcmp(s, "app") == 0) {
        if (out_fw) *out_fw = FIRMWARE_APP;
        if (out_idx) *out_idx = 0;
        if (out_order) *out_order = 4;
        return AICAM_TRUE;
    }
    if (strcmp(s, "web") == 0) {
        if (out_fw) *out_fw = FIRMWARE_WEB;
        if (out_idx) *out_idx = 1;
        if (out_order) *out_order = 0;
        return AICAM_TRUE;
    }
    if (strcmp(s, "fsbl") == 0 || strcmp(s, "bootloader") == 0) {
        if (out_fw) *out_fw = FIRMWARE_FSBL;
        if (out_idx) *out_idx = 2;
        if (out_order) *out_order = 3;
        return AICAM_TRUE;
    }
    if (strcmp(s, "wifi") == 0) {
        if (out_fw) *out_fw = FIRMWARE_WIFI;
        if (out_idx) *out_idx = 3;
        if (out_order) *out_order = 2;
        return AICAM_TRUE;
    }
    if (strcmp(s, "ai") == 0) {
        if (out_fw) *out_fw = FIRMWARE_AI_2;
        if (out_idx) *out_idx = 4;
        if (out_order) *out_order = 1;
        return AICAM_TRUE;
    }
    return AICAM_FALSE;
}

static int hota_comp_idx_of_fw(FirmwareType t)
{
    switch (t) {
        case FIRMWARE_APP:  return 0;
        case FIRMWARE_WEB:  return 1;
        case FIRMWARE_FSBL: return 2;
        case FIRMWARE_WIFI: return 3;
        case FIRMWARE_AI_1:
        case FIRMWARE_AI_2: return 4;
        default:            return 0;
    }
}

static aicam_bool_t hota_default_needs_reboot(FirmwareType t)
{
    return (t == FIRMWARE_APP || t == FIRMWARE_FSBL || t == FIRMWARE_WIFI)
               ? AICAM_TRUE : AICAM_FALSE;
}

static void hota_get_model_str(char *buf, size_t sz)
{
    if (OTA_DEVICE_MODEL == 0x3010u) {
        snprintf(buf, sz, "NE301");
    } else if (OTA_DEVICE_MODEL == 0x3020u) {
        snprintf(buf, sz, "NE302");
    } else {
        snprintf(buf, sz, "NE%04X", (unsigned)OTA_DEVICE_MODEL);
    }
}

static void hota_get_variant_str(char *buf, size_t sz)
{
#if defined(BOARD_PSRAM_SIZE) && (BOARD_PSRAM_SIZE == 64)
    const char *mem_tag = "64mb";
#else
    const char *mem_tag = "32mb";
#endif
    const char *board_tag = (board_is_ir() == AICAM_TRUE) ? "ir" : "std";
    snprintf(buf, sz, "%s-%s", mem_tag, board_tag);
}

static void hota_get_device_id(const device_info_config_t *info, char *out, size_t sz)
{
    if (info && info->serial_number[0] != '\0' &&
        strcmp(info->serial_number, "SN202500001") != 0) {
        snprintf(out, sz, "%s", info->serial_number);
        return;
    }
    if (info && info->mac_address[0] != '\0' &&
        strcmp(info->mac_address, "00:00:00:00:00:00") != 0) {
        size_t j = 0;
        for (size_t i = 0; info->mac_address[i] && j + 1 < sz; i++) {
            if (info->mac_address[i] != ':') {
                out[j++] = (char)toupper((unsigned char)info->mac_address[i]);
            }
        }
        out[j] = '\0';
        return;
    }
    {
        char model[16];
        hota_get_model_str(model, sizeof(model));
        snprintf(out, sz, "%s-UNKNOWN", model);
    }
}

static const char *hota_get_net_type_str(void)
{
    communication_type_info_t info;
    memset(&info, 0, sizeof(info));
    if (communication_get_current_type_info(&info) == AICAM_OK) {
        switch (info.type) {
            case COMM_TYPE_POE:      return "ethernet";
            case COMM_TYPE_WIFI:     return "wifi";
            case COMM_TYPE_CELLULAR: return "cellular";
            case COMM_TYPE_HALOW:    return "subghz";
            default:                 break;
        }
    }
    if (communication_is_type_connected(COMM_TYPE_POE))      return "ethernet";
    if (communication_is_type_connected(COMM_TYPE_WIFI))     return "wifi";
    if (communication_is_type_connected(COMM_TYPE_CELLULAR)) return "cellular";
    if (communication_is_type_connected(COMM_TYPE_HALOW))    return "subghz";
    return "other";
}

static void hota_get_power_info(const char **out_power, int *out_bat_pct)
{
    *out_power = "unknown";
    *out_bat_pct = -1;

    device_info_config_t *info = (device_info_config_t *)buffer_calloc(1, sizeof(device_info_config_t));
    if (!info) return;
    if (device_service_get_cached_info(info) == AICAM_OK) {
        if (strcasecmp(info->power_supply_type, "battery") == 0) {
            *out_power = "battery";
            int pct = (int)(info->battery_percent + 0.5f);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            *out_bat_pct = pct;
        } else if (info->power_supply_type[0] != '\0' && strcmp(info->power_supply_type, "-") != 0) {
            *out_power = "external";
            *out_bat_pct = -1;
        }
    }
    buffer_free(info);
}

static void hota_get_component_version(FirmwareType type, char *buf, size_t sz, char *slot_out)
{
    if (slot_out) *slot_out = '\0';
    if (!buf || sz == 0) return;
    snprintf(buf, sz, "0.0.0.0");

    if (type == FIRMWARE_WIFI) {
        if (wifi_get_running_version(buf, sz) != 0) {
            snprintf(buf, sz, "0.0.0.0");
        }
        return;
    }

    if (type == FIRMWARE_APP) {
        SystemState *st = ota_get_system_state();
        if (st && st->magic == SYS_MAGIC && slot_out) {
            int slot_idx = st->active_slot[FIRMWARE_APP];
            if (slot_idx != SLOT_A && slot_idx != SLOT_B) slot_idx = SLOT_A;
            *slot_out = (slot_idx == SLOT_A) ? 'A' : 'B';
        }
        /* Always report the compiled-in version of the currently executing APP
         * binary rather than SystemState's active_slot header: after
         * ota_switch_slot() flips active_slot (before reboot) or if FSBL rolls
         * back to the previous slot, FW_VERSION_STRING reflects what is truly
         * running on the CPU. */
        snprintf(buf, sz, "%s", FW_VERSION_STRING);
        return;
    }

    FirmwareType state_type = type;
    if (type == FIRMWARE_AI_1 || type == FIRMWARE_AI_2) {
        /* Inverted NVS naming: ai_1_active == TRUE selects AI_2 (user OTA model slot). */
        state_type = json_config_get_ai_1_active() ? FIRMWARE_AI_2 : FIRMWARE_AI_1;
    }

    SystemState *st = ota_get_system_state();
    if (st && st->magic == SYS_MAGIC) {
        int slot_idx = st->active_slot[state_type];
        if (slot_idx != SLOT_A && slot_idx != SLOT_B) slot_idx = SLOT_A;
        if (slot_out) *slot_out = (slot_idx == SLOT_A) ? 'A' : 'B';
        ota_version_to_string(st->slot[state_type][slot_idx].version, buf, sz);
        return;
    }
}

static aicam_bool_t hota_is_lp_fast_wake(void)
{
    power_mode_t pm = system_service_get_current_power_mode();
    wakeup_source_type_t ws = system_service_get_wakeup_source_type();
    return ((pm == POWER_MODE_LOW_POWER) &&
            system_service_requires_time_optimized_mode(ws))
               ? AICAM_TRUE : AICAM_FALSE;
}

/* ==================== Version Comparison ==================== */

static void hota_parse_numeric_ver(const char *s, uint32_t parts[4])
{
    parts[0] = parts[1] = parts[2] = parts[3] = 0;
    if (!s) return;
    while (*s == ' ' || *s == 'v' || *s == 'V') s++;
    int idx = 0;
    while (*s && idx < 4) {
        if (!isdigit((unsigned char)*s)) break;
        uint32_t v = 0;
        while (isdigit((unsigned char)*s)) {
            v = v * 10u + (uint32_t)(*s - '0');
            s++;
        }
        parts[idx++] = v;
        if (*s == '.') {
            s++;
        } else {
            break;
        }
    }
}

static int hota_cmp_version_numeric(const char *a, const char *b)
{
    uint32_t pa[4], pb[4];
    hota_parse_numeric_ver(a, pa);
    hota_parse_numeric_ver(b, pb);
    for (int i = 0; i < 4; i++) {
        if (pa[i] != pb[i]) return (pa[i] > pb[i]) ? 1 : -1;
    }
    return 0;
}

static int hota_cmp_version_semver(const char *a, const char *b)
{
    int base = hota_cmp_version_numeric(a, b);
    if (base != 0) return base;
    /* Pre-release suffix ("-alpha", "-rc1") sorts before release (no '-'). */
    const char *da = a ? strchr(a, '-') : NULL;
    const char *db = b ? strchr(b, '-') : NULL;
    if (!da && !db) return 0;
    if (!da && db)  return 1;
    if (da && !db)  return -1;
    return strcmp(da + 1, db + 1);
}

static int hota_cmp_version(const char *scheme, const char *target, const char *current)
{
    if (scheme && strcmp(scheme, "semver") == 0) {
        return hota_cmp_version_semver(target, current);
    }
    if (scheme && strcmp(scheme, "hash") == 0) {
        if (!target || !current) return 1;
        return (strcasecmp(target, current) == 0) ? 0 : 1;
    }
    return hota_cmp_version_numeric(target, current);
}

/* ==================== URL & Auth Helpers ==================== */

static aicam_bool_t hota_is_https(const char *url)
{
    return (url && strncasecmp(url, "https://", 8) == 0) ? AICAM_TRUE : AICAM_FALSE;
}

static void hota_redact_url_for_log(const char *url, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!url || !url[0]) return;
    const char *q = strpbrk(url, "?#");
    if (!q) {
        snprintf(out, out_sz, "%s", url);
        return;
    }
    size_t prefix = (size_t)(q - url);
    if (prefix + 5u > out_sz) {
        prefix = (out_sz > 5u) ? (out_sz - 5u) : 0u;
    }
    memcpy(out, url, prefix);
    snprintf(out + prefix, out_sz - prefix, "?...");
}

static aicam_bool_t hota_build_auth_header(const http_ota_config_t *cfg,
                                           char *out, size_t out_sz)
{
    if (!cfg || !out || out_sz == 0) return AICAM_FALSE;
    out[0] = '\0';
    if (cfg->secret[0] == '\0' || strcmp(cfg->auth_type, "none") == 0) {
        return AICAM_FALSE;
    }
    if (strcmp(cfg->auth_type, "bearer") == 0) {
        snprintf(out, out_sz, "Bearer %s", cfg->secret);
        return AICAM_TRUE;
    }
    if (strcmp(cfg->auth_type, "basic") == 0) {
        snprintf(out, out_sz, "Basic %s", cfg->secret);
        return AICAM_TRUE;
    }
    if (strcmp(cfg->auth_type, "custom") == 0) {
        snprintf(out, out_sz, "%s", cfg->secret);
        return AICAM_TRUE;
    }
    return AICAM_FALSE;
}

static const network_tls_config_t *hota_prepare_tls(const char *url,
                                                    network_tls_config_t *tls_cfg,
                                                    char **custom_ca_out)
{
    *custom_ca_out = NULL;
    if (!hota_is_https(url)) return NULL;

    memset(tls_cfg, 0, sizeof(*tls_cfg));
    char *ca_data = NULL;
    size_t ca_len = 0;
    if (json_config_get_http_ota_ca_cert(&ca_data, &ca_len) == AICAM_OK &&
        ca_data && ca_len > 0) {
        tls_cfg->ca_data = ca_data;
        tls_cfg->ca_len = ca_len + 1;
        *custom_ca_out = ca_data;
    } else {
        if (ca_data) buffer_free(ca_data);
        tls_cfg->ca_data = (char *)webhook_service_get_builtin_ca_bundle();
        tls_cfg->ca_len = 0;
    }
    tls_cfg->is_verify_hostname = 0;
    return tls_cfg;
}

static void hota_build_user_agent(char *ua, size_t sz)
{
    char model[32] = {0};
    char app_ver[32] = {0};
    hota_get_model_str(model, sizeof(model));
    hota_get_component_version(FIRMWARE_APP, app_ver, sizeof(app_ver), NULL);
    snprintf(ua, sz, "CT-OTA/1.0 (%s; %s)", model, app_ver);
}

/* ==================== HTTP JSON POST Helper ==================== */

static aicam_result_t hota_http_post_json(const http_ota_config_t *cfg,
                                          const char *url,
                                          const char *json_body,
                                          int timeout_ms,
                                          aicam_bool_t allow_retry,
                                          int *out_status,
                                          int *out_retry_after,
                                          char **out_resp_body)
{
    if (out_status) *out_status = 0;
    if (out_retry_after) *out_retry_after = -1;
    if (out_resp_body) *out_resp_body = NULL;

    if (!url || !url[0] || !json_body) return AICAM_ERROR_INVALID_PARAM;

    char *cur_url = (char *)buffer_calloc(1, HOTA_URL_BUF_MAX);
    char *next_url = (char *)buffer_calloc(1, HOTA_URL_BUF_MAX);
    if (!cur_url || !next_url) {
        buffer_free(cur_url);
        buffer_free(next_url);
        return AICAM_ERROR_NO_MEMORY;
    }
    snprintf(cur_url, HOTA_URL_BUF_MAX, "%s", url);

    char auth_hdr[HTTP_OTA_SECRET_MAX_LEN + 32];
    aicam_bool_t has_auth = hota_build_auth_header(cfg, auth_hdr, sizeof(auth_hdr));
    char ua[96];
    hota_build_user_agent(ua, sizeof(ua));
    int body_len = (int)strlen(json_body);

    aicam_result_t res = AICAM_ERROR_NETWORK;

    for (uint32_t hop = 0; hop <= HOTA_MAX_REDIRECTS; hop++) {
        network_tls_config_t tls_cfg;
        char *custom_ca = NULL;
        const network_tls_config_t *tls_ptr = hota_prepare_tls(cur_url, &tls_cfg, &custom_ca);

        http_client_config_t hc = {
            .url          = cur_url,
            .method       = HTTP_METHOD_POST,
            .post_data    = json_body,
            .post_len     = body_len,
            .user_agent   = ua,
            .content_type = "application/json",
            .timeout_ms   = timeout_ms,
            .buffer_size  = 2048,
            .tls_config   = tls_ptr,
        };

        http_client_handle_t client = http_client_init(&hc);
        if (!client) {
            if (custom_ca) buffer_free(custom_ca);
            res = AICAM_ERROR_NO_MEMORY;
            break;
        }
        if (has_auth && (hop == 0 || ota_http_same_origin(url, cur_url))) {
            (void)http_client_set_header(client, "Authorization", auth_hdr);
        }

        int perf_r = http_client_perform(client);
        if (perf_r != 0 && allow_retry) {
            LOG_SVC_WARN("[HTTP_OTA] POST perform failed (%d), retrying once in 1s", perf_r);
            osDelay(1000);
            perf_r = http_client_perform(client);
        }
        if (perf_r != 0) {
            http_client_cleanup(client);
            if (custom_ca) buffer_free(custom_ca);
            res = AICAM_ERROR_NETWORK;
            break;
        }

        int status = http_client_get_status_code(client);
        int retry_after = http_client_get_retry_after(client);

        if ((status == 307 || status == 308) && hop < HOTA_MAX_REDIRECTS) {
            const char *loc = http_client_get_location(client);
            aicam_bool_t ok = ota_http_resolve_url(cur_url, loc, next_url, HOTA_URL_BUF_MAX,
                                                   AICAM_TRUE, NULL);
            http_client_cleanup(client);
            if (custom_ca) buffer_free(custom_ca);
            if (!ok) {
                res = AICAM_ERROR_NETWORK;
                break;
            }
            memcpy(cur_url, next_url, HOTA_URL_BUF_MAX);
            continue;
        }

        if (out_status) *out_status = status;
        if (out_retry_after) *out_retry_after = retry_after;

        if (out_resp_body && status == 200) {
            char *buf = (char *)buffer_calloc(1, HOTA_MAX_MANIFEST_BYTES + 1);
            if (!buf) {
                http_client_cleanup(client);
                if (custom_ca) buffer_free(custom_ca);
                res = AICAM_ERROR_NO_MEMORY;
                break;
            }
            size_t total = 0;
            int rd = 0;
            while (total < HOTA_MAX_MANIFEST_BYTES &&
                   (rd = http_client_read(client, buf + total,
                                          (int)(HOTA_MAX_MANIFEST_BYTES - total))) > 0) {
                total += (size_t)rd;
            }
            if (rd < 0) {
                buffer_free(buf);
                http_client_cleanup(client);
                if (custom_ca) buffer_free(custom_ca);
                LOG_SVC_WARN("[HTTP_OTA] POST body read error (%d after %u bytes)", rd, (unsigned)total);
                res = AICAM_ERROR_NETWORK;
                break;
            }
            if (total == HOTA_MAX_MANIFEST_BYTES) {
                char extra = 0;
                int more = http_client_read(client, &extra, 1);
                if (more != 0) {
                    buffer_free(buf);
                    http_client_cleanup(client);
                    if (custom_ca) buffer_free(custom_ca);
                    LOG_SVC_WARN("[HTTP_OTA] Manifest response exceeds %u bytes (or read err=%d)",
                                 (unsigned)HOTA_MAX_MANIFEST_BYTES, more);
                    res = (more < 0) ? AICAM_ERROR_NETWORK : AICAM_ERROR_INVALID_DATA;
                    break;
                }
            }
            buf[total] = '\0';
            *out_resp_body = buf;
        }

        http_client_cleanup(client);
        if (custom_ca) buffer_free(custom_ca);
        res = AICAM_OK;
        break;
    }

    buffer_free(cur_url);
    buffer_free(next_url);
    return res;
}

/* ==================== Report POST Helper (Strictly Non-Fatal) ==================== */

static aicam_bool_t hota_send_report_ex(const http_ota_config_t *cfg,
                                        const char *report_url,
                                        const char *req_id,
                                        const char *release_id,
                                        int pkg_index, int pkg_total,
                                        const char *comp_type,
                                        const char *from_ver, const char *to_ver,
                                        const char *phase,
                                        int percent,
                                        uint64_t bytes_done, uint64_t bytes_total,
                                        aicam_bool_t success, int code,
                                        const char *message,
                                        int timeout_ms,
                                        aicam_bool_t allow_retry)
{
    if (!report_url || !report_url[0]) return AICAM_FALSE;

    device_info_config_t *dev_info = (device_info_config_t *)buffer_calloc(1, sizeof(device_info_config_t));
    if (!dev_info) return AICAM_FALSE;
    (void)json_config_get_device_info_config(dev_info);
    char device_id[64] = {0};
    char model[32] = {0};
    hota_get_device_id(dev_info, device_id, sizeof(device_id));
    hota_get_model_str(model, sizeof(model));
    buffer_free(dev_info);
    dev_info = NULL;

    cJSON *root = cJSON_CreateObject();
    if (!root) return AICAM_FALSE;

    cJSON_AddStringToObject(root, "proto", HOTA_PROTO_ID);
    if (req_id && req_id[0]) cJSON_AddStringToObject(root, "req_id", req_id);
    cJSON_AddStringToObject(root, "device_id", device_id);
    cJSON_AddStringToObject(root, "model", model);
    if (release_id && release_id[0]) cJSON_AddStringToObject(root, "release_id", release_id);
    if (pkg_total > 0) {
        cJSON_AddNumberToObject(root, "pkg_index", pkg_index);
        cJSON_AddNumberToObject(root, "pkg_total", pkg_total);
    }
    if (comp_type && comp_type[0]) cJSON_AddStringToObject(root, "type", comp_type);
    if (from_ver && from_ver[0]) cJSON_AddStringToObject(root, "from_version", from_ver);
    if (to_ver && to_ver[0]) cJSON_AddStringToObject(root, "to_version", to_ver);
    cJSON_AddStringToObject(root, "phase", phase ? phase : "failed");
    if (percent >= 0) cJSON_AddNumberToObject(root, "percent", percent);
    if (bytes_total > 0) {
        cJSON_AddNumberToObject(root, "bytes_done", (double)bytes_done);
        cJSON_AddNumberToObject(root, "bytes_total", (double)bytes_total);
    }
    cJSON_AddBoolToObject(root, "success", success ? 1 : 0);
    cJSON_AddNumberToObject(root, "code", code);
    if (message && message[0]) cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "ts", (double)rtc_get_timeStamp());

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return AICAM_FALSE;

    int http_status = 0;
    aicam_result_t r = hota_http_post_json(cfg, report_url, body,
                                           timeout_ms, allow_retry,
                                           &http_status, NULL, NULL);
    cJSON_free(body);

    if (r == AICAM_OK && http_status >= 200 && http_status < 300) {
        LOG_SVC_INFO("[HTTP_OTA] report phase=%s type=%s pct=%d code=%d -> HTTP %d",
                     phase ? phase : "?", comp_type ? comp_type : "-",
                     percent, code, http_status);
        return AICAM_TRUE;
    }
    LOG_SVC_WARN("[HTTP_OTA] report phase=%s non-fatal failure (r=%d http=%d)",
                 phase ? phase : "?", (int)r, http_status);
    return AICAM_FALSE;
}

static aicam_bool_t hota_send_report(const http_ota_config_t *cfg,
                                     const char *report_url,
                                     const char *req_id,
                                     const char *release_id,
                                     int pkg_index, int pkg_total,
                                     const char *comp_type,
                                     const char *from_ver, const char *to_ver,
                                     const char *phase,
                                     int percent,
                                     uint64_t bytes_done, uint64_t bytes_total,
                                     aicam_bool_t success, int code,
                                     const char *message)
{
    return hota_send_report_ex(cfg, report_url, req_id, release_id,
                               pkg_index, pkg_total, comp_type, from_ver, to_ver,
                               phase, percent, bytes_done, bytes_total,
                               success, code, message,
                               HOTA_HTTP_REPORT_TIMEOUT_MS, AICAM_TRUE);
}

static void hota_record_last_ota(const char *release_id, const char *comp_type,
                                 const char *from_ver, const char *to_ver,
                                 const char *phase, int code)
{
    hota_state_lock();
    hota_load_nvs();
    g_hota.last.last_ota_valid = 1;
    snprintf(g_hota.last.release_id, sizeof(g_hota.last.release_id), "%s",
             release_id ? release_id : "");
    snprintf(g_hota.last.type, sizeof(g_hota.last.type), "%s",
             comp_type ? comp_type : "");
    snprintf(g_hota.last.from_version, sizeof(g_hota.last.from_version), "%s",
             from_ver ? from_ver : "");
    snprintf(g_hota.last.to_version, sizeof(g_hota.last.to_version), "%s",
             to_ver ? to_ver : "");
    snprintf(g_hota.last.phase, sizeof(g_hota.last.phase), "%s",
             phase ? phase : "");
    g_hota.last.code = code;
    g_hota.last.ts = rtc_get_timeStamp();
    hota_save_last();
    hota_state_unlock();
}

static void hota_record_check_meta(const char *action, int http_status, const char *msg)
{
    hota_state_lock();
    hota_load_nvs();
    g_hota.last.last_check_at = rtc_get_timeStamp();
    snprintf(g_hota.last.last_action, sizeof(g_hota.last.last_action), "%s",
             action ? action : "");
    g_hota.last.last_http_status = http_status;
    snprintf(g_hota.last.last_message, sizeof(g_hota.last.last_message), "%s",
             msg ? msg : "");
    hota_save_last();
    hota_state_unlock();
}

/* ==================== Anti-Loop Blacklist ==================== */

static aicam_bool_t hota_bl_is_suppressed(int comp_idx, const char *release_id,
                                          const char *version)
{
    if (comp_idx < 0 || comp_idx >= (int)HOTA_COMP_COUNT) return AICAM_FALSE;
    hota_state_lock();
    hota_load_nvs();
    const hota_bl_entry_t *e = &g_hota.bl.entries[comp_idx];
    aicam_bool_t suppressed = AICAM_FALSE;
    if (e->blacklisted &&
        strcmp(e->release_id, release_id ? release_id : "") == 0 &&
        strcmp(e->version, version ? version : "") == 0) {
        suppressed = AICAM_TRUE;
    }
    hota_state_unlock();
    return suppressed;
}

static void hota_bl_record_failure(int comp_idx, const char *release_id,
                                   const char *version, uint32_t max_retries,
                                   aicam_bool_t force_immediate)
{
    if (comp_idx < 0 || comp_idx >= (int)HOTA_COMP_COUNT) return;
    if (max_retries == 0) max_retries = 3u;
    hota_state_lock();
    hota_load_nvs();
    hota_bl_entry_t *e = &g_hota.bl.entries[comp_idx];
    if (strcmp(e->release_id, release_id ? release_id : "") != 0 ||
        strcmp(e->version, version ? version : "") != 0) {
        memset(e, 0, sizeof(*e));
        snprintf(e->release_id, sizeof(e->release_id), "%s", release_id ? release_id : "");
        snprintf(e->version, sizeof(e->version), "%s", version ? version : "");
    }
    if (e->fail_count < 255) e->fail_count++;
    if (force_immediate || e->fail_count >= max_retries) {
        e->blacklisted = 1;
        LOG_SVC_WARN("[HTTP_OTA] Blacklisted comp=%d rel=%s ver=%s (fails=%u/%u force=%d)",
                     comp_idx, e->release_id, e->version,
                     (unsigned)e->fail_count, (unsigned)max_retries, (int)force_immediate);
    }
    hota_save_bl();
    hota_state_unlock();
}

static void hota_bl_clear_component(int comp_idx)
{
    if (comp_idx < 0 || comp_idx >= (int)HOTA_COMP_COUNT) return;
    hota_state_lock();
    hota_load_nvs();
    if (g_hota.bl.entries[comp_idx].fail_count != 0 ||
        g_hota.bl.entries[comp_idx].blacklisted != 0 ||
        g_hota.bl.entries[comp_idx].version[0] != '\0') {
        memset(&g_hota.bl.entries[comp_idx], 0, sizeof(hota_bl_entry_t));
        hota_save_bl();
    }
    hota_state_unlock();
}

/* ==================== Manifest Field Matching Helpers ==================== */

static aicam_bool_t hota_match_str_or_array(cJSON *item, const char *actual)
{
    if (!item || cJSON_IsNull(item)) return AICAM_TRUE; /* omitted = wildcard */
    if (!actual) return AICAM_FALSE;
    if (cJSON_IsString(item)) {
        if (item->valuestring[0] == '\0') return AICAM_TRUE;
        return (strcasecmp(item->valuestring, actual) == 0) ? AICAM_TRUE : AICAM_FALSE;
    }
    if (cJSON_IsArray(item)) {
        int n = cJSON_GetArraySize(item);
        if (n == 0) return AICAM_TRUE;
        for (int i = 0; i < n; i++) {
            cJSON *el = cJSON_GetArrayItem(item, i);
            if (cJSON_IsString(el) && strcasecmp(el->valuestring, actual) == 0) {
                return AICAM_TRUE;
            }
        }
        return AICAM_FALSE;
    }
    return AICAM_FALSE;
}

/* ==================== Single Package Download & Flash (Shared Engine) ==================== */

typedef struct {
    const http_ota_config_t *cfg;
    const hota_batch_ctx_t  *batch;
    const hota_pkg_t        *pkg;
    int                      pkg_index;
    int                      pkg_total;
    aicam_bool_t             can_mid_progress;
    uint32_t                 last_rpt_pct;
    uint64_t                 last_rpt_ms;
} hota_progress_ctx_t;

static void hota_fetch_progress_cb(ota_http_stage_t stage,
                                   uint32_t done_bytes,
                                   uint32_t total_bytes,
                                   void *user_ctx)
{
    hota_progress_ctx_t *pc = (hota_progress_ctx_t *)user_ctx;
    if (!pc || total_bytes == 0) return;

    aicam_bool_t is_fsbl = (pc->pkg->fw_type == FIRMWARE_FSBL) ? AICAM_TRUE : AICAM_FALSE;

    if (stage == OTA_HTTP_STAGE_VERIFYING) {
        uint8_t vpct = is_fsbl ? 75u : 99u;
        hota_state_lock();
        g_hota.run_state = HTTP_OTA_STATE_VERIFYING;
        g_hota.percent = vpct;
        hota_state_unlock();
        if (vpct > pc->last_rpt_pct) pc->last_rpt_pct = vpct;
        (void)hota_send_report_ex(pc->cfg, pc->batch->report_url, pc->batch->req_id,
                                  pc->batch->release_id, pc->pkg_index, pc->pkg_total,
                                  pc->pkg->type_str, pc->pkg->cur_version, pc->pkg->version,
                                  "verifying", vpct, total_bytes, total_bytes,
                                  AICAM_TRUE, 200, "Verifying checksum",
                                  HOTA_HTTP_PROGRESS_TIMEOUT_MS, AICAM_FALSE);
        return;
    }

    uint8_t pct = 0;
    if (is_fsbl) {
        if (stage == OTA_HTTP_STAGE_DOWNLOADING) {
            pct = (uint8_t)(((uint64_t)done_bytes * 75u) / total_bytes);
            if (pct > 75u) pct = 75u;
        } else {
            pct = (uint8_t)(75u + (((uint64_t)done_bytes * 24u) / total_bytes));
            if (pct > 99u) pct = 99u;
        }
    } else {
        pct = (uint8_t)(((uint64_t)done_bytes * 98u) / total_bytes);
        if (pct > 98u) pct = 98u;
    }

    hota_state_lock();
    g_hota.run_state = HTTP_OTA_STATE_DOWNLOADING;
    g_hota.percent = pct;
    hota_state_unlock();

    if (pc->can_mid_progress &&
        done_bytes > 0 &&
        pct >= pc->last_rpt_pct + pc->batch->progress_step_pct &&
        (rtc_get_uptime_ms() - pc->last_rpt_ms) >=
            (uint64_t)pc->batch->progress_min_interval_sec * 1000u) {
        pc->last_rpt_pct = pct;
        pc->last_rpt_ms = rtc_get_uptime_ms();
        const char *phase_str = (stage == OTA_HTTP_STAGE_WRITING && is_fsbl)
                                    ? "writing" : "downloading";
        (void)hota_send_report_ex(pc->cfg, pc->batch->report_url, pc->batch->req_id,
                                  pc->batch->release_id, pc->pkg_index, pc->pkg_total,
                                  pc->pkg->type_str, pc->pkg->cur_version, pc->pkg->version,
                                  phase_str, pct, done_bytes, total_bytes,
                                  AICAM_TRUE, 200,
                                  (stage == OTA_HTTP_STAGE_WRITING && is_fsbl)
                                      ? "Writing firmware" : "Downloading firmware",
                                  HOTA_HTTP_PROGRESS_TIMEOUT_MS, AICAM_FALSE);
    }
}

static aicam_result_t hota_install_package(const http_ota_config_t *cfg,
                                           const hota_batch_ctx_t *batch,
                                           const hota_pkg_t *pkg,
                                           int pkg_index, int pkg_total,
                                           int *out_code,
                                           char *out_msg, size_t out_msg_sz,
                                           char *out_hdr_ver, size_t out_hdr_ver_sz)
{
    *out_code = 500;
    snprintf(out_msg, out_msg_sz, "internal error");
    if (out_hdr_ver && out_hdr_ver_sz > 0) out_hdr_ver[0] = '\0';

    hota_state_lock();
    g_hota.run_state = HTTP_OTA_STATE_DOWNLOADING;
    g_hota.percent = 0;
    snprintf(g_hota.active_type, sizeof(g_hota.active_type), "%s", pkg->type_str);
    snprintf(g_hota.active_version, sizeof(g_hota.active_version), "%s", pkg->version);
    snprintf(g_hota.active_release_id, sizeof(g_hota.active_release_id), "%s", batch->release_id);
    hota_state_unlock();

    /* Single-TLS safety: suppress mid-download progress POST whenever
     * report_url uses HTTPS (an http:// download URL may still 3xx-redirect
     * to https://, so avoiding a nested TLS handshake protects MbedTLS heap). */
    hota_progress_ctx_t pctx = {
        .cfg              = cfg,
        .batch            = batch,
        .pkg              = pkg,
        .pkg_index        = pkg_index,
        .pkg_total        = pkg_total,
        .can_mid_progress = (batch->report_progress && batch->report_url[0] != '\0' &&
                             !hota_is_https(batch->report_url))
                                ? AICAM_TRUE : AICAM_FALSE,
        .last_rpt_pct     = 0,
        .last_rpt_ms      = rtc_get_uptime_ms(),
    };

    char auth_hdr[HTTP_OTA_SECRET_MAX_LEN + 32];
    aicam_bool_t has_auth = pkg->auth_inherit ? hota_build_auth_header(cfg, auth_hdr, sizeof(auth_hdr))
                                              : AICAM_FALSE;
    char ua[96];
    hota_build_user_agent(ua, sizeof(ua));

    /* Always load custom CA if present — even if initial pkg->url is http://,
     * a 3xx redirect may switch to https://. */
    char *ca_data = NULL;
    size_t ca_len = 0;
    if (json_config_get_http_ota_ca_cert(&ca_data, &ca_len) != AICAM_OK ||
        !ca_data || ca_len == 0) {
        if (ca_data) { buffer_free(ca_data); ca_data = NULL; }
        ca_len = 0;
    }

    ota_http_fetch_params_t fp = {
        .url               = pkg->url,
        .fw_type           = pkg->fw_type,
        .expected_sha256   = pkg->sha256[0] ? pkg->sha256 : NULL,
        .expected_size     = pkg->size,
        .max_package_bytes = HOTA_MAX_PKG_BYTES,
        .auth_header       = has_auth ? auth_hdr : NULL,
        .auth_same_origin  = AICAM_TRUE,
        .custom_ca_data    = ca_data,
        .custom_ca_len     = ca_len,
        .user_agent        = ua,
        .timeout_ms        = HOTA_HTTP_DL_TIMEOUT_MS,
        .allow_downgrade   = AICAM_TRUE,
        .min_version       = 0,
        .progress_cb       = hota_fetch_progress_cb,
        .progress_ctx      = &pctx,
    };

    ota_http_fetch_result_t fres;
    aicam_result_t r = ota_http_fetch_and_flash(&fp, &g_hota.quiesce, &fres);
    if (ca_data) {
        buffer_free(ca_data);
        ca_data = NULL;
    }

    *out_code = fres.http_code;
    snprintf(out_msg, out_msg_sz, "%s", fres.message);
    if (out_hdr_ver && out_hdr_ver_sz > 0 && fres.version[0] != '\0') {
        snprintf(out_hdr_ver, out_hdr_ver_sz, "%s", fres.version);
    }
    if (r == AICAM_OK) {
        hota_state_lock();
        g_hota.percent = 100;
        hota_state_unlock();
    }
    return r;
}

/* ==================== Build Check-In Request JSON ==================== */

static char *hota_build_checkin_json(const http_ota_config_t *cfg,
                                     const char *req_id,
                                     const char *trigger)
{
    device_info_config_t *dev_info = (device_info_config_t *)buffer_calloc(1, sizeof(device_info_config_t));
    if (!dev_info) return NULL;
    (void)json_config_get_device_info_config(dev_info);

    char device_id[64] = {0};
    char model[32] = {0};
    char variant[32] = {0};
    hota_get_device_id(dev_info, device_id, sizeof(device_id));
    hota_get_model_str(model, sizeof(model));
    hota_get_variant_str(variant, sizeof(variant));

    const char *power_str = "unknown";
    int bat_pct = -1;
    hota_get_power_info(&power_str, &bat_pct);

    power_mode_t pm = system_service_get_current_power_mode();
    uint64_t now_ts = rtc_get_timeStamp();
    aicam_bool_t time_synced = (now_ts > 1700000000ULL) ? AICAM_TRUE : AICAM_FALSE;

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        buffer_free(dev_info);
        return NULL;
    }

    cJSON_AddStringToObject(root, "proto", HOTA_PROTO_ID);
    cJSON_AddStringToObject(root, "req_id", req_id);
    cJSON_AddStringToObject(root, "trigger", trigger ? trigger : "scheduled");

    cJSON *dev = cJSON_CreateObject();
    cJSON_AddStringToObject(dev, "device_id", device_id);
    cJSON_AddStringToObject(dev, "model", model);
    cJSON_AddStringToObject(dev, "hw_rev",
                            dev_info->hardware_version[0] ? dev_info->hardware_version : board_hw_version_str());
    cJSON_AddStringToObject(dev, "variant", variant);
    if (dev_info->serial_number[0]) cJSON_AddStringToObject(dev, "sn", dev_info->serial_number);
    if (dev_info->mac_address[0])   cJSON_AddStringToObject(dev, "mac", dev_info->mac_address);
    buffer_free(dev_info);
    dev_info = NULL;

    cJSON_AddStringToObject(dev, "channel", cfg->channel[0] ? cfg->channel : "stable");
    cJSON_AddStringToObject(dev, "connectivity",
                            (pm == POWER_MODE_LOW_POWER) ? "sleep_wakeup" : "always_online");
    cJSON_AddStringToObject(dev, "power", power_str);
    cJSON_AddNumberToObject(dev, "battery_pct", bat_pct);
    cJSON_AddStringToObject(dev, "net_type", hota_get_net_type_str());
    cJSON_AddNumberToObject(dev, "uptime_s", (double)(rtc_get_uptime_ms() / 1000u));
    cJSON_AddBoolToObject(dev, "time_synced", time_synced ? 1 : 0);
    cJSON_AddItemToObject(root, "device", dev);

    cJSON *comps = cJSON_CreateObject();
    static const FirmwareType kTypes[HOTA_COMP_COUNT] = {
        FIRMWARE_APP, FIRMWARE_WEB, FIRMWARE_FSBL, FIRMWARE_WIFI, FIRMWARE_AI_2
    };
    for (unsigned i = 0; i < HOTA_COMP_COUNT; i++) {
        char ver[32] = {0};
        char slot_ch = '\0';
        hota_get_component_version(kTypes[i], ver, sizeof(ver),
                                   (kTypes[i] == FIRMWARE_APP) ? &slot_ch : NULL);
        cJSON *co = cJSON_CreateObject();
        cJSON_AddStringToObject(co, "version", ver);
        if (slot_ch != '\0') {
            char slot_s[2] = { slot_ch, '\0' };
            cJSON_AddStringToObject(co, "slot", slot_s);
        }
        cJSON_AddItemToObject(comps, hota_fw_type_str(kTypes[i]), co);
    }
    cJSON_AddItemToObject(root, "components", comps);

    cJSON *caps = cJSON_CreateObject();
    cJSON *types_arr = cJSON_CreateArray();
    cJSON_AddItemToArray(types_arr, cJSON_CreateString("app"));
    cJSON_AddItemToArray(types_arr, cJSON_CreateString("web"));
    cJSON_AddItemToArray(types_arr, cJSON_CreateString("fsbl"));
    cJSON_AddItemToArray(types_arr, cJSON_CreateString("wifi"));
    cJSON_AddItemToArray(types_arr, cJSON_CreateString("ai"));
    cJSON_AddItemToObject(caps, "types", types_arr);

    cJSON *fmts = cJSON_CreateArray();
    cJSON_AddItemToArray(fmts, cJSON_CreateString("otau"));
    cJSON_AddItemToObject(caps, "formats", fmts);

    cJSON *vsch = cJSON_CreateArray();
    cJSON_AddItemToArray(vsch, cJSON_CreateString("numeric"));
    cJSON_AddItemToArray(vsch, cJSON_CreateString("semver"));
    cJSON_AddItemToObject(caps, "version_schemes", vsch);

    cJSON *siga = cJSON_CreateArray();
    cJSON_AddItemToArray(siga, cJSON_CreateString("embedded"));
    cJSON_AddItemToObject(caps, "sig_algs", siga);

    cJSON_AddNumberToObject(caps, "max_pkg_bytes", (double)HOTA_MAX_PKG_BYTES);
    cJSON_AddBoolToObject(caps, "rollback_capable", 1);
    cJSON_AddBoolToObject(caps, "resume_supported", 0);
    cJSON_AddStringToObject(caps, "progress_report", "percent");
    cJSON_AddItemToObject(root, "capabilities", caps);

    hota_state_lock();
    hota_load_nvs();
    if (g_hota.last.last_ota_valid) {
        cJSON *lo = cJSON_CreateObject();
        cJSON_AddStringToObject(lo, "release_id", g_hota.last.release_id);
        cJSON_AddStringToObject(lo, "type", g_hota.last.type);
        cJSON_AddStringToObject(lo, "from_version", g_hota.last.from_version);
        cJSON_AddStringToObject(lo, "to_version", g_hota.last.to_version);
        cJSON_AddStringToObject(lo, "phase", g_hota.last.phase);
        cJSON_AddNumberToObject(lo, "code", g_hota.last.code);
        cJSON_AddNumberToObject(lo, "ts", (double)g_hota.last.ts);
        cJSON_AddItemToObject(root, "last_ota", lo);
    }
    hota_state_unlock();

    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

/* ==================== Core Check-In & Upgrade Executor ==================== */

static uint32_t hota_clamp_defer_sec(uint32_t sec)
{
    if (sec < HOTA_DEFER_MIN_SEC) return HOTA_DEFER_MIN_SEC;
    if (sec > HOTA_DEFER_MAX_SEC) return HOTA_DEFER_MAX_SEC;
    return sec;
}

static void hota_save_pending_rpt(const hota_batch_ctx_t *batch,
                                  const hota_pkg_t *rp,
                                  int pkg_index, int pkg_total)
{
    if (!batch || !rp) return;
    hota_state_lock();
    hota_load_nvs();
    memset(&g_hota.rpt, 0, sizeof(g_hota.rpt));
    g_hota.rpt.magic = HOTA_NVS_MAGIC;
    g_hota.rpt.active = 1;
    g_hota.rpt.wake_tries = 0;
    g_hota.rpt.fw_type = (uint8_t)rp->fw_type;
    g_hota.rpt.pkg_index = (uint8_t)pkg_index;
    g_hota.rpt.pkg_total = (uint8_t)pkg_total;
    g_hota.rpt.expected_slot = 0xFFu;
    if (rp->fw_type == FIRMWARE_APP) {
        SystemState *st = get_system_state();
        if (st) {
            g_hota.rpt.expected_slot = st->active_slot[FIRMWARE_APP];
        }
    }
    snprintf(g_hota.rpt.req_id, sizeof(g_hota.rpt.req_id), "%s", batch->req_id);
    snprintf(g_hota.rpt.release_id, sizeof(g_hota.rpt.release_id), "%s", batch->release_id);
    snprintf(g_hota.rpt.from_version, sizeof(g_hota.rpt.from_version), "%s", rp->cur_version);
    snprintf(g_hota.rpt.to_version, sizeof(g_hota.rpt.to_version), "%s", rp->version);
    snprintf(g_hota.rpt.hdr_version, sizeof(g_hota.rpt.hdr_version), "%s", rp->hdr_version);
    snprintf(g_hota.rpt.version_scheme, sizeof(g_hota.rpt.version_scheme), "%s", rp->version_scheme);
    snprintf(g_hota.rpt.report_url, sizeof(g_hota.rpt.report_url), "%.*s",
             (int)(sizeof(g_hota.rpt.report_url) - 1), batch->report_url);
    /* Prevent same-boot premature evaluation (e.g. partial batch failure without immediate reboot). */
    g_hota.rpt_deferred_to_next_boot = AICAM_TRUE;
    hota_save_rpt();
    hota_state_unlock();
}

static aicam_result_t hota_execute_check_locked(const char *trigger, uint32_t wait_net_ms)
{
    aicam_result_t final_ret = AICAM_ERROR;
    aicam_bool_t claimed_ota_busy = AICAM_FALSE;
    aicam_bool_t keeping_reboot_state = AICAM_FALSE;
    aicam_bool_t do_full_speed_reset = AICAM_FALSE;

    http_ota_config_t *cfg = NULL;
    hota_batch_ctx_t *batch = NULL;
    hota_pkg_t *cand = NULL;
    hota_pkg_t *plan = NULL;
    device_info_config_t *dev_info = NULL;
    char *req_body = NULL;
    char *resp_body = NULL;
    cJSON *root = NULL;

    cfg = (http_ota_config_t *)buffer_calloc(1, sizeof(http_ota_config_t));
    if (!cfg) {
        final_ret = AICAM_ERROR_NO_MEMORY;
        goto cleanup;
    }
    if (json_config_get_http_ota_config(cfg) != AICAM_OK) {
        final_ret = AICAM_ERROR;
        goto cleanup;
    }

    aicam_bool_t is_manual = (trigger && strcmp(trigger, "manual") == 0)
                                 ? AICAM_TRUE : AICAM_FALSE;
    if (!is_manual && !cfg->enable) {
        final_ret = AICAM_OK;
        goto cleanup;
    }
    if (cfg->url[0] == '\0') {
        hota_record_check_meta("error", 0, "OTA server URL not configured");
        final_ret = AICAM_ERROR_INVALID_PARAM;
        goto cleanup;
    }

    /* Wait for uplink network (STA / PoE / Cellular / HaLow) if needed. */
    if (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE)) {
        if (wait_net_ms == 0) {
            hota_record_check_meta("error", 0, "Network not connected");
            final_ret = AICAM_ERROR_NETWORK;
            goto cleanup;
        }
        uint64_t t0 = rtc_get_uptime_ms();
        while (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE) &&
               !service_is_ready(SERVICE_READY_NETIF_ALL_FAILED, AICAM_TRUE) &&
               (rtc_get_uptime_ms() - t0) < wait_net_ms) {
            osDelay(200);
        }
        if (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE)) {
            hota_record_check_meta("error", 0, "Network wait timeout");
            final_ret = AICAM_ERROR_NETWORK;
            goto cleanup;
        }
    }

    hota_state_lock();
    g_hota.checked_this_boot = AICAM_TRUE;
    g_hota.run_state = HTTP_OTA_STATE_CHECKING;
    g_hota.percent = 0;
    g_hota.active_type[0] = '\0';
    g_hota.active_version[0] = '\0';
    g_hota.active_release_id[0] = '\0';
    g_hota.req_seq++;
    uint32_t seq_val = g_hota.req_seq;
    hota_state_unlock();

    char req_id[64];
    snprintf(req_id, sizeof(req_id), "chk-%lu-%lu",
             (unsigned long)rtc_get_timeStamp(), (unsigned long)seq_val);

    req_body = hota_build_checkin_json(cfg, req_id, trigger);
    if (!req_body) {
        final_ret = AICAM_ERROR_NO_MEMORY;
        goto cleanup;
    }

    {
        char safe_url[128];
        hota_redact_url_for_log(cfg->url, safe_url, sizeof(safe_url));
        LOG_SVC_INFO("[HTTP_OTA] Check-In POST %s (trigger=%s req_id=%s)",
                     safe_url, trigger ? trigger : "scheduled", req_id);
    }

    int http_status = 0;
    int retry_after = -1;
    aicam_result_t r = hota_http_post_json(cfg, cfg->url, req_body,
                                           HOTA_HTTP_CHECK_TIMEOUT_MS, AICAM_TRUE,
                                           &http_status, &retry_after, &resp_body);
    cJSON_free(req_body);
    req_body = NULL;

    if (r != AICAM_OK) {
        LOG_SVC_WARN("[HTTP_OTA] Check-In network error (%d)", (int)r);
        hota_record_check_meta("error", 0, "HTTP request failed");
        final_ret = r;
        goto cleanup;
    }

    if (http_status == 204) {
        LOG_SVC_INFO("[HTTP_OTA] Check-In -> 204 No Content (up to date)");
        hota_record_check_meta("none", 204, "Up to date");
        final_ret = AICAM_OK;
        goto cleanup;
    }

    if (http_status == 429) {
        uint32_t delay = (retry_after > 0) ? (uint32_t)retry_after : HOTA_DEFER_DEFAULT_SEC;
        delay = hota_clamp_defer_sec(delay);
        uint64_t now_ts = rtc_get_timeStamp();
        if (now_ts > 0) {
            wake_scheduler_set_ota_defer(now_ts + delay);
        }
        char msg[64];
        snprintf(msg, sizeof(msg), "Rate limited (429), deferred %lu s", (unsigned long)delay);
        LOG_SVC_WARN("[HTTP_OTA] %s", msg);
        hota_record_check_meta("defer", 429, msg);
        final_ret = AICAM_OK;
        goto cleanup;
    }

    if (http_status == 401 || http_status == 403) {
        LOG_SVC_ERROR("[HTTP_OTA] Auth rejected (HTTP %d)", http_status);
        hota_record_check_meta("error", http_status, "Authentication failed");
        final_ret = AICAM_ERROR;
        goto cleanup;
    }

    if (http_status != 200 || !resp_body) {
        char msg[64];
        snprintf(msg, sizeof(msg), "Unexpected HTTP %d", http_status);
        LOG_SVC_WARN("[HTTP_OTA] %s", msg);
        hota_record_check_meta("error", http_status, msg);
        final_ret = AICAM_ERROR;
        goto cleanup;
    }

    root = cJSON_Parse(resp_body);
    buffer_free(resp_body);
    resp_body = NULL;
    if (!root || !cJSON_IsObject(root)) {
        LOG_SVC_ERROR("[HTTP_OTA] Malformed JSON response");
        hota_record_check_meta("error", 200, "Malformed JSON manifest");
        final_ret = AICAM_ERROR_INVALID_DATA;
        goto cleanup;
    }

    cJSON *proto_j = cJSON_GetObjectItem(root, "proto");
    cJSON *action_j = cJSON_GetObjectItem(root, "action");
    if (!cJSON_IsString(proto_j) || strcmp(proto_j->valuestring, HOTA_PROTO_ID) != 0 ||
        !cJSON_IsString(action_j)) {
        LOG_SVC_ERROR("[HTTP_OTA] Invalid proto or missing action");
        hota_record_check_meta("error", 200, "Invalid proto or missing action");
        final_ret = AICAM_ERROR_INVALID_DATA;
        goto cleanup;
    }

    /* Heap-allocate batch context (contains 1024-byte report_url) */
    batch = (hota_batch_ctx_t *)buffer_calloc(1, sizeof(hota_batch_ctx_t));
    if (!batch) {
        final_ret = AICAM_ERROR_NO_MEMORY;
        goto cleanup;
    }
    snprintf(batch->req_id, sizeof(batch->req_id), "%s", req_id);
    cJSON *rid_j = cJSON_GetObjectItem(root, "req_id");
    if (cJSON_IsString(rid_j) && rid_j->valuestring[0]) {
        snprintf(batch->req_id, sizeof(batch->req_id), "%s", rid_j->valuestring);
    }
    cJSON *rel_j = cJSON_GetObjectItem(root, "release_id");
    if (cJSON_IsString(rel_j) && rel_j->valuestring[0]) {
        snprintf(batch->release_id, sizeof(batch->release_id), "%s", rel_j->valuestring);
    }
    batch->progress_step_pct = 20u;
    batch->progress_min_interval_sec = 3u;
    batch->max_retries = 3u;

    uint32_t policy_next_sec = 0;
    uint32_t policy_jitter_sec = 0;
    cJSON *pol = cJSON_GetObjectItem(root, "policy");
    if (cJSON_IsObject(pol)) {
        cJSON *it;
        it = cJSON_GetObjectItem(pol, "next_check_sec");
        if (cJSON_IsNumber(it) && it->valuedouble > 0) policy_next_sec = (uint32_t)it->valuedouble;
        it = cJSON_GetObjectItem(pol, "jitter_sec");
        if (cJSON_IsNumber(it) && it->valuedouble > 0) policy_jitter_sec = (uint32_t)it->valuedouble;
        it = cJSON_GetObjectItem(pol, "report_url");
        if (cJSON_IsString(it) && it->valuestring[0]) {
            (void)ota_http_resolve_url(cfg->url, it->valuestring,
                                       batch->report_url, sizeof(batch->report_url),
                                       AICAM_TRUE, NULL);
        }
        it = cJSON_GetObjectItem(pol, "report_progress");
        if (cJSON_IsBool(it)) batch->report_progress = cJSON_IsTrue(it) ? AICAM_TRUE : AICAM_FALSE;
        it = cJSON_GetObjectItem(pol, "progress_step_pct");
        if (cJSON_IsNumber(it) && it->valueint >= 5 && it->valueint <= 50) {
            batch->progress_step_pct = (uint8_t)it->valueint;
        }
        it = cJSON_GetObjectItem(pol, "progress_min_interval_sec");
        if (cJSON_IsNumber(it) && it->valueint >= 1 && it->valueint <= 60) {
            batch->progress_min_interval_sec = (uint16_t)it->valueint;
        }
    }

    const char *action = action_j->valuestring;
    uint64_t now_ts = rtc_get_timeStamp();

    if (strcmp(action, "none") == 0) {
        if (policy_next_sec > 0 && now_ts > 0) {
            uint32_t d = hota_clamp_defer_sec(policy_next_sec);
            wake_scheduler_set_ota_defer(now_ts + d);
        }
        LOG_SVC_INFO("[HTTP_OTA] action=none (up to date)");
        hota_record_check_meta("none", 200, "Up to date");
        final_ret = AICAM_OK;
        goto cleanup;
    }

    if (strcmp(action, "defer") == 0) {
        uint32_t delay = (policy_next_sec > 0) ? policy_next_sec : HOTA_DEFER_DEFAULT_SEC;
        delay = hota_clamp_defer_sec(delay);
        if (policy_jitter_sec > 0) {
            dev_info = (device_info_config_t *)buffer_calloc(1, sizeof(device_info_config_t));
            if (dev_info) {
                (void)json_config_get_device_info_config(dev_info);
                char dev_id[64] = {0};
                hota_get_device_id(dev_info, dev_id, sizeof(dev_id));
                uint32_t h = 2166136261u;
                for (const unsigned char *p = (const unsigned char *)dev_id; *p; p++) {
                    h ^= *p;
                    h *= 16777619u;
                }
                delay += (h % policy_jitter_sec);
                delay = hota_clamp_defer_sec(delay);
            }
        }
        if (now_ts > 0) {
            wake_scheduler_set_ota_defer(now_ts + delay);
        }
        char msg[64];
        snprintf(msg, sizeof(msg), "Deferred %lu s by server", (unsigned long)delay);
        LOG_SVC_INFO("[HTTP_OTA] action=defer (%s)", msg);
        hota_record_check_meta("defer", 200, msg);
        final_ret = AICAM_OK;
        goto cleanup;
    }

    if (strcmp(action, "upgrade") != 0) {
        LOG_SVC_WARN("[HTTP_OTA] Unknown action '%s'", action);
        hota_record_check_meta("error", 200, "Unknown action");
        final_ret = AICAM_ERROR_INVALID_DATA;
        goto cleanup;
    }

    /* ---- action == "upgrade": secondary anti-misflash identity guards ---- */
    dev_info = (device_info_config_t *)buffer_calloc(1, sizeof(device_info_config_t));
    if (!dev_info) {
        final_ret = AICAM_ERROR_NO_MEMORY;
        goto cleanup;
    }
    (void)json_config_get_device_info_config(dev_info);
    char model_str[32] = {0};
    char variant_str[32] = {0};
    hota_get_model_str(model_str, sizeof(model_str));
    hota_get_variant_str(variant_str, sizeof(variant_str));
    const char *hw_rev_str = dev_info->hardware_version[0]
                                 ? dev_info->hardware_version : board_hw_version_str();

    if (!hota_match_str_or_array(cJSON_GetObjectItem(root, "model"), model_str) ||
        !hota_match_str_or_array(cJSON_GetObjectItem(root, "hw_rev"), hw_rev_str) ||
        !hota_match_str_or_array(cJSON_GetObjectItem(root, "variant"), variant_str)) {
        LOG_SVC_WARN("[HTTP_OTA] Manifest model/hw_rev/variant mismatch — rejected (422)");
        (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                               0, 0, "", "", "", "failed", 0, 0, 0,
                               AICAM_FALSE, 422, "Device model/hw_rev/variant mismatch");
        hota_record_check_meta("error", 200, "Model/HW/variant mismatch");
        final_ret = AICAM_ERROR_INVALID_DATA;
        goto cleanup;
    }
    buffer_free(dev_info);
    dev_info = NULL;

    /* ---- Evaluate constraints ---- */
    uint64_t server_time = 0;
    cJSON *st_j = cJSON_GetObjectItem(root, "server_time");
    if (cJSON_IsNumber(st_j) && st_j->valuedouble > 0) {
        server_time = (uint64_t)st_j->valuedouble;
    }
    uint64_t eval_now = (now_ts > 1700000000ULL) ? now_ts : server_time;

    uint8_t c_min_bat = cfg->min_battery_pct;
    aicam_bool_t c_power_only = cfg->power_only;
    uint64_t c_not_before = 0;
    uint64_t c_expires_at = 0;
    cJSON *c_allowed_net = NULL;

    cJSON *cons = cJSON_GetObjectItem(root, "constraints");
    if (cJSON_IsObject(cons)) {
        cJSON *it;
        it = cJSON_GetObjectItem(cons, "min_battery_pct");
        if (cJSON_IsNumber(it) && it->valueint >= 0 && it->valueint <= 100) {
            if ((uint8_t)it->valueint > c_min_bat) c_min_bat = (uint8_t)it->valueint;
        }
        it = cJSON_GetObjectItem(cons, "power_only");
        if (cJSON_IsBool(it) && cJSON_IsTrue(it)) c_power_only = AICAM_TRUE;
        it = cJSON_GetObjectItem(cons, "not_before");
        if (cJSON_IsNumber(it) && it->valuedouble > 0) c_not_before = (uint64_t)it->valuedouble;
        it = cJSON_GetObjectItem(cons, "expires_at");
        if (cJSON_IsNumber(it) && it->valuedouble > 0) c_expires_at = (uint64_t)it->valuedouble;
        it = cJSON_GetObjectItem(cons, "max_retries");
        if (cJSON_IsNumber(it) && it->valueint >= 1 && it->valueint <= 10) {
            batch->max_retries = (uint32_t)it->valueint;
        }
        c_allowed_net = cJSON_GetObjectItem(cons, "allowed_net");
    }

    const char *skip_reason = NULL;
    if (c_not_before > 0 && eval_now > 0 && eval_now < c_not_before) {
        skip_reason = "Before not_before release window";
    } else if (c_expires_at > 0 && eval_now > 0 && eval_now > c_expires_at) {
        skip_reason = "Manifest expired (past expires_at)";
    } else if (cJSON_IsArray(c_allowed_net) && cJSON_GetArraySize(c_allowed_net) > 0 &&
               !hota_match_str_or_array(c_allowed_net, hota_get_net_type_str())) {
        skip_reason = "Active network type not in allowed_net";
    } else {
        const char *pwr = "unknown";
        int bat_pct = -1;
        hota_get_power_info(&pwr, &bat_pct);
        if (c_power_only && strcmp(pwr, "external") != 0) {
            skip_reason = "power_only requires external power";
        } else if (strcmp(pwr, "battery") == 0 && bat_pct >= 0 && bat_pct < (int)c_min_bat) {
            skip_reason = "Battery below min_battery_pct";
        }
    }

    if (skip_reason) {
        LOG_SVC_WARN("[HTTP_OTA] Upgrade skipped (412): %s", skip_reason);
        (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                               0, 0, "", "", "", "skipped", 0, 0, 0,
                               AICAM_FALSE, 412, skip_reason);
        hota_record_check_meta("none", 200, skip_reason);
        final_ret = AICAM_OK;
        goto cleanup;
    }

    /* ---- Parse & filter packages[] ---- */
    cJSON *pkgs_arr = cJSON_GetObjectItem(root, "packages");
    if (!cJSON_IsArray(pkgs_arr) || cJSON_GetArraySize(pkgs_arr) == 0) {
        LOG_SVC_WARN("[HTTP_OTA] action=upgrade with empty packages[]");
        hota_record_check_meta("none", 200, "No packages in manifest");
        final_ret = AICAM_OK;
        goto cleanup;
    }

    plan = (hota_pkg_t *)buffer_calloc(HOTA_MAX_PACKAGES, sizeof(hota_pkg_t));
    cand = (hota_pkg_t *)buffer_calloc(1, sizeof(hota_pkg_t));
    if (!plan || !cand) {
        final_ret = AICAM_ERROR_NO_MEMORY;
        goto cleanup;
    }

    int plan_cnt = 0;
    int arr_len = cJSON_GetArraySize(pkgs_arr);
    int skipped_cnt = 0;
    char last_skip_msg[96] = "Already up to date";

    for (int i = 0; i < arr_len && plan_cnt < (int)HOTA_MAX_PACKAGES; i++) {
        cJSON *po = cJSON_GetArrayItem(pkgs_arr, i);
        if (!cJSON_IsObject(po)) continue;

        cJSON *t_j = cJSON_GetObjectItem(po, "type");
        cJSON *v_j = cJSON_GetObjectItem(po, "version");
        cJSON *u_j = cJSON_GetObjectItem(po, "url");
        if (!cJSON_IsString(t_j) || !cJSON_IsString(v_j) || !cJSON_IsString(u_j)) {
            continue;
        }

        memset(cand, 0, sizeof(*cand));
        snprintf(cand->type_str, sizeof(cand->type_str), "%s", t_j->valuestring);
        snprintf(cand->version, sizeof(cand->version), "%s", v_j->valuestring);
        snprintf(cand->version_scheme, sizeof(cand->version_scheme), "numeric");

        if (!hota_parse_comp_type(cand->type_str, &cand->fw_type, &cand->comp_idx, &cand->exec_order)) {
            LOG_SVC_WARN("[HTTP_OTA] Unsupported component type '%s' (501)", cand->type_str);
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, "", cand->version,
                                   "skipped", 0, 0, 0, AICAM_FALSE, 501,
                                   "Unsupported component type");
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Unsupported type %s", cand->type_str);
            continue;
        }
        /* Canonicalize "bootloader" -> "fsbl" for reporting */
        snprintf(cand->type_str, sizeof(cand->type_str), "%s", hota_fw_type_str(cand->fw_type));

        cJSON *fmt_j = cJSON_GetObjectItem(po, "format");
        if (cJSON_IsString(fmt_j) && fmt_j->valuestring[0] &&
            strcmp(fmt_j->valuestring, "otau") != 0 &&
            strcmp(fmt_j->valuestring, "pkg-v1") != 0) {
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, "", cand->version,
                                   "failed", 0, 0, 0, AICAM_FALSE, 422,
                                   "Unsupported package format");
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Unsupported format");
            continue;
        }

        cJSON *mode_j = cJSON_GetObjectItem(po, "mode");
        if (cJSON_IsString(mode_j) && mode_j->valuestring[0] &&
            strcmp(mode_j->valuestring, "full") != 0) {
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, "", cand->version,
                                   "skipped", 0, 0, 0, AICAM_FALSE, 501,
                                   "Unsupported upgrade mode");
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Unsupported mode");
            continue;
        }

        cJSON *vs_j = cJSON_GetObjectItem(po, "version_scheme");
        if (cJSON_IsString(vs_j) && vs_j->valuestring[0]) {
            snprintf(cand->version_scheme, sizeof(cand->version_scheme), "%s", vs_j->valuestring);
        }

        const char *url_err = NULL;
        if (!ota_http_resolve_url(cfg->url, u_j->valuestring, cand->url, sizeof(cand->url),
                                  AICAM_FALSE, &url_err)) {
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, "", cand->version,
                                   "failed", 0, 0, 0, AICAM_FALSE, 400,
                                   url_err ? url_err : "Invalid package URL");
            skipped_cnt++;
            continue;
        }

        cJSON *sz_j = cJSON_GetObjectItem(po, "size");
        if (cJSON_IsNumber(sz_j) && sz_j->valuedouble > 0) cand->size = (uint64_t)sz_j->valuedouble;

        /* Strict sha256 validation: when present & non-empty, must be 64 hex chars. */
        cJSON *sha_j = cJSON_GetObjectItem(po, "sha256");
        if (sha_j && !cJSON_IsNull(sha_j)) {
            aicam_bool_t sha_ok = AICAM_FALSE;
            if (cJSON_IsString(sha_j)) {
                const char *sv = sha_j->valuestring;
                if (sv[0] == '\0') {
                    sha_ok = AICAM_TRUE;
                } else if (strlen(sv) == 64u) {
                    sha_ok = AICAM_TRUE;
                    for (size_t k = 0; k < 64u; k++) {
                        if (!isxdigit((unsigned char)sv[k])) {
                            sha_ok = AICAM_FALSE;
                            break;
                        }
                    }
                    if (sha_ok) memcpy(cand->sha256, sv, 65u);
                }
            }
            if (!sha_ok) {
                LOG_SVC_WARN("[HTTP_OTA] Invalid sha256 format for %s (422)", cand->type_str);
                (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                       i + 1, arr_len, cand->type_str, "", cand->version,
                                       "failed", 0, 0, 0, AICAM_FALSE, 422,
                                       "Invalid sha256 format");
                skipped_cnt++;
                snprintf(last_skip_msg, sizeof(last_skip_msg), "Invalid sha256 format");
                continue;
            }
        }

        cJSON *rb_j = cJSON_GetObjectItem(po, "reboot");
        if (cJSON_IsBool(rb_j)) {
            cand->has_reboot_field = AICAM_TRUE;
            cand->reboot = cJSON_IsTrue(rb_j) ? AICAM_TRUE : AICAM_FALSE;
        }
        cJSON *ai_j = cJSON_GetObjectItem(po, "auth_inherit");
        if (cJSON_IsBool(ai_j) && cJSON_IsTrue(ai_j)) {
            cand->auth_inherit = AICAM_TRUE;
        }

        aicam_bool_t allow_downgrade = AICAM_FALSE;
        cJSON *dg_j = cJSON_GetObjectItem(po, "allow_downgrade");
        if (cJSON_IsBool(dg_j) && cJSON_IsTrue(dg_j)) allow_downgrade = AICAM_TRUE;

        hota_get_component_version(cand->fw_type, cand->cur_version, sizeof(cand->cur_version), NULL);

        /* Version range & downgrade checks */
        cJSON *minv_j = cJSON_GetObjectItem(po, "min_version");
        if (cJSON_IsString(minv_j) && minv_j->valuestring[0] &&
            hota_cmp_version(cand->version_scheme, cand->cur_version, minv_j->valuestring) < 0) {
            LOG_SVC_INFO("[HTTP_OTA] skip %s: cur %s < min_version %s",
                         cand->type_str, cand->cur_version, minv_j->valuestring);
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, cand->cur_version, cand->version,
                                   "skipped", 0, 0, 0, AICAM_FALSE, 412,
                                   "Current version below min_version");
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Below min_version");
            continue;
        }
        cJSON *maxv_j = cJSON_GetObjectItem(po, "max_version");
        if (cJSON_IsString(maxv_j) && maxv_j->valuestring[0] &&
            hota_cmp_version(cand->version_scheme, cand->cur_version, maxv_j->valuestring) > 0) {
            LOG_SVC_INFO("[HTTP_OTA] skip %s: cur %s > max_version %s",
                         cand->type_str, cand->cur_version, maxv_j->valuestring);
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, cand->cur_version, cand->version,
                                   "skipped", 0, 0, 0, AICAM_FALSE, 412,
                                   "Current version above max_version");
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Above max_version");
            continue;
        }

        int vcmp = hota_cmp_version(cand->version_scheme, cand->version, cand->cur_version);
        if (vcmp == 0) {
            LOG_SVC_INFO("[HTTP_OTA] skip %s: already at %s", cand->type_str, cand->cur_version);
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Already at version %s", cand->cur_version);
            continue;
        }
        if (vcmp < 0 && !allow_downgrade) {
            LOG_SVC_WARN("[HTTP_OTA] skip %s: downgrade %s -> %s not allowed (412)",
                         cand->type_str, cand->cur_version, cand->version);
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, cand->cur_version, cand->version,
                                   "skipped", 0, 0, 0, AICAM_FALSE, 412,
                                   "Downgrade not allowed");
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Downgrade not allowed");
            continue;
        }

        /* Anti-loop blacklist check (bypassed & cleared on manual trigger) */
        if (is_manual) {
            hota_bl_clear_component(cand->comp_idx);
        } else if (hota_bl_is_suppressed(cand->comp_idx, batch->release_id, cand->version)) {
            LOG_SVC_WARN("[HTTP_OTA] skip %s: blacklisted (%s %s)",
                         cand->type_str, batch->release_id, cand->version);
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, arr_len, cand->type_str, cand->cur_version, cand->version,
                                   "skipped", 0, 0, 0, AICAM_FALSE, 412,
                                   "Release blacklisted after previous failures");
            skipped_cnt++;
            snprintf(last_skip_msg, sizeof(last_skip_msg), "Release blacklisted");
            continue;
        }

        plan[plan_cnt++] = *cand;
    }
    cJSON_Delete(root);
    root = NULL;

    if (plan_cnt == 0) {
        LOG_SVC_INFO("[HTTP_OTA] No eligible packages to install (skipped=%d: %s)",
                     skipped_cnt, last_skip_msg);
        hota_record_check_meta("none", 200, last_skip_msg);
        final_ret = AICAM_OK;
        goto cleanup;
    }

    /* Sort eligible packages in safe NE302 order: web -> ai -> wifi -> fsbl -> app.
     * Reuse heap-allocated *cand as insertion-sort temp to avoid a ~1.3 KB stack copy. */
    for (int i = 1; i < plan_cnt; i++) {
        *cand = plan[i];
        int j = i - 1;
        while (j >= 0 && plan[j].exec_order > cand->exec_order) {
            plan[j + 1] = plan[j];
            j--;
        }
        plan[j + 1] = *cand;
    }
    buffer_free(cand);
    cand = NULL;

    /* Global OTA mutex (shared with Web OTA, Bundle OTA, and MQTT remote_cmd) */
    if (!ota_try_claim_external_busy()) {
        LOG_SVC_WARN("[HTTP_OTA] Another OTA is already in progress (503)");
        (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                               0, plan_cnt, plan[0].type_str, plan[0].cur_version,
                               plan[0].version, "failed", 0, 0, 0,
                               AICAM_FALSE, 503, "OTA already in progress");
        hota_record_check_meta("error", 200, "OTA busy (503)");
        final_ret = AICAM_ERROR_BUSY;
        goto cleanup;
    }
    claimed_ota_busy = AICAM_TRUE;

    (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                           1, plan_cnt, plan[0].type_str, plan[0].cur_version,
                           plan[0].version, "accepted", 0, 0, 0,
                           AICAM_TRUE, 200, "Upgrade batch accepted");

    aicam_bool_t batch_needs_reboot = AICAM_FALSE;
    int primary_reboot_idx = -1;
    aicam_bool_t batch_failed = AICAM_FALSE;

    for (int i = 0; i < plan_cnt; i++) {
        int code = 500;
        char msg[96] = {0};
        char safe_url[128];
        hota_redact_url_for_log(plan[i].url, safe_url, sizeof(safe_url));
        LOG_SVC_INFO("[HTTP_OTA] Installing [%d/%d] type=%s %s -> %s url=%s",
                     i + 1, plan_cnt, plan[i].type_str,
                     plan[i].cur_version, plan[i].version, safe_url);

        aicam_result_t pr = hota_install_package(cfg, batch, &plan[i], i + 1, plan_cnt,
                                                 &code, msg, sizeof(msg),
                                                 plan[i].hdr_version, sizeof(plan[i].hdr_version));
        if (pr != AICAM_OK) {
            LOG_SVC_ERROR("[HTTP_OTA] Package [%d/%d] %s failed: code=%d msg=%s",
                          i + 1, plan_cnt, plan[i].type_str, code, msg);
            hota_bl_record_failure(plan[i].comp_idx, batch->release_id, plan[i].version,
                                   batch->max_retries, AICAM_FALSE);
            hota_record_last_ota(batch->release_id, plan[i].type_str,
                                 plan[i].cur_version, plan[i].version, "failed", code);
            hota_record_check_meta("error", 200, msg);
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, plan_cnt, plan[i].type_str, plan[i].cur_version,
                                   plan[i].version, "failed", g_hota.percent, 0, 0,
                                   AICAM_FALSE, code, msg);
            batch_failed = AICAM_TRUE;
            break;
        }

        hota_bl_clear_component(plan[i].comp_idx);
        aicam_bool_t pkg_reboot = plan[i].has_reboot_field
                                      ? plan[i].reboot
                                      : hota_default_needs_reboot(plan[i].fw_type);
        if (pkg_reboot) {
            batch_needs_reboot = AICAM_TRUE;
            /* Prefer highest exec_order (app > fsbl > wifi) as primary boot-confirm target */
            if (primary_reboot_idx < 0 ||
                plan[i].exec_order >= plan[primary_reboot_idx].exec_order) {
                primary_reboot_idx = i;
            }
        } else {
            hota_record_last_ota(batch->release_id, plan[i].type_str,
                                 plan[i].cur_version, plan[i].version, "done", 200);
            (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                                   i + 1, plan_cnt, plan[i].type_str, plan[i].cur_version,
                                   plan[i].version, "done", 100, plan[i].size, plan[i].size,
                                   AICAM_TRUE, 200, "Component upgraded");
        }
    }

    if (batch_failed) {
        /* If an earlier reboot-required package in this batch already committed
         * and flipped active slot, persist its post-reboot confirmation target
         * so the next boot still reports boot_confirmed / rolled_back cleanly. */
        if (batch_needs_reboot && primary_reboot_idx >= 0) {
            hota_save_pending_rpt(batch, &plan[primary_reboot_idx],
                                  primary_reboot_idx + 1, plan_cnt);
        }
        final_ret = AICAM_ERROR;
        goto cleanup;
    }

    if (batch_needs_reboot && primary_reboot_idx >= 0) {
        const hota_pkg_t *rp = &plan[primary_reboot_idx];
        hota_state_lock();
        g_hota.run_state = HTTP_OTA_STATE_REBOOTING;
        g_hota.percent = 100;
        hota_state_unlock();
        ota_http_quiesce_discard(&g_hota.quiesce);

        /* Save pending post-reboot confirmation report BEFORE rebooting */
        hota_save_pending_rpt(batch, rp, primary_reboot_idx + 1, plan_cnt);

        hota_record_last_ota(batch->release_id, rp->type_str,
                             rp->cur_version, rp->version, "rebooting", 200);
        hota_record_check_meta("upgrade", 200, "Upgrade written; rebooting");

        (void)hota_send_report(cfg, batch->report_url, batch->req_id, batch->release_id,
                               primary_reboot_idx + 1, plan_cnt, rp->type_str,
                               rp->cur_version, rp->version, "rebooting", 100,
                               rp->size, rp->size, AICAM_TRUE, 200,
                               "Verified and slot switched; rebooting");

        keeping_reboot_state = AICAM_TRUE;
        if (hota_is_lp_fast_wake()) {
            /* LP fast-wake: arm a short 5s U0 Standby power-cycle so FSBL boots
             * the new slot cleanly, wakes in fast-wake (not AP config mode),
             * reports boot_confirmed/rolled_back, and resumes normal sleep. */
            hota_state_lock();
            g_hota.lp_confirm_reboot_wake = AICAM_TRUE;
            hota_state_unlock();
            LOG_SVC_INFO("[HTTP_OTA] LP fast-wake OTA complete; arming 5s U0 reboot-confirm wake");
        } else {
            do_full_speed_reset = AICAM_TRUE;
        }
        final_ret = AICAM_OK;
        goto cleanup;
    }

    /* Non-reboot batch (e.g. web / ai only) */
    hota_record_check_meta("upgrade", 200, "Non-reboot upgrade applied");
    final_ret = AICAM_OK;

cleanup:
    if (root)      { cJSON_Delete(root);   root = NULL; }
    if (req_body)  { cJSON_free(req_body); req_body = NULL; }
    if (resp_body) { buffer_free(resp_body); resp_body = NULL; }
    if (plan)      { buffer_free(plan);    plan = NULL; }
    if (cand)      { buffer_free(cand);    cand = NULL; }
    if (batch)     { buffer_free(batch);   batch = NULL; }
    if (dev_info)  { buffer_free(dev_info); dev_info = NULL; }
    if (cfg)       { buffer_free(cfg);     cfg = NULL; }

    if (!keeping_reboot_state) {
        if (claimed_ota_busy) {
            ota_http_restore_after_flash(&g_hota.quiesce, hota_is_lp_fast_wake());
            ota_set_external_busy(AICAM_FALSE);
        }
        hota_state_lock();
        g_hota.run_state = HTTP_OTA_STATE_IDLE;
        hota_state_unlock();
    }

    if (do_full_speed_reset) {
        LOG_SVC_INFO("[HTTP_OTA] Full-speed OTA complete; resetting chip in 1500 ms");
        osDelay(1500);
#if ENABLE_U0_MODULE
        u0_module_clear_wakeup_flag();
        u0_module_reset_chip_n6();
#endif
        HAL_NVIC_SystemReset();
    }

    return final_ret;
}

/* ==================== Post-Reboot Boot Confirm / Rollback ==================== */

static void hota_do_boot_report_locked(uint32_t wait_net_ms)
{
    hota_pending_rpt_nvs_t *rpt = (hota_pending_rpt_nvs_t *)buffer_calloc(1, sizeof(hota_pending_rpt_nvs_t));
    if (!rpt) return;

    hota_state_lock();
    hota_load_nvs();
    if (!g_hota.rpt.active) {
        hota_state_unlock();
        buffer_free(rpt);
        return;
    }
    *rpt = g_hota.rpt;
    hota_state_unlock();

    char running_ver[32] = {0};
    FirmwareType ft = (FirmwareType)rpt->fw_type;
    hota_get_component_version(ft, running_ver, sizeof(running_ver), NULL);

    aicam_bool_t confirmed = AICAM_TRUE;
    aicam_bool_t slot_mismatch = AICAM_FALSE;
    uint8_t running_slot = 0xFFu;
    if (ft == FIRMWARE_APP && rpt->expected_slot != 0xFFu) {
        SystemState *st = get_system_state();
        if (st) {
            running_slot = st->active_slot[FIRMWARE_APP];
            if (running_slot != rpt->expected_slot) {
                slot_mismatch = AICAM_TRUE;
                confirmed = AICAM_FALSE;
            }
        }
    }
    if (confirmed && running_ver[0] && (rpt->to_version[0] || rpt->hdr_version[0])) {
        const char *scheme = rpt->version_scheme[0] ? rpt->version_scheme : "numeric";
        aicam_bool_t match_manifest = (rpt->to_version[0] != '\0' &&
                                       hota_cmp_version(scheme, running_ver, rpt->to_version) == 0)
                                          ? AICAM_TRUE : AICAM_FALSE;
        aicam_bool_t match_hdr = (rpt->hdr_version[0] != '\0' &&
                                  hota_cmp_version_numeric(running_ver, rpt->hdr_version) == 0)
                                     ? AICAM_TRUE : AICAM_FALSE;
        confirmed = (match_manifest || match_hdr) ? AICAM_TRUE : AICAM_FALSE;
    }

    const char *phase = confirmed ? "boot_confirmed" : "rolled_back";
    int code = confirmed ? 200 : 409;
    const char *msg = confirmed
                          ? "Firmware boot confirmed"
                          : (slot_mismatch
                                 ? "Boot slot rolled back by bootloader"
                                 : "Boot version mismatch (rolled back)");

    LOG_SVC_INFO("[HTTP_OTA] Post-reboot check: type=%s expect=%s(hdr=%s,slot=%u) running=%s(slot=%u) -> %s",
                 hota_fw_type_str(ft), rpt->to_version,
                 rpt->hdr_version[0] ? rpt->hdr_version : "-",
                 (unsigned)rpt->expected_slot,
                 running_ver, (unsigned)running_slot, phase);

    if (!confirmed) {
        /* Immediate anti-loop blacklist on rollback! */
        hota_bl_record_failure(hota_comp_idx_of_fw(ft), rpt->release_id,
                               rpt->to_version, 1u, AICAM_TRUE);
    }

    hota_record_last_ota(rpt->release_id, hota_fw_type_str(ft),
                         rpt->from_version, rpt->to_version, phase, code);

    if (rpt->report_url[0] == '\0') {
        hota_state_lock();
        g_hota.rpt.active = 0;
        hota_save_rpt();
        hota_state_unlock();
        buffer_free(rpt);
        return;
    }

    /* Wait for STA network if requested */
    if (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE) && wait_net_ms > 0) {
        uint64_t t0 = rtc_get_uptime_ms();
        while (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE) &&
               !service_is_ready(SERVICE_READY_NETIF_ALL_FAILED, AICAM_TRUE) &&
               (rtc_get_uptime_ms() - t0) < wait_net_ms) {
            osDelay(200);
        }
    }

    aicam_bool_t sent = AICAM_FALSE;
    if (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE)) {
        LOG_SVC_WARN("[HTTP_OTA] Boot report deferred (network not ready)");
    } else {
        http_ota_config_t *cfg = (http_ota_config_t *)buffer_calloc(1, sizeof(http_ota_config_t));
        if (cfg) {
            json_config_http_ota_defaults(cfg);
            (void)json_config_get_http_ota_config(cfg);
            sent = hota_send_report(cfg, rpt->report_url,
                                    rpt->req_id, rpt->release_id,
                                    rpt->pkg_index, rpt->pkg_total,
                                    hota_fw_type_str(ft),
                                    rpt->from_version, rpt->to_version,
                                    phase, confirmed ? 100 : 0, 0, 0,
                                    confirmed, code, msg);
            buffer_free(cfg);
        }
    }

    hota_state_lock();
    if (sent) {
        g_hota.rpt.active = 0;
    } else {
        if (g_hota.rpt.wake_tries < 255u) g_hota.rpt.wake_tries++;
        if (g_hota.rpt.wake_tries >= HOTA_BOOT_RPT_MAX_TRIES) {
            LOG_SVC_WARN("[HTTP_OTA] Boot report retry budget exhausted (%u/%u); clearing",
                         (unsigned)g_hota.rpt.wake_tries, (unsigned)HOTA_BOOT_RPT_MAX_TRIES);
            g_hota.rpt.active = 0;
        }
    }
    hota_save_rpt();
    hota_state_unlock();
    buffer_free(rpt);
}

/* ==================== Background Worker Task ==================== */

static void hota_worker_task(void *arg)
{
    (void)arg;
    while (g_hota.running) {
        hota_job_t *job = NULL;
        osStatus_t st = osMessageQueueGet(g_hota.queue, &job, NULL, osWaitForever);
        if (st != osOK || !job) {
            if (!g_hota.running) break;
            continue;
        }
        if (osMutexAcquire(g_hota.mutex, osWaitForever) == osOK) {
            hota_state_lock();
            g_hota.busy = AICAM_TRUE;
            if (job->kind == HOTA_JOB_CHECK && g_hota.queued_checks > 0u) {
                g_hota.queued_checks--;
            }
            hota_state_unlock();

            if (job->kind == HOTA_JOB_BOOT_REPORT) {
                hota_do_boot_report_locked(30000u);
            } else if (job->kind == HOTA_JOB_CHECK) {
                (void)hota_execute_check_locked(job->trigger, 15000u);
            }

            hota_state_lock();
            g_hota.busy = AICAM_FALSE;
            hota_state_unlock();
            osMutexRelease(g_hota.mutex);
        } else if (job->kind == HOTA_JOB_CHECK) {
            hota_state_lock();
            if (g_hota.queued_checks > 0u) g_hota.queued_checks--;
            hota_state_unlock();
        }
        buffer_free(job);
    }
    osThreadExit();
}

/* ==================== Service Lifecycle ==================== */

aicam_result_t http_ota_service_init(void *config)
{
    (void)config;
    if (g_hota.initialized) return AICAM_OK;

    memset(&g_hota, 0, sizeof(g_hota));
    g_hota.svc_state = SERVICE_STATE_UNINITIALIZED;
    g_hota.run_state = HTTP_OTA_STATE_IDLE;

    g_hota.mutex = osMutexNew(&s_hota_mutex_attr);
    if (!g_hota.mutex) {
        LOG_SVC_ERROR("[HTTP_OTA] Failed to create mutex");
        return AICAM_ERROR;
    }
    g_hota.queue = osMessageQueueNew(HOTA_QUEUE_DEPTH, sizeof(hota_job_t *), &s_hota_queue_attr);
    if (!g_hota.queue) {
        LOG_SVC_ERROR("[HTTP_OTA] Failed to create queue");
        return AICAM_ERROR;
    }

    hota_load_nvs();
    g_hota.initialized = AICAM_TRUE;
    g_hota.svc_state = SERVICE_STATE_INITIALIZED;
    LOG_SVC_INFO("[HTTP_OTA] Service initialized (boot_rpt_pending=%d)", (int)g_hota.rpt.active);
    return AICAM_OK;
}

aicam_result_t http_ota_service_start(void)
{
    if (!g_hota.initialized) return AICAM_ERROR_NOT_INITIALIZED;
    if (g_hota.running) return AICAM_OK;

    g_hota.running = AICAM_TRUE;
    g_hota.svc_state = SERVICE_STATE_RUNNING;

    /* On LP fast-wake we execute synchronously from process_u0_wakeup_flag(),
     * avoiding spawning an unnecessary background thread. In full-speed or LP
     * config mode we run the worker thread for async manual/scheduled checks. */
    if (!hota_is_lp_fast_wake()) {
        osThreadAttr_t attr = {
            .name       = "http_ota",
            .cb_mem     = &s_hota_thread_cb,
            .cb_size    = sizeof(s_hota_thread_cb),
            .stack_mem  = s_hota_stack,
            .stack_size = sizeof(s_hota_stack),
            .priority   = HOTA_TASK_PRIO,
        };
        g_hota.task = osThreadNew(hota_worker_task, NULL, &attr);
        if (!g_hota.task) {
            LOG_SVC_ERROR("[HTTP_OTA] Failed to create worker thread");
            g_hota.running = AICAM_FALSE;
            g_hota.svc_state = SERVICE_STATE_INITIALIZED;
            return AICAM_ERROR;
        }
    }

    LOG_SVC_INFO("[HTTP_OTA] Service started (worker=%s)", g_hota.task ? "async" : "sync-lp");
    return AICAM_OK;
}

aicam_result_t http_ota_service_stop(void)
{
    if (!g_hota.running) return AICAM_OK;

    /* Never forcefully terminate the worker while an OTA check or Flash write
     * is in progress (could leave NOR Flash erased / global OTA lock held). */
    uint32_t wait0 = osKernelGetTickCount();
    while ((g_hota.busy || ota_is_upload_in_progress()) &&
           (osKernelGetTickCount() - wait0) < 10000u) {
        osDelay(50);
    }
    if (g_hota.busy || ota_is_upload_in_progress()) {
        LOG_SVC_WARN("[HTTP_OTA] Refusing stop while OTA flash/check is active");
        return AICAM_ERROR_BUSY;
    }

    g_hota.running = AICAM_FALSE;
    hota_job_t *stop_ptr = NULL;
    if (g_hota.queue) {
        (void)osMessageQueuePut(g_hota.queue, &stop_ptr, 0, 0);
    }

    osThreadId_t t = g_hota.task;
    g_hota.task = NULL;
    if (t && t != osThreadGetId()) {
        aicam_bool_t exited = AICAM_FALSE;
        uint32_t t0 = osKernelGetTickCount();
        while ((osKernelGetTickCount() - t0) < 3000u) {
            osThreadState_t st = osThreadGetState(t);
            if (st == osThreadTerminated || st == osThreadInactive || st == osThreadError) {
                exited = AICAM_TRUE;
                break;
            }
            osDelay(10);
        }
        if (!exited) {
            if (g_hota.busy || ota_is_upload_in_progress()) {
                LOG_SVC_ERROR("[HTTP_OTA] Worker became busy during stop; skipping terminate");
                g_hota.task = t;
                g_hota.running = AICAM_TRUE;
                return AICAM_ERROR_BUSY;
            }
            osThreadTerminate(t);
        }
    }
    if (g_hota.queue) {
        hota_job_t *stale = NULL;
        while (osMessageQueueGet(g_hota.queue, &stale, NULL, 0) == osOK) {
            if (stale) buffer_free(stale);
        }
    }
    hota_state_lock();
    g_hota.queued_checks = 0u;
    hota_state_unlock();
    g_hota.svc_state = SERVICE_STATE_INITIALIZED;
    return AICAM_OK;
}

aicam_result_t http_ota_service_deinit(void)
{
    if (g_hota.running) {
        aicam_result_t sr = http_ota_service_stop();
        if (sr != AICAM_OK) {
            return sr;
        }
    }
    if (g_hota.queue) {
        osMessageQueueDelete(g_hota.queue);
        g_hota.queue = NULL;
    }
    if (g_hota.mutex) {
        osMutexDelete(g_hota.mutex);
        g_hota.mutex = NULL;
    }
    g_hota.initialized = AICAM_FALSE;
    g_hota.svc_state = SERVICE_STATE_UNINITIALIZED;
    return AICAM_OK;
}

service_state_t http_ota_service_get_state(void)
{
    return g_hota.svc_state;
}

/* ==================== Public Triggers & Hooks ==================== */

aicam_result_t http_ota_service_trigger_check_async(const char *trigger)
{
    if (!g_hota.initialized || !g_hota.running || !g_hota.task || !g_hota.queue) {
        return AICAM_ERROR_NOT_INITIALIZED;
    }
    http_ota_config_t cfg;
    if (json_config_get_http_ota_config(&cfg) != AICAM_OK || cfg.url[0] == '\0') {
        return AICAM_ERROR_INVALID_PARAM;
    }

    hota_state_lock();
    if (g_hota.busy || g_hota.queued_checks > 0u) {
        hota_state_unlock();
        return AICAM_ERROR_BUSY;
    }
    g_hota.queued_checks++;
    hota_state_unlock();

    hota_job_t *job = (hota_job_t *)buffer_calloc(1, sizeof(hota_job_t));
    if (!job) {
        hota_state_lock();
        if (g_hota.queued_checks > 0u) g_hota.queued_checks--;
        hota_state_unlock();
        return AICAM_ERROR_NO_MEMORY;
    }
    job->kind = HOTA_JOB_CHECK;
    snprintf(job->trigger, sizeof(job->trigger), "%s", trigger ? trigger : "manual");

    if (osMessageQueuePut(g_hota.queue, &job, 0, 0) != osOK) {
        buffer_free(job);
        hota_state_lock();
        if (g_hota.queued_checks > 0u) g_hota.queued_checks--;
        hota_state_unlock();
        return AICAM_ERROR_BUSY;
    }
    return AICAM_OK;
}

aicam_result_t http_ota_service_run_check_sync(const char *trigger, uint32_t wait_net_ms)
{
    if (!g_hota.initialized) return AICAM_ERROR_NOT_INITIALIZED;
    if (osMutexAcquire(g_hota.mutex, osWaitForever) != osOK) return AICAM_ERROR_BUSY;
    hota_state_lock();
    g_hota.busy = AICAM_TRUE;
    hota_state_unlock();
    aicam_result_t r = hota_execute_check_locked(trigger ? trigger : "scheduled", wait_net_ms);
    hota_state_lock();
    g_hota.busy = AICAM_FALSE;
    hota_state_unlock();
    osMutexRelease(g_hota.mutex);
    return r;
}

void http_ota_service_try_piggyback(void)
{
    if (!g_hota.initialized) return;
    hota_state_lock();
    aicam_bool_t skip_busy = (g_hota.checked_this_boot || g_hota.busy || g_hota.queued_checks > 0u)
                                 ? AICAM_TRUE : AICAM_FALSE;
    hota_state_unlock();
    if (skip_busy) return;
    if (system_service_get_current_power_mode() != POWER_MODE_LOW_POWER) return;
    if (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE)) return;

    http_ota_config_t cfg;
    if (json_config_get_http_ota_config(&cfg) != AICAM_OK ||
        !cfg.enable || cfg.url[0] == '\0' || cfg.piggyback_window_sec == 0) {
        return;
    }

    uint64_t now_ts = rtc_get_timeStamp();
    if (now_ts == 0) return;

    /* Returns 0 if a server defer deadline is active in the future. */
    uint64_t next_reg = wake_scheduler_next_regular_ota_node(now_ts);
    if (next_reg == 0 || next_reg <= now_ts) return;
    if ((next_reg - now_ts) > (uint64_t)cfg.piggyback_window_sec) return;

    LOG_SVC_INFO("[HTTP_OTA] Piggyback triggered: next regular node %lu is %lu s ahead (window %lu s)",
                 (unsigned long)next_reg, (unsigned long)(next_reg - now_ts),
                 (unsigned long)cfg.piggyback_window_sec);

    /* Mark the upcoming regular node handled BEFORE running check so even a
     * reboot or defer replaces it cleanly without a redundant wake. */
    wake_scheduler_mark_handled(WAKE_DUTY_OTA_CHECK, next_reg);
    wake_scheduler_flush_state();

    (void)http_ota_service_run_check_sync("piggyback", 0u);
}

aicam_bool_t http_ota_service_needs_network_this_wake(void)
{
    hota_state_lock();
    hota_load_nvs();
    if (g_hota.rpt.active) {
        if (g_hota.rpt.wake_tries < HOTA_BOOT_RPT_MAX_TRIES) {
            uint8_t tried = g_hota.rpt.wake_tries;
            hota_state_unlock();
            LOG_SVC_INFO("[HTTP_OTA] Requesting network for pending boot report (attempt %u/%u)",
                         (unsigned)(tried + 1u), (unsigned)HOTA_BOOT_RPT_MAX_TRIES);
            return AICAM_TRUE;
        }
        LOG_SVC_WARN("[HTTP_OTA] Boot report wake budget exhausted; clearing");
        g_hota.rpt.active = 0;
        hota_save_rpt();
    }
    hota_state_unlock();

    http_ota_config_t cfg;
    if (json_config_get_http_ota_config(&cfg) != AICAM_OK ||
        !cfg.enable || cfg.url[0] == '\0') {
        return AICAM_FALSE;
    }

    uint64_t now_ts = rtc_get_timeStamp();
    if (now_ts == 0) return AICAM_FALSE;

    wake_event_t evs[WAKE_DUTY_MAX];
    int n = wake_scheduler_due_events(
        now_ts,
        (now_ts > WAKE_TOLERANCE_SEC) ? (now_ts - WAKE_TOLERANCE_SEC) : 0,
        now_ts + WAKE_TOLERANCE_SEC,
        evs, WAKE_DUTY_MAX);
    for (int i = 0; i < n; i++) {
        if (evs[i].duty == WAKE_DUTY_OTA_CHECK) {
            LOG_SVC_INFO("[HTTP_OTA] Requesting network for due OTA check (flags=0x%x due=%lu)",
                         (unsigned)evs[i].flags, (unsigned long)evs[i].due_unix_sec);
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

void http_ota_service_send_boot_report_sync(uint32_t wait_net_ms)
{
    if (!g_hota.initialized) return;
    /* Do NOT evaluate/send post-reboot confirmation before the reboot has
     * actually happened (e.g. during LP fast-wake 5s U0 power-cycle arming). */
    hota_state_lock();
    aicam_bool_t skip = (g_hota.lp_confirm_reboot_wake ||
                         g_hota.rpt_deferred_to_next_boot ||
                         g_hota.run_state == HTTP_OTA_STATE_REBOOTING)
                            ? AICAM_TRUE : AICAM_FALSE;
    hota_load_nvs();
    aicam_bool_t rpt_active = g_hota.rpt.active ? AICAM_TRUE : AICAM_FALSE;
    hota_state_unlock();
    if (skip || !rpt_active) return;

    if (osMutexAcquire(g_hota.mutex, osWaitForever) != osOK) return;
    hota_state_lock();
    g_hota.busy = AICAM_TRUE;
    hota_state_unlock();
    hota_do_boot_report_locked(wait_net_ms);
    hota_state_lock();
    g_hota.busy = AICAM_FALSE;
    hota_state_unlock();
    osMutexRelease(g_hota.mutex);
}

void http_ota_service_kick_boot_report_async(void)
{
    if (!g_hota.initialized || !g_hota.running || !g_hota.task || !g_hota.queue) return;
    if (!service_is_ready(SERVICE_READY_STA, AICAM_TRUE)) return;

    hota_state_lock();
    if (g_hota.lp_confirm_reboot_wake || g_hota.rpt_deferred_to_next_boot ||
        g_hota.run_state == HTTP_OTA_STATE_REBOOTING ||
        g_hota.boot_report_kicked) {
        hota_state_unlock();
        return;
    }
    hota_load_nvs();
    if (!g_hota.rpt.active) {
        hota_state_unlock();
        return;
    }
    g_hota.boot_report_kicked = AICAM_TRUE;
    hota_state_unlock();

    hota_job_t *job = (hota_job_t *)buffer_calloc(1, sizeof(hota_job_t));
    if (!job) {
        hota_state_lock();
        g_hota.boot_report_kicked = AICAM_FALSE;
        hota_state_unlock();
        return;
    }
    job->kind = HOTA_JOB_BOOT_REPORT;
    if (osMessageQueuePut(g_hota.queue, &job, 0, 0) != osOK) {
        buffer_free(job);
        hota_state_lock();
        g_hota.boot_report_kicked = AICAM_FALSE;
        hota_state_unlock();
    }
}

aicam_result_t http_ota_service_before_sleep(void)
{
    if (!g_hota.initialized) return AICAM_OK;

    /* If an LP fast-wake OTA just flashed a reboot-required image and armed
     * the 5s U0 confirm power-cycle, go straight to power-cycle without
     * running post-reboot boot_confirmed (we are still on the OLD image!) or
     * triggering a redundant piggyback check. */
    hota_state_lock();
    aicam_bool_t rebooting = (g_hota.lp_confirm_reboot_wake ||
                              g_hota.run_state == HTTP_OTA_STATE_REBOOTING)
                                 ? AICAM_TRUE : AICAM_FALSE;
    hota_state_unlock();
    if (rebooting) {
        return AICAM_OK;
    }

    /* First wait briefly if an async HTTP OTA check/flash is queued or running. */
    uint64_t t0 = rtc_get_uptime_ms();
    while ((g_hota.busy || g_hota.queued_checks > 0u ||
            (g_hota.queue && osMessageQueueGetCount(g_hota.queue) > 0)) &&
           (rtc_get_uptime_ms() - t0) < 30000u) {
        osDelay(100);
    }
    if (g_hota.busy || g_hota.queued_checks > 0u ||
        (g_hota.queue && osMessageQueueGetCount(g_hota.queue) > 0)) {
        LOG_SVC_WARN("[HTTP_OTA] Still busy before sleep — aborting sleep");
        return AICAM_ERROR_TIMEOUT;
    }

    /* If we have not yet sent a pending boot report and network is already up, do it now. */
    hota_state_lock();
    hota_load_nvs();
    aicam_bool_t rpt_active = (g_hota.rpt.active && !g_hota.rpt_deferred_to_next_boot)
                                  ? AICAM_TRUE : AICAM_FALSE;
    hota_state_unlock();
    if (rpt_active && service_is_ready(SERVICE_READY_STA, AICAM_TRUE)) {
        http_ota_service_send_boot_report_sync(0u);
    }

    /* Opportunistic piggyback check while STA is already connected. */
    http_ota_service_try_piggyback();
    return AICAM_OK;
}

aicam_bool_t http_ota_service_needs_confirm_reboot_wake(void)
{
    hota_state_lock();
    aicam_bool_t v = g_hota.lp_confirm_reboot_wake;
    hota_state_unlock();
    return v;
}

aicam_result_t http_ota_service_get_status(http_ota_status_t *out)
{
    if (!out) return AICAM_ERROR_INVALID_PARAM;
    memset(out, 0, sizeof(*out));

    hota_state_lock();
    hota_load_nvs();

    out->state = g_hota.run_state;
    out->percent = g_hota.percent;
    snprintf(out->active_type, sizeof(out->active_type), "%s", g_hota.active_type);
    snprintf(out->active_version, sizeof(out->active_version), "%s", g_hota.active_version);
    snprintf(out->active_release_id, sizeof(out->active_release_id), "%s", g_hota.active_release_id);

    out->last_check_at = g_hota.last.last_check_at;
    snprintf(out->last_action, sizeof(out->last_action), "%s", g_hota.last.last_action);
    out->last_http_status = g_hota.last.last_http_status;
    snprintf(out->last_message, sizeof(out->last_message), "%s", g_hota.last.last_message);

    out->last_ota_valid = g_hota.last.last_ota_valid ? AICAM_TRUE : AICAM_FALSE;
    snprintf(out->last_ota_release_id, sizeof(out->last_ota_release_id), "%s", g_hota.last.release_id);
    snprintf(out->last_ota_type, sizeof(out->last_ota_type), "%s", g_hota.last.type);
    snprintf(out->last_ota_from_ver, sizeof(out->last_ota_from_ver), "%s", g_hota.last.from_version);
    snprintf(out->last_ota_to_ver, sizeof(out->last_ota_to_ver), "%s", g_hota.last.to_version);
    snprintf(out->last_ota_phase, sizeof(out->last_ota_phase), "%s", g_hota.last.phase);
    out->last_ota_code = g_hota.last.code;
    out->last_ota_ts = g_hota.last.ts;

    out->boot_report_pending = g_hota.rpt.active ? AICAM_TRUE : AICAM_FALSE;
    hota_state_unlock();

    uint64_t now_ts = rtc_get_timeStamp();
    out->next_check_at = (now_ts > 0) ? wake_scheduler_next_ota_check(now_ts) : 0;
    out->defer_due_at = wake_scheduler_get_ota_defer();

    char *ca = NULL;
    size_t ca_len = 0;
    if (json_config_get_http_ota_ca_cert(&ca, &ca_len) == AICAM_OK && ca && ca_len > 0) {
        out->has_custom_ca = AICAM_TRUE;
        buffer_free(ca);
    } else {
        if (ca) buffer_free(ca);
        out->has_custom_ca = AICAM_FALSE;
    }
    return AICAM_OK;
}

void http_ota_service_on_config_changed(void)
{
    wake_scheduler_clear_ota_state();
}

void http_ota_service_clear_blacklist(void)
{
    aicam_bool_t had_entries = AICAM_FALSE;
    hota_state_lock();
    hota_load_nvs();
    for (uint32_t i = 0; i < HOTA_COMP_COUNT; i++) {
        const hota_bl_entry_t *e = &g_hota.bl.entries[i];
        if (e->fail_count != 0 || e->blacklisted != 0 ||
            e->release_id[0] != '\0' || e->version[0] != '\0') {
            had_entries = AICAM_TRUE;
            break;
        }
    }
    if (had_entries) {
        memset(&g_hota.bl, 0, sizeof(g_hota.bl));
        g_hota.bl.magic = HOTA_NVS_MAGIC;
        hota_save_bl();
    }
    hota_state_unlock();
    LOG_SVC_INFO("[HTTP_OTA] Anti-loop blacklist cleared%s",
                 had_entries ? "" : " (already empty, NVS write skipped)");
}

/* ==================== Debug CLI (`http_ota`) ==================== */

#if ENABLE_DEBUG_CLI
static int hota_cli_cmd(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        http_ota_config_t cfg;
        http_ota_status_t st;
        (void)json_config_get_http_ota_config(&cfg);
        (void)http_ota_service_get_status(&st);

        printf("=== HTTP OTA (CT-OTA/1) ===\r\n");
        printf("  enable=%d url=%s auth=%s ch=%s ca=%d\r\n",
               (int)cfg.enable, cfg.url[0] ? cfg.url : "(empty)",
               cfg.auth_type, cfg.channel, (int)st.has_custom_ca);
        printf("  nodes=%u jitter=%lus piggyback=%lus min_bat=%u%% power_only=%d\r\n",
               (unsigned)cfg.time_node_count,
               (unsigned long)cfg.jitter_sec,
               (unsigned long)cfg.piggyback_window_sec,
               (unsigned)cfg.min_battery_pct, (int)cfg.power_only);
        for (uint8_t i = 0; i < cfg.time_node_count; i++) {
            uint32_t s = cfg.time_nodes[i];
            printf("    node[%u]: %02lu:%02lu:%02lu weekday=%u\r\n",
                   (unsigned)i,
                   (unsigned long)(s / 3600u),
                   (unsigned long)((s % 3600u) / 60u),
                   (unsigned long)(s % 60u),
                   (unsigned)cfg.weekdays[i]);
        }
        printf("  state=%d pct=%u now=%lu next=%lu defer=%lu boot_rpt=%d\r\n",
               (int)st.state, (unsigned)st.percent,
               (unsigned long)rtc_get_timeStamp(),
               (unsigned long)st.next_check_at,
               (unsigned long)st.defer_due_at,
               (int)st.boot_report_pending);
        printf("  last_check: at=%lu action=%s http=%ld msg=%s\r\n",
               (unsigned long)st.last_check_at,
               st.last_action[0] ? st.last_action : "-",
               (long)st.last_http_status,
               st.last_message[0] ? st.last_message : "-");
        if (st.last_ota_valid) {
            printf("  last_ota: rel=%s type=%s %s->%s phase=%s code=%ld ts=%lu\r\n",
                   st.last_ota_release_id, st.last_ota_type,
                   st.last_ota_from_ver, st.last_ota_to_ver,
                   st.last_ota_phase, (long)st.last_ota_code,
                   (unsigned long)st.last_ota_ts);
        }
        hota_state_lock();
        hota_load_nvs();
        for (unsigned i = 0; i < HOTA_COMP_COUNT; i++) {
            const hota_bl_entry_t *e = &g_hota.bl.entries[i];
            if (e->fail_count > 0 || e->blacklisted) {
                printf("  bl[%u]: rel=%s ver=%s fails=%u blacklisted=%u\r\n",
                       i, e->release_id, e->version,
                       (unsigned)e->fail_count, (unsigned)e->blacklisted);
            }
        }
        hota_state_unlock();
        return 0;
    }

    if (strcmp(argv[1], "check") == 0) {
        const char *trig = (argc >= 3) ? argv[2] : "manual";
        aicam_result_t r = http_ota_service_trigger_check_async(trig);
        printf("http_ota check (%s) -> %d\r\n", trig, (int)r);
        return (r == AICAM_OK) ? 0 : -1;
    }

    if (strcmp(argv[1], "clear_bl") == 0) {
        http_ota_service_clear_blacklist();
        printf("http_ota blacklist cleared\r\n");
        return 0;
    }

    if (strcmp(argv[1], "clear_defer") == 0) {
        wake_scheduler_clear_ota_state();
        printf("http_ota defer & handled state cleared\r\n");
        return 0;
    }

    if (strcmp(argv[1], "set") == 0 && argc >= 4) {
        http_ota_config_t cfg;
        (void)json_config_get_http_ota_config(&cfg);
        cfg.enable = (atoi(argv[2]) != 0) ? AICAM_TRUE : AICAM_FALSE;
        snprintf(cfg.url, sizeof(cfg.url), "%s", argv[3]);
        if (argc >= 5) snprintf(cfg.auth_type, sizeof(cfg.auth_type), "%s", argv[4]);
        if (argc >= 6) snprintf(cfg.secret, sizeof(cfg.secret), "%s", argv[5]);
        aicam_result_t r = json_config_set_http_ota_config(&cfg);
        http_ota_service_on_config_changed();
        printf("http_ota set -> %d (enable=%d url=%s auth=%s)\r\n",
               (int)r, (int)cfg.enable, cfg.url, cfg.auth_type);
        return (r == AICAM_OK) ? 0 : -1;
    }

    if (strcmp(argv[1], "node") == 0 && argc >= 3) {
        int hh = 0, mm = 0, ss = 0;
        if (sscanf(argv[2], "%d:%d:%d", &hh, &mm, &ss) < 2) {
            printf("usage: http_ota node HH:MM[:SS] [weekday 0..7] [jitter_s] [piggyback_s]\r\n");
            return -1;
        }
        http_ota_config_t cfg;
        (void)json_config_get_http_ota_config(&cfg);
        cfg.time_node_count = 1;
        cfg.time_nodes[0] = (uint32_t)(hh * 3600 + mm * 60 + ss) % 86400u;
        cfg.weekdays[0] = (argc >= 4) ? (uint8_t)atoi(argv[3]) : 0u;
        if (argc >= 5) cfg.jitter_sec = (uint32_t)strtoul(argv[4], NULL, 10);
        if (argc >= 6) cfg.piggyback_window_sec = (uint32_t)strtoul(argv[5], NULL, 10);
        aicam_result_t r = json_config_set_http_ota_config(&cfg);
        http_ota_service_on_config_changed();
        printf("http_ota node -> %d (%02d:%02d:%02d wd=%u jit=%lu pb=%lu)\r\n",
               (int)r, hh, mm, ss, (unsigned)cfg.weekdays[0],
               (unsigned long)cfg.jitter_sec, (unsigned long)cfg.piggyback_window_sec);
        return (r == AICAM_OK) ? 0 : -1;
    }

    printf("usage: http_ota <status|check [trigger]|clear_bl|clear_defer|set <0|1> <url> [auth] [secret]|node HH:MM[:SS] [wd] [jit] [pb]>\r\n");
    return 0;
}

static debug_cmd_reg_t s_hota_cli_table[] = {
    { "http_ota", "HTTP/HTTPS OTA (CT-OTA/1) status and control", hota_cli_cmd },
};

void http_ota_register_debug_commands(void)
{
    debug_register_commands(s_hota_cli_table, 1);
}
#else
void http_ota_register_debug_commands(void) {}
#endif
