#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "debug.h"
#include "ble_prov_service.h"
#include "ble_prov_config.h"
#include "ct_prov_codec.h"
#include "ct_prov_dispatch.h"
#include "sl_rsi_ble_gatt.h"
#include "sl_rsi_ble_ctprov.h"
#include "sl_net_netif.h"
#include "sl_utility.h"
#include "web_server.h"
#include "drtc.h"
#include "storage.h"
#include "buffer_mgr.h"
#include "common_utils.h"

#define LOG_TAG "[BLE_PROV] "

#define BLE_PROV_SESSION_IDLE_MS     (5U * 60U * 1000U)  ///< a silent link is dropped back to advertising after this
#define BLE_PROV_TICK_MS             2000U
#define BLE_PROV_NWP_READY_WAIT_MS   10000U              ///< wait for the Wi-Fi chip on boot/wake
#define BLE_PROV_WORKER_EXIT_WAIT_MS 1000U               ///< stop/factory-reset waits this long for the worker to leave
#define BLE_PROV_APPLY_EXIT_WAIT_MS  3000U               ///< factory reset waits this long for an in-flight apply
#define BLE_PROV_WORKER_EXIT_POLL_MS 50U
#define BLE_PROV_MSG_QUEUE_LEN       20U
#define BLE_PROV_FRAME_MAX           SL_BLE_GATT_ATT_VALUE_MAX

#define BLE_PROV_BOND_MAX            4U
#define BLE_PROV_BOND_NVS_KEY         "ble_bonds"
#define BLE_PROV_BOND_MAGIC           0x424C4B31U        /* "BLK1" */

typedef enum {
    PROV_OFF = 0,
    PROV_ADVERTISING,
    PROV_CONNECTED,     ///< link up, the client has not talked yet
    PROV_READY,         ///< the client sent its first request
} ble_prov_state_t;

static const char *const s_state_name[] = { "off", "advertising", "connected", "ready" };

// Strict FIFO messages handed to the bleProv service worker through a pool of
// message slots (4-byte index tokens in ThreadX queues).
typedef enum {
    PROV_MSG_OPEN = 1,
    PROV_MSG_CLOSE,
    PROV_MSG_CONNECT,
    PROV_MSG_SUBSCRIBE,
    PROV_MSG_WRITE,
    PROV_MSG_DISCONNECT,
    PROV_MSG_TICK,
    PROV_MSG_BOND_SAVE,
    PROV_MSG_STOP,
} ble_prov_msg_type_t;

typedef struct {
    uint8_t dev_addr[6];
    uint16_t handle;
    uint16_t len;
    bool with_response;
    uint8_t data[SL_BLE_GATT_ATT_VALUE_MAX];
} ble_prov_write_t;

typedef struct {
    ble_prov_msg_type_t type;
    union {
        bool subscribed;
        ble_prov_write_t write;
    } u;
} ble_prov_msg_t;

typedef struct {
    uint32_t magic;
    uint32_t count;
    sl_ble_gatt_bond_t bonds[BLE_PROV_BOND_MAX];
} ble_prov_bond_store_t;

static struct {
    volatile bool running;
    volatile bool stop_requested;
    volatile bool want_open;        ///< desired BLE window state, synced with AP lifecycle
    volatile uint8_t state;
    volatile bool tick_pending;
    volatile bool bond_save_pending;
    volatile bool apply_config_pending;
    volatile bool rejoin_pending;
    bool subscribed;        ///< client enabled D2C indications (owned by bleProv thread)
    bool delivered;         ///< a config.set was stored in the current session
    bool scan_ran;          ///< a Wi-Fi scan ran in the current session (may need STA rejoin on cancel)
    bool close_pending;     ///< session.close answered; drop the link
    uint32_t last_activity;
    uint8_t tx_message_id;
    char name[SL_CTPROV_NAME_MAX_LEN + 1];
    volatile osThreadId_t worker;   ///< NULL once the worker has left its loop
    osMessageQueueId_t free_q;
    osMessageQueueId_t work_q;
    osMutexId_t bonds_mutex;
    osTimerId_t timer;
    osSemaphoreId_t apply_sem;
    bool apply_thread_started;
} g_prov;

// Large buffers live in PSRAM
static ct_prov_assembler_t g_rx IN_PSRAM;
static uint8_t g_tx[CTPROV_PACKET_MAX] IN_PSRAM;
static uint8_t g_frame[BLE_PROV_FRAME_MAX] IN_PSRAM;
static ble_prov_msg_t g_prov_msg_pool[BLE_PROV_MSG_QUEUE_LEN] ALIGN_32 IN_PSRAM;
static uint32_t g_prov_free_q_mem[BLE_PROV_MSG_QUEUE_LEN] ALIGN_32 IN_PSRAM;
static uint32_t g_prov_work_q_mem[BLE_PROV_MSG_QUEUE_LEN] ALIGN_32 IN_PSRAM;
static ble_prov_bond_store_t g_bonds IN_PSRAM;
static ble_prov_bond_store_t g_bonds_save_buf IN_PSRAM;

static sl_ble_gatt_char_t g_chars[SL_CTPROV_CHAR_COUNT];
static sl_ble_gatt_profile_t g_profile;
static ct_prov_session_t g_session;
static bool g_bond_store_loaded;

static uint8_t g_worker_stack[1024 * 16] ALIGN_32 IN_PSRAM;
static uint8_t g_apply_stack[1024 * 16] ALIGN_32 IN_PSRAM;

static void apply_request(void);

// ==================== message queue helpers ====================

static ble_prov_msg_t *prov_msg_alloc(uint32_t *out_idx, uint32_t timeout)
{
    if (g_prov.free_q == NULL) {
        return NULL;
    }
    if (osMessageQueueGet(g_prov.free_q, out_idx, NULL, timeout) != osOK) {
        return NULL;
    }
    return &g_prov_msg_pool[*out_idx];
}

static bool prov_msg_post(uint32_t idx)
{
    if (g_prov.work_q == NULL || osMessageQueuePut(g_prov.work_q, &idx, 0, 0) != osOK) {
        if (g_prov.free_q != NULL) {
            (void)osMessageQueuePut(g_prov.free_q, &idx, 0, 0);
        }
        return false;
    }
    return true;
}

static bool prov_post_simple(ble_prov_msg_type_t type, uint32_t timeout)
{
    uint32_t idx;
    ble_prov_msg_t *msg = prov_msg_alloc(&idx, timeout);

    if (msg == NULL) {
        return false;
    }
    msg->type = type;
    return prov_msg_post(idx);
}

static void prov_queue_drain(void)
{
    uint32_t idx;

    if (g_prov.work_q == NULL || g_prov.free_q == NULL) {
        return;
    }
    while (osMessageQueueGet(g_prov.work_q, &idx, NULL, 0) == osOK) {
        (void)osMessageQueuePut(g_prov.free_q, &idx, 0, 0);
    }
}

// ==================== bond store ====================

static void bonds_lock(void)
{
    if (g_prov.bonds_mutex != NULL) {
        (void)osMutexAcquire(g_prov.bonds_mutex, osWaitForever);
    }
}

static void bonds_unlock(void)
{
    if (g_prov.bonds_mutex != NULL) {
        (void)osMutexRelease(g_prov.bonds_mutex);
    }
}

static void bonds_save_snapshot(void)
{
    // Copy under the mutex, then write Flash NVS without holding it so bleGatt
    // LTK lookups are never blocked by NVS latency.
    bonds_lock();
    memcpy(&g_bonds_save_buf, &g_bonds, sizeof(g_bonds_save_buf));
    g_prov.bond_save_pending = false;
    bonds_unlock();

    if (storage_nvs_write(NVS_USER, BLE_PROV_BOND_NVS_KEY, &g_bonds_save_buf, sizeof(g_bonds_save_buf)) < 0) {
        LOG_SVC_ERROR(LOG_TAG "failed to save pairing keys\r\n");
    }
}

static void bonds_save_if_pending(void)
{
    if (g_prov.bond_save_pending) {
        bonds_save_snapshot();
    }
}

static void bonds_load(void)
{
    ble_prov_bond_store_t *stored = (ble_prov_bond_store_t *)buffer_calloc(1, sizeof(*stored));

    bonds_lock();
    g_bonds.magic = BLE_PROV_BOND_MAGIC;
    g_bonds.count = 0;
    g_bond_store_loaded = true;
    bonds_unlock();
    if (stored == NULL) {
        return;
    }
    if (storage_nvs_read(NVS_USER, BLE_PROV_BOND_NVS_KEY, stored, sizeof(*stored)) > 0 &&
        stored->magic == BLE_PROV_BOND_MAGIC && stored->count <= BLE_PROV_BOND_MAX) {
        bonds_lock();
        memcpy(&g_bonds, stored, sizeof(g_bonds));
        bonds_unlock();
        LOG_SVC_INFO(LOG_TAG "%u bonded client(s) loaded\r\n", (unsigned)stored->count);
    }
    buffer_free(stored);
}

static void bonds_forget(void)
{
    bonds_lock();
    g_bonds.count = 0;
    g_prov.bond_save_pending = true;
    bonds_unlock();
    bonds_save_snapshot();
}

static int bond_find_locked(const uint8_t dev_addr[6])
{
    for (uint32_t i = 0; i < g_bonds.count; i++) {
        if (memcmp(g_bonds.bonds[i].dev_addr, dev_addr, 6) == 0) {
            return (int)i;
        }
    }
    return -1;
}

// ==================== HAL callbacks (HAL thread) ====================

static void hal_on_connect(const uint8_t dev_addr[6])
{
    (void)dev_addr;
    if (!prov_post_simple(PROV_MSG_CONNECT, 50)) {
        LOG_SVC_WARN(LOG_TAG "service queue full, connect dropped\r\n");
    }
}

static void hal_on_disconnect(const uint8_t dev_addr[6], uint16_t reason)
{
    (void)dev_addr;
    (void)reason;
    if (!prov_post_simple(PROV_MSG_DISCONNECT, 50)) {
        LOG_SVC_WARN(LOG_TAG "service queue full, disconnect dropped\r\n");
    }
}

static void hal_on_write(const uint8_t dev_addr[6], uint16_t handle, const uint8_t *data, uint16_t len, bool with_response)
{
    uint32_t idx;
    ble_prov_msg_t *msg;

    if (handle != g_chars[SL_CTPROV_CHAR_C2D].handle) {
        LOG_SVC_WARN(LOG_TAG "write to unexpected handle 0x%04X rejected\r\n", handle);
        if (with_response) {
            sl_ble_gatt_write_error(dev_addr, handle, SL_BLE_GATT_ATT_ERR_WRITE_NOT_PERMITTED);
        }
        return;
    }

    // Enqueue BEFORE acknowledging the ATT Write Request so a full queue is
    // signalled to the client instead of silently dropping fragments.
    msg = prov_msg_alloc(&idx, 50);
    if (msg == NULL) {
        LOG_SVC_WARN(LOG_TAG "write queue full, fragment rejected\r\n");
        if (with_response) {
            sl_ble_gatt_write_error(dev_addr, handle, SL_BLE_GATT_ATT_ERR_APP_BUSY);
        }
        return;
    }

    msg->type = PROV_MSG_WRITE;
    memcpy(msg->u.write.dev_addr, dev_addr, 6);
    msg->u.write.handle        = handle;
    msg->u.write.with_response = with_response;
    msg->u.write.len           = (len > sizeof(msg->u.write.data)) ? (uint16_t)sizeof(msg->u.write.data) : len;
    memcpy(msg->u.write.data, data, msg->u.write.len);
    if (!prov_msg_post(idx)) {
        if (with_response) {
            sl_ble_gatt_write_error(dev_addr, handle, SL_BLE_GATT_ATT_ERR_APP_BUSY);
        }
        return;
    }

    if (with_response) {
        sl_ble_gatt_write_response(dev_addr);
    }
}

static void hal_on_read(const uint8_t dev_addr[6], uint16_t handle, uint16_t offset)
{
    uint8_t meta[SL_CTPROV_META_MAX_LEN];
    uint8_t len;

    // META is the only readable attribute; the HAL thread may call blocking
    // SDK functions (it is not the SDK event thread)
    len = sl_ble_ctprov_meta(meta, g_prov.name, SL_CTPROV_FLAG_PROVISIONABLE);
    if (handle != g_chars[SL_CTPROV_CHAR_META].handle || len == 0) {
        sl_ble_gatt_read_error(dev_addr, handle, offset, SL_BLE_GATT_ATT_ERR_READ_NOT_PERMITTED);
        return;
    }
    if (offset > len) {
        sl_ble_gatt_read_error(dev_addr, handle, offset, SL_BLE_GATT_ATT_ERR_INVALID_OFFSET);
        return;
    }
    sl_ble_gatt_read_response(dev_addr, handle, offset,
                              (offset < len) ? &meta[offset] : meta,
                              (uint16_t)(len - offset));
}

static void hal_on_subscribe(const uint8_t dev_addr[6], uint16_t handle, bool enabled)
{
    (void)dev_addr;
    if (handle == g_chars[SL_CTPROV_CHAR_D2C].handle) {
        uint32_t idx;
        ble_prov_msg_t *msg = prov_msg_alloc(&idx, 50);

        if (msg != NULL) {
            msg->type = PROV_MSG_SUBSCRIBE;
            msg->u.subscribed = enabled;
            (void)prov_msg_post(idx);
        } else {
            LOG_SVC_WARN(LOG_TAG "service queue full, subscribe update dropped\r\n");
        }
        LOG_SVC_INFO(LOG_TAG "D2C indications %s\r\n", enabled ? "on" : "off");
    }
}

static void hal_on_mtu(const uint8_t dev_addr[6], uint16_t mtu)
{
    (void)dev_addr;
    LOG_SVC_INFO(LOG_TAG "link MTU %u\r\n", mtu);
}

static void hal_on_encrypt(const uint8_t dev_addr[6], bool encrypted)
{
    LOG_SVC_INFO(LOG_TAG "link %s: %02X:%02X:%02X:%02X:%02X:%02X\r\n", encrypted ? "encrypted" : "not encrypted",
                 dev_addr[5], dev_addr[4], dev_addr[3], dev_addr[2], dev_addr[1], dev_addr[0]);
}

static bool hal_is_bonded(const uint8_t dev_addr[6])
{
    bool bonded;

    bonds_lock();
    bonded = (bond_find_locked(dev_addr) >= 0);
    bonds_unlock();
    return bonded;
}

static bool hal_on_ltk_request(const uint8_t dev_addr[6], uint16_t ediv, const uint8_t rand[SL_BLE_GATT_RAND_LEN],
                               uint8_t ltk[SL_BLE_GATT_LTK_LEN])
{
    bool found = false;
    bool addr_updated = false;
    bool has_diversifier = (ediv != 0);

    for (size_t b = 0; b < SL_BLE_GATT_RAND_LEN; b++) {
        if (rand[b] != 0) {
            has_diversifier = true;
            break;
        }
    }

    bonds_lock();
    int index = bond_find_locked(dev_addr);
    if (index >= 0 && g_bonds.bonds[index].ediv == ediv &&
        memcmp(g_bonds.bonds[index].rand, rand, SL_BLE_GATT_RAND_LEN) == 0) {
        memcpy(ltk, g_bonds.bonds[index].ltk, SL_BLE_GATT_LTK_LEN);
        found = true;
    } else if (has_diversifier) {
        // Mobile peers (iOS/Android) rotate RPA addresses between connections;
        // legacy bonds uniquely identify the key by non-zero (ediv, rand).
        for (uint32_t i = 0; i < g_bonds.count; i++) {
            if (g_bonds.bonds[i].ediv == ediv &&
                memcmp(g_bonds.bonds[i].rand, rand, SL_BLE_GATT_RAND_LEN) == 0) {
                memcpy(ltk, g_bonds.bonds[i].ltk, SL_BLE_GATT_LTK_LEN);
                memcpy(g_bonds.bonds[i].dev_addr, dev_addr, 6);
                g_prov.bond_save_pending = true;
                found = true;
                addr_updated = true;
                break;
            }
        }
    }
    bonds_unlock();

    if (addr_updated) {
        LOG_SVC_INFO(LOG_TAG "matched bond by (ediv=0x%04X, rand) for rotated peer address\r\n", ediv);
        (void)prov_post_simple(PROV_MSG_BOND_SAVE, 0);
    } else if (!found) {
        LOG_SVC_WARN(LOG_TAG "no pairing key for this client, encryption refused\r\n");
    }
    return found;
}

static void hal_on_bond(const sl_ble_gatt_bond_t *bond)
{
    uint32_t count;

    bonds_lock();
    int index = bond_find_locked(bond->dev_addr);

    // Reported again at every re-encryption with a stored key: only a new or
    // changed key is worth a flash write
    if (index >= 0 && memcmp(&g_bonds.bonds[index], bond, sizeof(*bond)) == 0) {
        bonds_unlock();
        return;
    }

    if (index < 0) {
        if (g_bonds.count >= BLE_PROV_BOND_MAX) {
            // Oldest entry first: drop it for the new client
            memmove(&g_bonds.bonds[0], &g_bonds.bonds[1], (BLE_PROV_BOND_MAX - 1) * sizeof(g_bonds.bonds[0]));
            g_bonds.count = BLE_PROV_BOND_MAX - 1;
        }
        index = (int)g_bonds.count++;
    }
    g_bonds.bonds[index] = *bond;
    count = g_bonds.count;
    g_prov.bond_save_pending = true;
    bonds_unlock();

    LOG_SVC_INFO(LOG_TAG "pairing keys stored for %02X:%02X:%02X:%02X:%02X:%02X (%u/%u)\r\n",
                 bond->dev_addr[5], bond->dev_addr[4], bond->dev_addr[3], bond->dev_addr[2], bond->dev_addr[1],
                 bond->dev_addr[0], (unsigned)count, BLE_PROV_BOND_MAX);
    // Persist asynchronously on the bleProv thread to keep Flash NVS I/O off bleGatt
    (void)prov_post_simple(PROV_MSG_BOND_SAVE, 0);
}

static const sl_ble_gatt_cbs_t g_hal_cbs = {
    .on_connect     = hal_on_connect,
    .on_disconnect  = hal_on_disconnect,
    .on_write       = hal_on_write,
    .on_read        = hal_on_read,
    .on_subscribe   = hal_on_subscribe,
    .on_mtu         = hal_on_mtu,
    .on_encrypt     = hal_on_encrypt,
    .is_bonded     = hal_is_bonded,
    .on_ltk_request = hal_on_ltk_request,
    .on_bond        = hal_on_bond,
};

// ==================== dispatcher backend ====================

static void cb_device_info(void *user, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    ble_prov_config_device_info(data, result);
}

static void cb_capabilities(void *user, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    ble_prov_config_capabilities(data, result);
}

static void cb_scan(void *user, const char *section, const char *cursor, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    ble_prov_config_scan(section, cursor, data, result);
    if (ble_prov_config_scan_paused_sta()) {
        g_prov.scan_ran  = true;
        // A fresh scan paused STA regardless of any earlier config.set in this
        // session (even if the sweep itself failed); clear delivered so cancelling
        // after scan still rejoins STA.
        g_prov.delivered = false;
    }
}

static void cb_config_set(void *user, const cJSON *sections, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    ble_prov_config_set(sections, data, result);
    if (result->code == CTPROV_OK) {
        // Stored: bring it up on the apply thread so this link stays responsive.
        // BUSY is raised here, not by the apply thread: this thread can see the
        // next request before that thread gets to run.
        g_prov.delivered = true;
        g_prov.apply_config_pending = true;
        ble_prov_config_set_applying(true);
        apply_request();
    }
}

static void cb_config_get(void *user, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    ble_prov_config_get(data, result);
}

static void cb_session_close(void *user)
{
    (void)user;
    g_prov.close_pending = true;
}

static const ct_prov_backend_t g_backend = {
    .user          = NULL,
    .device_info   = cb_device_info,
    .capabilities  = cb_capabilities,
    .scan          = cb_scan,
    .config_set    = cb_config_set,
    .config_get    = cb_config_get,
    .session_close = cb_session_close,
};

// ==================== link output ====================

static void send_packet(uint8_t kind, const uint8_t *payload, uint16_t len)
{
    ct_prov_slicer_t slicer;
    uint16_t mtu = sl_ble_gatt_mtu();
    uint16_t frame_len;
    int32_t status = SL_BLE_GATT_SUCCESS;

    if (!g_prov.subscribed) {
        LOG_SVC_WARN(LOG_TAG "response dropped: D2C is not subscribed\r\n");
        return;
    }
    if (mtu < SL_BLE_GATT_ATT_MTU_DEFAULT) {
        mtu = SL_BLE_GATT_ATT_MTU_DEFAULT;
    }
    if (mtu > (uint16_t)(SL_BLE_GATT_ATT_VALUE_MAX + 3U)) {
        mtu = (uint16_t)(SL_BLE_GATT_ATT_VALUE_MAX + 3U);
    }
    if (!ct_prov_slicer_init(&slicer, kind, g_prov.tx_message_id++, payload, len, mtu)) {
        LOG_SVC_ERROR(LOG_TAG "response does not fit the link (len=%u mtu=%u)\r\n", len, mtu);
        return;
    }
    while ((frame_len = ct_prov_slicer_next(&slicer, g_frame, sizeof(g_frame))) > 0 && status == SL_BLE_GATT_SUCCESS) {
        status = sl_ble_gatt_indicate(g_chars[SL_CTPROV_CHAR_D2C].handle, g_frame, frame_len);
    }
    if (status != SL_BLE_GATT_SUCCESS) {
        LOG_SVC_ERROR(LOG_TAG "indication failed: %ld\r\n", (long)status);
    }
}

static void send_protocol_error(ct_prov_err_t code, const char *message)
{
    uint16_t len = ct_prov_dispatch_protocol_error(&g_session, code, message, g_tx, sizeof(g_tx));

    LOG_SVC_WARN(LOG_TAG "protocol error: %s (%s)\r\n", ct_prov_err_name(code), message);
    if (len > 0) {
        send_packet(CTPROV_PACKET_EVENT, g_tx, len);
    }
}

// ==================== window state ====================

/// @brief Name suffix "<MODEL>-XXXXXX" -> the 3 MAC bytes in display order
static void mac_suffix_from_name(uint8_t suffix[3])
{
    const char *hex = &g_prov.name[strlen(g_prov.name) - 6];

    memset(suffix, 0, 3);
    for (int i = 0; i < 6; i++) {
        char c = hex[i];
        uint8_t nibble = (c >= '0' && c <= '9') ? (uint8_t)(c - '0') : (uint8_t)(c - 'A' + 10);
        suffix[i / 2] |= (uint8_t)(nibble << ((i % 2) ? 0 : 4));
    }
}

/// @brief Wi-Fi chip up, HAL callbacks registered, GATT database present.
///        Blocking; false when the chip did not come up in time or close was requested.
static bool ble_prov_prepare(void)
{
    uint8_t adv[SL_BLE_GATT_ADV_DATA_MAX];
    uint8_t scan_rsp[SL_BLE_GATT_ADV_DATA_MAX];
    uint8_t mac_suffix[3];
    int32_t status;

    for (uint32_t waited = 0; !sl_si91x_is_device_initialized(); waited += 500) {
        if (!g_prov.want_open || g_prov.stop_requested || sl_net_wifi_is_recovering()) {
            return false;
        }
        if (waited >= BLE_PROV_NWP_READY_WAIT_MS) {
            LOG_SVC_ERROR(LOG_TAG "Wi-Fi chip is not up, provisioning window not opened\r\n");
            return false;
        }
        osDelay(500);
    }
    if (sl_ble_gatt_profile_is_valid()) {
        return true;
    }
    // A fresh NWP driver instance starts with an empty callback table: always
    // re-register HAL callbacks whenever the GATT profile needs rebuilding.
    status = sl_ble_gatt_init(&g_hal_cbs);
    if (status != SL_BLE_GATT_SUCCESS) {
        LOG_SVC_ERROR(LOG_TAG "BLE HAL init failed: %ld\r\n", (long)status);
        return false;
    }
    ble_prov_config_device_name(g_prov.name, sizeof(g_prov.name));
    sl_ble_ctprov_profile_init(&g_profile, g_chars);
    status = sl_ble_gatt_profile_create(&g_profile);
    if (status != SL_BLE_GATT_SUCCESS) {
        LOG_SVC_ERROR(LOG_TAG "GATT profile creation failed: %ld\r\n", (long)status);
        return false;
    }
    mac_suffix_from_name(mac_suffix);
    status = sl_ble_gatt_adv_data_set(adv, sl_ble_ctprov_adv_data(adv, SL_CTPROV_MODEL_CODE_NE301, mac_suffix,
                                                                  SL_CTPROV_FLAG_PROVISIONABLE),
                                      scan_rsp, sl_ble_ctprov_scan_response(scan_rsp, g_prov.name));
    if (status != SL_BLE_GATT_SUCCESS) {
        LOG_SVC_ERROR(LOG_TAG "advertising data rejected: %ld\r\n", (long)status);
        sl_ble_gatt_profile_remove();
        return false;
    }
    LOG_SVC_INFO(LOG_TAG "GATT profile ready, device name %s\r\n", g_prov.name);
    return true;
}

static void session_reset(void)
{
    ct_prov_assembler_reset(&g_rx);
    ct_prov_session_init(&g_session);
    ble_prov_config_scan_reset();
    g_prov.subscribed     = false;
    g_prov.close_pending  = false;
    g_prov.tx_message_id  = 0;
}

static bool adv_start(void)
{
    int32_t status = sl_ble_gatt_adv_start();

    if (status != SL_BLE_GATT_SUCCESS) {
        LOG_SVC_ERROR(LOG_TAG "advertising failed to start: %ld\r\n", (long)status);
        return false;
    }
    g_prov.state = PROV_ADVERTISING;
    LOG_SVC_INFO(LOG_TAG "advertising as %s\r\n", g_prov.name);
    return true;
}

static void window_open(void)
{
    session_reset();
    g_prov.delivered     = false;
    g_prov.scan_ran      = false;
    g_prov.last_activity = (uint32_t)rtc_get_uptime_ms();

    if (sl_net_wifi_is_recovering() || !ble_prov_prepare() ||
        !g_prov.want_open || g_prov.stop_requested || sl_net_wifi_is_recovering() ||
        !adv_start()) {
        g_prov.state = PROV_OFF;
    }
}

static void window_close(const char *why)
{
    bool need_scan_rejoin = g_prov.scan_ran && !g_prov.delivered && !g_prov.stop_requested;

    g_prov.scan_ran  = false;
    g_prov.delivered = false;
    session_reset();
    if (sl_ble_gatt_is_connected()) {
        sl_ble_gatt_disconnect();
    }
    sl_ble_gatt_adv_stop();
    g_prov.state = PROV_OFF;
    LOG_SVC_INFO(LOG_TAG "provisioning window closed (%s)\r\n", why);

    if (need_scan_rejoin) {
        g_prov.rejoin_pending = true;
        ble_prov_config_set_applying(true);
        apply_request();
    }
}

static void ble_prov_apply_thread(void *argument)
{
    (void)argument;

    for (;;) {
        osSemaphoreAcquire(g_prov.apply_sem, osWaitForever);
        if (g_prov.apply_config_pending) {
            g_prov.apply_config_pending = false;
            g_prov.rejoin_pending = false;
            // Refresh the shared sleep timer across potentially long network apply
            // (Wi-Fi retry / cellular / HaLow) so low-power 90s idle sleep does not
            // fire mid-apply.
            web_server_ap_sleep_timer_reset();
            ble_prov_config_apply();
            web_server_ap_sleep_timer_reset();
            // BUSY was raised by the thread that stored the configuration
            ble_prov_config_set_applying(false);
        } else if (g_prov.rejoin_pending) {
            g_prov.rejoin_pending = false;
            ble_prov_config_scan_rejoin();
            ble_prov_config_set_applying(false);
        }
    }
}

static void apply_request(void)
{
    if (!g_prov.apply_thread_started) {
        static const osThreadAttr_t apply_attr = {
            .name = "bleProvApply",
            .priority = (osPriority_t) osPriorityBelowNormal,
            .stack_mem = g_apply_stack,
            .stack_size = sizeof(g_apply_stack),
        };
        if (osThreadNew(ble_prov_apply_thread, NULL, &apply_attr) == NULL) {
            LOG_SVC_ERROR(LOG_TAG "apply thread unavailable\r\n");
            g_prov.apply_config_pending = false;
            g_prov.rejoin_pending = false;
            ble_prov_config_set_applying(false);
            return;
        }
        g_prov.apply_thread_started = true;
    }
    osSemaphoreRelease(g_prov.apply_sem);
}

// ==================== service thread ====================

static void handle_write(const ble_prov_write_t *item)
{
    uint32_t now = (uint32_t)rtc_get_uptime_ms();
    ct_prov_packet_t packet;
    const char *reason = NULL;
    ct_prov_feed_result_t feed;
    uint16_t len;
    uint8_t out_kind = CTPROV_PACKET_RESPONSE;

    if (g_prov.state != PROV_CONNECTED && g_prov.state != PROV_READY) {
        return;
    }
    g_prov.state         = PROV_READY;
    g_prov.last_activity = now;
    // Active BLE provisioning traffic keeps the shared AP/BLE sleep timer alive
    web_server_ap_sleep_timer_reset();

    if (ct_prov_assembler_expire(&g_rx, now)) {
        send_protocol_error(CTPROV_ERR_INVALID_MESSAGE, "fragment reassembly timeout");
    }
    feed = ct_prov_assembler_feed(&g_rx, item->data, item->len, now, &packet, &reason);
    if (feed == CTPROV_FEED_REJECTED) {
        send_protocol_error(CTPROV_ERR_INVALID_MESSAGE, reason);
        return;
    }
    if (feed != CTPROV_FEED_COMPLETE) {
        return;
    }
    if (packet.kind != CTPROV_PACKET_REQUEST || packet.len == 0) {
        send_protocol_error(CTPROV_ERR_INVALID_MESSAGE, packet.len ? "unexpected packet kind" : "empty packet");
        return;
    }

    LOG_SVC_INFO(LOG_TAG "request (%u bytes)\r\n", packet.len);
    len = ct_prov_dispatch_request(&g_session, &g_backend, packet.bytes, packet.len, g_tx, sizeof(g_tx), &out_kind);
    if (len == 0) {
        send_protocol_error(CTPROV_ERR_INTERNAL_ERROR, "response does not fit");
        return;
    }
    send_packet(out_kind, g_tx, len);
    // Refresh again after completing the request (e.g. ~10s communication.scan)
    // so the shared AP/low-power idle countdown starts from response completion.
    g_prov.last_activity = (uint32_t)rtc_get_uptime_ms();
    web_server_ap_sleep_timer_reset();

    if (g_prov.close_pending) {
        // session.close was answered: drop the client link; handle_disconnect()
        // resets the session and resumes advertising while AP stays open.
        sl_ble_gatt_disconnect();
    }
}

static void handle_disconnect(void)
{
    bool need_scan_rejoin = g_prov.scan_ran && !g_prov.delivered && !g_prov.stop_requested;

    g_prov.scan_ran  = false;
    g_prov.delivered = false;
    session_reset();

    if (sl_net_wifi_is_recovering() || !sl_ble_gatt_profile_is_valid()) {
        // NWP recovery invalidated the GATT server; wait for handle_tick() to
        // rebuild and resume advertising once recovery finishes.
        g_prov.state = PROV_OFF;
        return;
    }

    if (need_scan_rejoin) {
        g_prov.rejoin_pending = true;
        ble_prov_config_set_applying(true);
        apply_request();
    }

    if (!g_prov.want_open || g_prov.stop_requested) {
        window_close(g_prov.stop_requested ? "service stopped" : "ap closed");
        return;
    }

    // Stay open in sync with AP: resume advertising for the next session.
    // If NWP is momentarily busy (e.g. applying Wi-Fi), handle_tick() retries.
    if (!adv_start()) {
        g_prov.state = PROV_OFF;
    }
}

static void handle_tick(uint32_t now)
{
    if (!g_prov.want_open) {
        if (g_prov.state != PROV_OFF) {
            window_close("ap closed");
        } else if (sl_ble_gatt_is_connected()) {
            // Reap any peer that connected in the close-vs-connect race window.
            (void)sl_ble_gatt_disconnect();
        }
        return;
    }

    if (sl_net_wifi_is_recovering() || !sl_si91x_is_device_initialized()) {
        // Wi-Fi chip is booting or recovering; wait for it to come back before
        // rebuilding the GATT server or issuing BLE commands.
        if (g_prov.state != PROV_OFF) {
            g_prov.scan_ran  = false;
            g_prov.delivered = false;
            session_reset();
            g_prov.state = PROV_OFF;
        }
        return;
    }

    if (!sl_ble_gatt_profile_is_valid()) {
        // Fresh boot or a recovery path rebooted the Wi-Fi chip: database,
        // callbacks and link are gone; rebuild and resume advertising in sync
        // with AP.
        if (g_prov.state != PROV_OFF) {
            LOG_SVC_WARN(LOG_TAG "Wi-Fi chip was restarted, rebuilding the BLE server\r\n");
            g_prov.scan_ran  = false;
            g_prov.delivered = false;
            session_reset();
            g_prov.state = PROV_OFF;
        }
        if (ble_prov_prepare() && g_prov.want_open && !g_prov.stop_requested && !sl_net_wifi_is_recovering()) {
            (void)adv_start();
        }
        return;
    }

    if (g_prov.state == PROV_OFF) {
        // Disconnect any stale HAL link before attempting to resume advertising.
        if (sl_ble_gatt_is_connected()) {
            (void)sl_ble_gatt_disconnect();
            return;
        }
        // Previous open/adv_start failed transiently (e.g. NWP busy): retry.
        (void)adv_start();
        return;
    }

    if (g_prov.state == PROV_ADVERTISING) {
        // Guard with !is_connected(): bleGatt clears advertising and sets connected
        // before PROV_MSG_CONNECT is dequeued here.
        if (!sl_ble_gatt_is_advertising() && !sl_ble_gatt_is_connected()) {
            (void)adv_start();
        }
        return;
    }

    // Connected session: if the HAL link is already gone (e.g. a disconnect event
    // was dropped when the queue was full), recover immediately instead of waiting
    // for the 5-minute idle timeout.
    if (!sl_ble_gatt_is_connected()) {
        handle_disconnect();
        return;
    }

    // A client that stopped writing leaves half a packet behind: drop it once
    // it is past the timeout instead of waiting for its next write
    if (ct_prov_assembler_expire(&g_rx, now)) {
        send_protocol_error(CTPROV_ERR_INVALID_MESSAGE, "fragment reassembly timeout");
    }

    // Connected session: drop a silent/zombie peer back to advertising so
    // another client can connect, without closing the BLE window.
    if ((uint32_t)(now - g_prov.last_activity) >= BLE_PROV_SESSION_IDLE_MS) {
        LOG_SVC_INFO(LOG_TAG "dropping idle BLE session (%u ms silent)\r\n",
                     (unsigned)(now - g_prov.last_activity));
        if (sl_ble_gatt_disconnect() == SL_BLE_GATT_SUCCESS) {
            g_prov.last_activity = now;
        }
    }
}

static void ble_prov_worker(void *argument)
{
    (void)argument;

    while (!g_prov.stop_requested) {
        uint32_t idx = 0;
        osStatus_t st = osMessageQueueGet(g_prov.work_q, &idx, NULL, 500);

        bonds_save_if_pending();
        if (st != osOK) {
            continue;
        }

        ble_prov_msg_t *msg = &g_prov_msg_pool[idx];
        ble_prov_msg_type_t type = msg->type;

        if (type == PROV_MSG_STOP) {
            (void)osMessageQueuePut(g_prov.free_q, &idx, 0, 0);
            break;
        }

        switch (type) {
            case PROV_MSG_OPEN:
                if (g_prov.want_open && g_prov.state == PROV_OFF) {
                    window_open();
                }
                break;

            case PROV_MSG_CLOSE:
                if (!g_prov.want_open && g_prov.state != PROV_OFF) {
                    window_close("ap closed");
                }
                break;

            case PROV_MSG_CONNECT:
                if (g_prov.state != PROV_OFF && g_prov.want_open && !g_prov.stop_requested) {
                    session_reset();
                    g_prov.delivered     = false;
                    g_prov.scan_ran      = false;
                    g_prov.state         = PROV_CONNECTED;
                    g_prov.last_activity = (uint32_t)rtc_get_uptime_ms();
                    // A BLE peer connecting refreshes the shared AP/BLE sleep
                    // timer, mirroring AP client association.
                    web_server_ap_sleep_timer_reset();
                } else if (sl_ble_gatt_is_connected()) {
                    // Peer connected right as the window closed: drop it so the
                    // single peripheral slot is never leaked to a zombie link.
                    (void)sl_ble_gatt_disconnect();
                }
                break;

            case PROV_MSG_SUBSCRIBE:
                if (g_prov.state != PROV_OFF) {
                    g_prov.subscribed    = msg->u.subscribed;
                    g_prov.last_activity = (uint32_t)rtc_get_uptime_ms();
                    web_server_ap_sleep_timer_reset();
                }
                break;

            case PROV_MSG_WRITE:
                if (g_prov.state != PROV_OFF) {
                    handle_write(&msg->u.write);
                }
                break;

            case PROV_MSG_DISCONNECT:
                if (g_prov.state == PROV_CONNECTED || g_prov.state == PROV_READY) {
                    handle_disconnect();
                }
                break;

            case PROV_MSG_TICK:
                g_prov.tick_pending = false;
                if (g_prov.state != PROV_OFF || g_prov.want_open || sl_ble_gatt_is_connected()) {
                    handle_tick((uint32_t)rtc_get_uptime_ms());
                }
                break;

            case PROV_MSG_BOND_SAVE:
                // Already flushed at loop top
                break;

            default:
                break;
        }

        (void)osMessageQueuePut(g_prov.free_q, &idx, 0, 0);
    }

    bonds_save_if_pending();
    if (g_prov.state != PROV_OFF) {
        window_close("service stopped");
    }
    g_prov.worker = NULL;
    osThreadExit();
}

static void ble_prov_tick(void *argument)
{
    (void)argument;
    if (!g_prov.running || g_prov.tick_pending) {
        return;
    }
    g_prov.tick_pending = true;
    if (!prov_post_simple(PROV_MSG_TICK, 0)) {
        g_prov.tick_pending = false;
    }
}

// ==================== debug command ====================

static int ble_prov_cmd(int argc, char *argv[])
{
    if (argc < 2) {
        printf("Usage: bleprov <status|on|off|bonds|forget>\r\n");
        return -1;
    }
    if (strcmp(argv[1], "status") == 0) {
        uint32_t bond_count;
        bonds_lock();
        bond_count = g_bonds.count;
        bonds_unlock();
        printf("ble prov: window=%s want=%u state=%s profile=%u adv=%u conn=%u enc=%u mtu=%u bonds=%u/%u\r\n",
               ble_prov_service_is_active() ? "open" : "closed", g_prov.want_open ? 1 : 0,
               s_state_name[g_prov.state],
               sl_ble_gatt_profile_is_valid() ? 1 : 0, sl_ble_gatt_is_advertising() ? 1 : 0,
               sl_ble_gatt_is_connected() ? 1 : 0, sl_ble_gatt_is_encrypted() ? 1 : 0, sl_ble_gatt_mtu(),
               (unsigned)bond_count, BLE_PROV_BOND_MAX);
        return 0;
    }
    if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0) {
        bool want = (argv[1][1] == 'n');
        if (!g_prov.running) {
            printf("ble prov: service is not running\r\n");
            return -1;
        }
        if (want) {
            ble_prov_service_open();
        } else {
            ble_prov_service_close();
        }
        printf("ble prov: provisioning window %s requested\r\n", want ? "open" : "close");
        return 0;
    }
    if (strcmp(argv[1], "bonds") == 0) {
        ble_prov_bond_store_t snap;
        bonds_lock();
        memcpy(&snap, &g_bonds, sizeof(snap));
        bonds_unlock();
        for (uint32_t i = 0; i < snap.count; i++) {
            const sl_ble_gatt_bond_t *bond = &snap.bonds[i];
            printf("  [%u] %02X:%02X:%02X:%02X:%02X:%02X ediv=0x%04X sc=%u\r\n", (unsigned)i, bond->dev_addr[5],
                   bond->dev_addr[4], bond->dev_addr[3], bond->dev_addr[2], bond->dev_addr[1], bond->dev_addr[0],
                   bond->ediv, bond->secure_connections ? 1 : 0);
        }
        printf("ble prov: %u bonded client(s)\r\n", (unsigned)snap.count);
        return 0;
    }
    if (strcmp(argv[1], "forget") == 0) {
        // The clients keep their side of the pairing: remove it there too before reconnecting
        bonds_forget();
        printf("ble prov: pairing keys cleared\r\n");
        return 0;
    }
    printf("Usage: bleprov <status|on|off|bonds|forget>\r\n");
    return -1;
}

static debug_cmd_reg_t ble_prov_cmd_table[] = {
    { "bleprov", "BLE provisioning: bleprov <status|on|off|bonds|forget>", ble_prov_cmd },
};

// ==================== public API ====================

void ble_prov_service_open(void)
{
    if (g_prov.stop_requested) {
        return;
    }
    g_prov.want_open = true;
    if (g_prov.running) {
        (void)prov_post_simple(PROV_MSG_OPEN, 50);
    }
}

void ble_prov_service_close(void)
{
    bool was_open = g_prov.want_open || (g_prov.state != PROV_OFF);

    g_prov.want_open = false;
    if (g_prov.running && was_open) {
        (void)prov_post_simple(PROV_MSG_CLOSE, 50);
    }
}

aicam_bool_t ble_prov_service_is_active(void)
{
    return (g_prov.state != PROV_OFF) ? AICAM_TRUE : AICAM_FALSE;
}

void ble_prov_service_factory_reset(void)
{
    uint32_t waited = 0;

    // End any session first so nothing can accept a new config.set, then wait
    // for both the service worker and any in-flight config apply to finish
    // before the caller resets json_config_mgr.
    (void)ble_prov_service_stop();
    while (ble_prov_config_is_applying() && waited < BLE_PROV_APPLY_EXIT_WAIT_MS) {
        osDelay(BLE_PROV_WORKER_EXIT_POLL_MS);
        waited += BLE_PROV_WORKER_EXIT_POLL_MS;
    }
    if (ble_prov_config_is_applying()) {
        LOG_SVC_WARN(LOG_TAG "config apply is still busy after %u ms, proceeding with factory reset\r\n", waited);
    }
    ble_prov_config_reset_persisted();
}

aicam_result_t ble_prov_service_init(void *config)
{
    (void)config;
    if (g_prov.bonds_mutex == NULL) {
        g_prov.bonds_mutex = osMutexNew(NULL);
    }
    if (!g_bond_store_loaded) {
        bonds_load();
    }
    debug_cmdline_register(ble_prov_cmd_table, 1);
    return AICAM_OK;
}

aicam_result_t ble_prov_service_start(void)
{
    static const osThreadAttr_t worker_attr = {
        .name = "bleProv",
        .priority = (osPriority_t) osPriorityBelowNormal,
        .stack_mem = g_worker_stack,
        .stack_size = sizeof(g_worker_stack),
    };

    if (g_prov.running) {
        return AICAM_OK;
    }
    if (g_prov.bonds_mutex == NULL) {
        g_prov.bonds_mutex = osMutexNew(NULL);
    }
    if (g_prov.free_q == NULL) {
        static const osMessageQueueAttr_t free_attr = {
            .name = "bleProvFree",
            .mq_mem = g_prov_free_q_mem,
            .mq_size = sizeof(g_prov_free_q_mem),
        };
        g_prov.free_q = osMessageQueueNew(BLE_PROV_MSG_QUEUE_LEN, sizeof(uint32_t), &free_attr);
        if (g_prov.free_q != NULL) {
            for (uint32_t i = 0; i < BLE_PROV_MSG_QUEUE_LEN; i++) {
                (void)osMessageQueuePut(g_prov.free_q, &i, 0, 0);
            }
        }
    }
    if (g_prov.work_q == NULL) {
        static const osMessageQueueAttr_t work_attr = {
            .name = "bleProvWork",
            .mq_mem = g_prov_work_q_mem,
            .mq_size = sizeof(g_prov_work_q_mem),
        };
        g_prov.work_q = osMessageQueueNew(BLE_PROV_MSG_QUEUE_LEN, sizeof(uint32_t), &work_attr);
    }
    if (g_prov.apply_sem == NULL) {
        g_prov.apply_sem = osSemaphoreNew(1, 0, NULL);
    }
    if (g_prov.free_q == NULL || g_prov.work_q == NULL || g_prov.apply_sem == NULL) {
        return AICAM_ERROR_NO_MEMORY;
    }
    prov_queue_drain();
    g_prov.state          = PROV_OFF;
    g_prov.stop_requested = false;
    g_prov.tick_pending   = false;
    g_prov.running        = true;
    g_prov.worker = osThreadNew(ble_prov_worker, NULL, &worker_attr);
    if (g_prov.worker == NULL) {
        g_prov.running = false;
        return AICAM_ERROR_NO_MEMORY;
    }
    if (g_prov.timer == NULL) {
        g_prov.timer = osTimerNew(ble_prov_tick, osTimerPeriodic, NULL, NULL);
    }
    if (g_prov.timer != NULL) {
        osTimerStart(g_prov.timer, BLE_PROV_TICK_MS);
    }
    if (g_prov.want_open) {
        (void)prov_post_simple(PROV_MSG_OPEN, 50);
    }
    LOG_SVC_INFO(LOG_TAG "started (synced with AP lifecycle)\r\n");
    return AICAM_OK;
}

aicam_result_t ble_prov_service_stop(void)
{
    uint32_t waited = 0;

    g_prov.want_open = false;
    if (!g_prov.running && g_prov.worker == NULL) {
        return AICAM_OK;
    }
    if (g_prov.timer != NULL) {
        osTimerStop(g_prov.timer);
    }
    g_prov.stop_requested = true;
    g_prov.running        = false;
    (void)prov_post_simple(PROV_MSG_STOP, 100);
    while (g_prov.worker != NULL && waited < BLE_PROV_WORKER_EXIT_WAIT_MS) {
        osDelay(BLE_PROV_WORKER_EXIT_POLL_MS);
        waited += BLE_PROV_WORKER_EXIT_POLL_MS;
    }
    if (g_prov.worker != NULL) {
        LOG_SVC_WARN(LOG_TAG "worker still running %u ms after stop request\r\n", waited);
    }
    return AICAM_OK;
}

aicam_result_t ble_prov_service_deinit(void)
{
    ble_prov_service_stop();
    return AICAM_OK;
}

service_state_t ble_prov_service_get_state(void)
{
    return g_prov.running ? SERVICE_STATE_RUNNING : SERVICE_STATE_UNINITIALIZED;
}
