/*
 * Host-test stand-in for Custom/Core/System/json_config_mgr.h: the persisted
 * configuration structures the config layer reads and writes. Buffer sizes and
 * field order follow the real header; fields the config layer never touches
 * are left out.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_JSON_CONFIG_MGR_H
#define BLE_PROV_HOST_TESTS_STUB_JSON_CONFIG_MGR_H

#include <stdint.h>

#include "aicam_types.h"
#include "netif_manager.h"

#define MAX_TOPIC_LENGTH        128
#define WEBHOOK_URL_MAX_LEN     256
#define WEBHOOK_SECRET_MAX_LEN  128

typedef struct {
    char device_name[64];
    char mac_address[18];
    char serial_number[32];
    char power_supply_type[32];
} device_info_config_t;

typedef struct {
    char ssid[32];
    char bssid[18];
    char password[64];
    int32_t rssi;
    uint32_t channel;
    uint32_t last_connected_time;
} network_scan_result_t;

typedef struct {
    char apn[32];
    char username[64];
    char password[64];
    char pin_code[16];
    uint8_t authentication;
    aicam_bool_t enable_roaming;
} cellular_config_persist_t;

typedef enum {
    POE_IP_MODE_DHCP = 0,
    POE_IP_MODE_STATIC,
} poe_ip_mode_t;

typedef struct {
    poe_ip_mode_t ip_mode;
    uint8_t ip_addr[4];
    uint8_t netmask[4];
    uint8_t gateway[4];
    uint8_t dns_primary[4];
    uint8_t dns_secondary[4];
    char hostname[32];
} poe_config_persist_t;

typedef struct {
    network_scan_result_t known_networks[16];
    uint32_t known_network_count;
    uint32_t preferred_comm_type;
    cellular_config_persist_t cellular;
    poe_config_persist_t poe;
    char halow_ssid[32];
    char halow_password[64];
    uint32_t halow_security;
    char halow_country_code[NETIF_HALOW_COUNTRY_CODE_LEN];
    char halow_bssid[18];
} network_service_config_t;

typedef struct {
    char hostname[128];
    uint16_t port;
    char client_id[64];
    char username[64];
    char password[128];
    char ca_cert_path[128];
    uint16_t ca_cert_len;
    char ca_cert_data[128];
} mqtt_base_config_t;

typedef struct {
    mqtt_base_config_t base_config;
    char data_report_topic[MAX_TOPIC_LENGTH];
    uint8_t data_report_qos;
} mqtt_service_config_t;

typedef enum {
    UPLOAD_PROTO_MQTT = 0,
    UPLOAD_PROTO_WEBHOOK = 1,
} upload_proto_t;

typedef struct {
    upload_proto_t upload_protocol;
} capture_upload_config_t;

typedef struct {
    aicam_bool_t enable;
    char url[WEBHOOK_URL_MAX_LEN];
    char auth_type[16];
    char secret[WEBHOOK_SECRET_MAX_LEN];
} webhook_config_t;

aicam_result_t json_config_get_device_info_config(device_info_config_t *device_info_config);
aicam_result_t json_config_set_device_info_config(device_info_config_t *device_info_config);
aicam_result_t json_config_get_network_service_config(network_service_config_t *network_service_config);
aicam_result_t json_config_set_network_service_config(network_service_config_t *network_service_config);
aicam_result_t json_config_get_poe_config(poe_config_persist_t *poe_config);
aicam_result_t json_config_set_poe_config(const poe_config_persist_t *poe_config);
aicam_result_t json_config_get_mqtt_service_config(mqtt_service_config_t *mqtt_service_config);
aicam_result_t json_config_set_mqtt_service_config(const mqtt_service_config_t *mqtt_service_config);
aicam_result_t json_config_get_webhook_config(webhook_config_t *config);
aicam_result_t json_config_set_webhook_config(const webhook_config_t *config);
aicam_result_t json_config_get_capture_upload_config(capture_upload_config_t *config);
aicam_result_t json_config_set_capture_upload_config(const capture_upload_config_t *config);
void json_config_capture_upload_defaults(capture_upload_config_t *config);

#endif
