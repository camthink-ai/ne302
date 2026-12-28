/*
 * In-memory stand-ins for the device services behind ble_prov_config.c: what
 * the services would hold, what they are asked to do, and where they fail.
 * fake_backend.c keeps the state, memory and NVS; fake_services.c answers the
 * service calls.
 */
#ifndef BLE_PROV_HOST_TESTS_FAKE_BACKEND_H
#define BLE_PROV_HOST_TESTS_FAKE_BACKEND_H

#include <stdbool.h>
#include <stdint.h>

#include "aicam_types.h"
#include "communication_service.h"
#include "json_config_mgr.h"
#include "netif_manager.h"
#include "storage.h"

#define FAKE_KNOWN_NETWORKS_MAX 16

/// @brief State of the fake device services. fake_reset() restores the defaults.
typedef struct {
    // json_config: device info
    char device_name[64];
    char mac_address[18];
    char serial_number[32];
    char power_supply_type[32];

    // communication service
    communication_type_t current_type;
    communication_type_t preferred_type;
    uint32_t connected_types;                       ///< bit (1 << communication_type_t) per connected type
    bool ap_connected;
    bool sta_connected;
    char sta_ssid[NETIF_SSID_VALUE_SIZE];
    uint32_t available_types;                       ///< bit (1 << communication_type_t) per network the unit has
    cellular_connection_settings_t cellular;
    network_scan_result_t known_networks[FAKE_KNOWN_NETWORKS_MAX];
    uint32_t known_network_count;

    // json_config: network service (HaLow & PoE parts) and the netif manager
    char halow_ssid[32];
    char halow_password[64];
    uint32_t halow_security;
    char halow_country_code[NETIF_HALOW_COUNTRY_CODE_LEN];
    poe_config_persist_t poe;
    netif_config_t eth_cfg;

    // json_config: services
    mqtt_service_config_t mqtt;
    upload_proto_t upload_protocol;
    webhook_config_t webhook;

    // communication.scan
    aicam_result_t scan_result;                     ///< what the next scan request returns
    network_scan_result_t scan_results[MAX_SCAN_RESULTS];
    uint32_t scan_count;

    // json_config read-back failures
    aicam_result_t info_read_result;
    aicam_result_t network_read_result;

    // fault injection
    char fail_token[40];                            ///< the next call recorded under this token returns fail_code
    aicam_result_t fail_code;
    uint32_t alloc_fail_at;                         ///< this buffer_calloc() call after the reset fails (0: none)
} fake_device_t;

extern fake_device_t fake;

/// @brief Restore the defaults: an unconfigured device with no recorded calls.
void fake_reset(void);

/// @brief Number of calls recorded since the reset whose text starts with token.
uint32_t fake_call_count(const char *token);

/// @brief Text of the n-th call recorded since the reset ("" when there is none).
const char *fake_call(uint32_t index);

/// @brief Number of buffer_calloc() blocks not returned yet.
uint32_t fake_allocs_live(void);

#endif
