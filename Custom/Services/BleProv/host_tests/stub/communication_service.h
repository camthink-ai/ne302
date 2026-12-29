/*
 * Host-test stand-in for Custom/Services/Communication/communication_service.h:
 * the network type enum, the cellular settings and the calls the config layer
 * makes on the communication service. Enum values follow the real header.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_COMMUNICATION_SERVICE_H
#define BLE_PROV_HOST_TESTS_STUB_COMMUNICATION_SERVICE_H

#include <stdbool.h>
#include "aicam_types.h"
// The real header reaches storage.h through service_interfaces.h
#include "storage.h"
#include "json_config_mgr.h"
#include "netif_manager.h"

#define MAX_SCAN_RESULTS 64

typedef enum {
    COMM_TYPE_NONE = 0,
    COMM_TYPE_WIFI,
    COMM_TYPE_HALOW,
    COMM_TYPE_CELLULAR,
    COMM_TYPE_POE,
    COMM_TYPE_MAX
} communication_type_t;

typedef enum {
    CELLULAR_AUTH_NONE = 0,
    CELLULAR_AUTH_PAP,
    CELLULAR_AUTH_CHAP,
    CELLULAR_AUTH_PAP_CHAP,
    CELLULAR_AUTH_MAX
} cellular_auth_type_t;

typedef struct {
    char apn[32];
    char username[64];
    char password[64];
    char pin_code[16];
    cellular_auth_type_t authentication;
    aicam_bool_t enable_roaming;
    uint8_t operator;
    char plmn[8];
} cellular_connection_settings_t;

// Communication status of one network type
typedef enum {
    COMM_STATUS_UNAVAILABLE = 0,
    COMM_STATUS_DISCONNECTED,
    COMM_STATUS_CONNECTING,
    COMM_STATUS_CONNECTED,
    COMM_STATUS_ERROR,
    COMM_STATUS_MAX
} communication_status_t;

/// @brief Communication type information structure
typedef struct {
    communication_type_t type;
    communication_status_t status;
    aicam_bool_t available;
    aicam_bool_t is_default;
    int32_t priority;
    int32_t signal_strength;
    char ip_addr[16];
    char mac_addr[18];
    char interface_name[16];
} communication_type_info_t;

typedef void (*wireless_scan_callback_t)(int recode, network_scan_result_t *scan_result);
typedef void (*communication_switch_callback_t)(communication_type_t type, aicam_result_t result);

communication_type_t communication_get_current_type(void);
communication_type_t communication_get_preferred_type(void);
aicam_bool_t communication_is_type_available(communication_type_t type);
aicam_result_t communication_get_available_modules(communication_type_info_t *types, uint32_t max_count,
                                                   uint32_t *actual_count);
aicam_bool_t communication_is_type_connected(communication_type_t type);
aicam_result_t communication_switch_type(communication_type_t type, communication_switch_callback_t callback);
aicam_result_t communication_set_preferred_type(communication_type_t type);
const char *communication_type_to_string(communication_type_t type);
communication_type_t communication_type_from_string(const char *str);

aicam_bool_t communication_is_interface_connected(const char *if_name);
aicam_result_t communication_get_interface_config(const char *if_name, netif_config_t *config);
aicam_result_t communication_store_wifi_credentials(const char *ssid, const char *password, const char *bssid);
aicam_result_t communication_apply_wifi_credentials(const char *ssid, const char *bssid);
aicam_result_t communication_start_interface(const char *if_name);
aicam_result_t communication_stop_interface(const char *if_name);
aicam_result_t communication_start_network_scan(wireless_scan_callback_t callback);
aicam_result_t communication_start_network_scan_deferred_sta(wireless_scan_callback_t callback,
                                                             bool *sta_paused_out);
aicam_result_t communication_get_scan_results(network_scan_result_t *results, uint32_t max_count, uint32_t *count);

aicam_result_t communication_cellular_get_settings(cellular_connection_settings_t *settings);
aicam_result_t communication_cellular_set_settings(const cellular_connection_settings_t *settings);
aicam_result_t communication_cellular_store_settings(const cellular_connection_settings_t *settings);
aicam_bool_t communication_cellular_is_available(void);
aicam_result_t communication_poe_apply_config(void);

#endif
