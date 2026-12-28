#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "debug.h"
#include "fake_backend.h"
#include "fake_internal.h"

#define CALL_MAX 64
#define CALL_TEXT_MAX 200
#define NVS_PAIR_MAX 16
#define NVS_DATA_MAX 256

typedef struct {
    NVS_Type_t type;
    char key[32];
    uint8_t data[NVS_DATA_MAX];
    size_t len;
} nvs_pair_t;

fake_device_t fake;

static char s_calls[CALL_MAX][CALL_TEXT_MAX];
static uint32_t s_call_count;
static uint32_t s_alloc_calls;
static uint32_t s_live_allocs;
static nvs_pair_t s_nvs[NVS_PAIR_MAX];
static uint32_t s_nvs_count;

void fake_record(const char *fmt, ...)
{
    va_list args;
    char *slot = s_calls[s_call_count % CALL_MAX];

    va_start(args, fmt);
    vsnprintf(slot, CALL_TEXT_MAX, fmt, args);
    va_end(args);
    s_call_count++;
}

bool fake_failing(const char *token)
{
    if (fake.fail_token[0] == '\0' || strcmp(fake.fail_token, token) != 0) {
        return false;
    }
    fake.fail_token[0] = '\0';
    return true;
}

void fake_copy_text(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", (src != NULL) ? src : "");
}

void host_test_log(const char *level, const char *fmt, ...)
{
#ifdef BLE_PROV_HOST_TEST_LOG
    va_list args;

    va_start(args, fmt);
    fprintf(stderr, "[%s] ", level);
    vfprintf(stderr, fmt, args);
    va_end(args);
#else
    (void)level;
    (void)fmt;
#endif
}

// ==================== memory ====================

void *buffer_calloc(size_t count, size_t size)
{
    void *block;

    s_alloc_calls++;
    if (fake.alloc_fail_at == s_alloc_calls) {
        return NULL;
    }
    block = calloc(count, size);
    if (block != NULL) {
        s_live_allocs++;
    }
    return block;
}

void buffer_free(void *ptr)
{
    if (ptr != NULL) {
        s_live_allocs--;
    }
    free(ptr);
}

// ==================== NVS ====================

static nvs_pair_t *nvs_find(NVS_Type_t type, const char *key)
{
    for (uint32_t i = 0; i < s_nvs_count; i++) {
        if (s_nvs[i].type == type && strcmp(s_nvs[i].key, key) == 0) {
            return &s_nvs[i];
        }
    }
    return NULL;
}

int storage_nvs_write(NVS_Type_t type, const char *key, const void *data, size_t len)
{
    nvs_pair_t *pair = nvs_find(type, key);

    fake_record("nvs_write %s", key);
    if (fake_failing("nvs_write")) {
        return fake.fail_code;
    }
    if (len > NVS_DATA_MAX) {
        return -7;
    }
    if (pair == NULL) {
        if (s_nvs_count >= NVS_PAIR_MAX) {
            return -28;
        }
        pair = &s_nvs[s_nvs_count++];
        pair->type = type;
        fake_copy_text(pair->key, sizeof(pair->key), key);
    }
    memcpy(pair->data, data, len);
    pair->len = len;
    return (int)len;
}

int storage_nvs_read(NVS_Type_t type, const char *key, void *data, size_t len)
{
    nvs_pair_t *pair = nvs_find(type, key);

    if (pair == NULL) {
        return -2;
    }
    memcpy(data, pair->data, (len < pair->len) ? len : pair->len);
    return (int)pair->len;
}

int storage_nvs_delete(NVS_Type_t type, const char *key)
{
    nvs_pair_t *pair = nvs_find(type, key);

    if (pair == NULL) {
        return -2;
    }
    *pair = s_nvs[--s_nvs_count];
    return 0;
}

// ==================== test control ====================

void fake_reset(void)
{
    memset(&fake, 0, sizeof(fake));
    memset(s_calls, 0, sizeof(s_calls));
    s_call_count = 0;
    s_alloc_calls = 0;
    s_live_allocs = 0;
    memset(s_nvs, 0, sizeof(s_nvs));
    s_nvs_count = 0;

    fake_copy_text(fake.mac_address, sizeof(fake.mac_address), "02:35:39:2A:35:39");
    fake_copy_text(fake.serial_number, sizeof(fake.serial_number), "SN-TEST-0001");
    fake_copy_text(fake.power_supply_type, sizeof(fake.power_supply_type), "external");
    fake.upload_protocol = UPLOAD_PROTO_WEBHOOK;
    fake_copy_text(fake.webhook.auth_type, sizeof(fake.webhook.auth_type), "none");
    fake.mqtt.base_config.port = 1883;
    fake.ap_connected = true;

    // A unit with every module the build has code for: the communication
    // service reports Wi-Fi as available always, the others once their
    // module is up, and never a network the build leaves out
    fake.available_types = 1u << COMM_TYPE_WIFI;
#if NETIF_4G_CAT1_IS_ENABLE
    fake.available_types |= 1u << COMM_TYPE_CELLULAR;
#endif
#if NETIF_WIFI_HALOW_IS_ENABLE
    fake.available_types |= 1u << COMM_TYPE_HALOW;
#endif
#if NETIF_ETH_WAN_IS_ENABLE
    fake.available_types |= 1u << COMM_TYPE_POE;
#endif
}

uint32_t fake_call_count(const char *token)
{
    uint32_t total = 0;
    size_t len = strlen(token);

    for (uint32_t i = 0; i < s_call_count && i < CALL_MAX; i++) {
        const char *text = s_calls[i];

        if (strncmp(text, token, len) == 0 && (text[len] == '\0' || text[len] == ' ')) {
            total++;
        }
    }
    return total;
}

const char *fake_call(uint32_t index)
{
    return (index < s_call_count && index < CALL_MAX) ? s_calls[index] : "";
}

uint32_t fake_allocs_live(void)
{
    return s_live_allocs;
}
