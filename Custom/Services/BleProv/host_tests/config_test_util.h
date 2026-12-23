/*
 * Call-ins shared by the config layer suites: run one operation of
 * ble_prov_config.c and keep its outcome.
 */
#ifndef BLE_PROV_HOST_TESTS_CONFIG_TEST_UTIL_H
#define BLE_PROV_HOST_TESTS_CONFIG_TEST_UTIL_H

#include <stdbool.h>
#include <stdint.h>

#include "ble_prov_config.h"

/// @brief True when the build offers every network interface (the "all on" profile).
#define BLE_PROV_TEST_ALL_INTERFACES \
    (NETIF_WIFI_HALOW_IS_ENABLE && NETIF_4G_CAT1_IS_ENABLE && NETIF_ETH_WAN_IS_ENABLE)

/// @brief Section payloads carrying every field the section declares.
#define PAYLOAD_WIFI_ALL \
    "{\"ssid\":\"Office\",\"password\":\"secret12\",\"bssid\":\"AA:BB:CC:DD:EE:FF\"}"
#define PAYLOAD_CELLULAR_ALL \
    "{\"apn\":\"cmiot.iot\",\"username\":\"device\",\"password\":\"pw123456\",\"pin\":\"1234\"," \
    "\"auth\":\"chap\",\"roaming\":true}"
#define PAYLOAD_HALOW_ALL "{\"ssid\":\"CT-HaLow\",\"password\":\"secret12\",\"country\":\"CN\"}"
#define PAYLOAD_ETH_STATIC \
    "{\"ip_mode\":\"static\",\"ip\":\"192.168.60.232\",\"gateway\":\"192.168.60.1\",\"netmask\":\"255.255.255.0\"}"
#define PAYLOAD_ETH_DHCP "{\"ip_mode\":\"dhcp\"}"
#define PAYLOAD_MQTT_ALL \
    "{\"enable\":true,\"host\":\"mqtt.example.com\",\"port\":8883,\"client_id\":\"NE301-1\"," \
    "\"username\":\"device\",\"password\":\"secret\",\"tls\":false,\"topic\":\"ct/NE301/data\",\"qos\":1}"
#define PAYLOAD_WEBHOOK_ALL "{\"enable\":true,\"url\":\"https://ops.example.com/hooks/camera\",\"secret\":\"whsec_x\"}"
#define PAYLOAD_COMM_WIFI "{\"type\":\"wifi\"}"
#define PAYLOAD_ALL_SECTIONS \
    "{\"wifi\":" PAYLOAD_WIFI_ALL ",\"cellular\":" PAYLOAD_CELLULAR_ALL ",\"halow\":" PAYLOAD_HALOW_ALL \
    ",\"ethernet\":" PAYLOAD_ETH_STATIC ",\"comm\":" PAYLOAD_COMM_WIFI ",\"mqtt\":" PAYLOAD_MQTT_ALL \
    ",\"webhook\":" PAYLOAD_WEBHOOK_ALL "}"

/// @brief Outcome of one operation. data is the response data tree: an empty
///        object after a failure.
typedef struct {
    ct_prov_result_t result;
    cJSON *data;
} config_call_t;

config_call_t caps_call(void);
config_call_t info_call(void);
config_call_t get_call(void);
config_call_t scan_call(const char *section, const char *cursor);
/// @brief config.set with the given "section name -> section object" JSON.
config_call_t set_call(const char *sections_json, const char *ctx);
void call_free(config_call_t *call);

/// @brief Child of a tree item by key (NULL when absent).
cJSON *item_of(const cJSON *parent, const char *key);
/// @brief String value of a key of the call's data ("" when absent or not a string).
const char *call_string(const config_call_t *call, const char *key);
/// @brief Declared section of a capabilities call by name (NULL when not declared).
cJSON *caps_section(const config_call_t *call, const char *name);
/// @brief True when the section's field list holds field.
bool caps_has_field(const cJSON *section, const char *field);
/// @brief True when both objects hold exactly the same key names.
bool same_keys(const cJSON *a, const cJSON *b);
/// @brief True when the capabilities of this unit declare the section.
bool section_declared(const char *name);
/// @brief Name of the first section of a config.set JSON ("" when there is none).
const char *section_of_json(const char *json);

/// @brief Number of calls the device services recorded since the reset.
uint32_t calls_total(void);
/// @brief Index of the first recorded call equal to text (UINT32_MAX when none).
uint32_t call_index(const char *text);

void expect_ok(const config_call_t *call, const char *ctx);
void expect_error(const config_call_t *call, ct_prov_err_t code, const char *ctx);
/// @brief Compare the call's data with the expected JSON, structurally.
void expect_data(const config_call_t *call, const char *json, const char *ctx);

void test_caps(void);
void test_info(void);
void test_set(void);
void test_apply(void);
void test_scan(void);
void test_get(void);

#endif
