#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "fake_backend.h"
#include "fake_internal.h"

// ==================== communication service ====================

static bool text_equal_ci(const char *a, const char *b)
{
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == *b;
}

/// @brief The alias list of the real communication_type_from_string().
static communication_type_t type_from_string(const char *str)
{
    static const struct {
        const char *name;
        communication_type_t type;
    } names[] = {
        { "wifi", COMM_TYPE_WIFI },
        { "wlan", COMM_TYPE_WIFI },
        { "halow", COMM_TYPE_HALOW },
        { "hw", COMM_TYPE_HALOW },
        { "cellular", COMM_TYPE_CELLULAR },
        { "4g", COMM_TYPE_CELLULAR },
        { "lte", COMM_TYPE_CELLULAR },
        { "poe", COMM_TYPE_POE },
        { "ethernet", COMM_TYPE_POE },
        { "eth", COMM_TYPE_POE },
    };

    if (str == NULL) {
        return COMM_TYPE_NONE;
    }
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (text_equal_ci(str, names[i].name)) {
            return names[i].type;
        }
    }
    return COMM_TYPE_NONE;
}

communication_type_t communication_get_current_type(void)
{
    return fake.current_type;
}

communication_type_t communication_get_preferred_type(void)
{
    return fake.preferred_type;
}

aicam_bool_t communication_is_type_available(communication_type_t type)
{
    // Like the real service: nothing but the networks of the unit
    if (type == COMM_TYPE_NONE || type >= COMM_TYPE_MAX) {
        return AICAM_FALSE;
    }
    return (fake.available_types & (1u << type)) ? AICAM_TRUE : AICAM_FALSE;
}

aicam_result_t communication_get_available_modules(communication_type_info_t *types, uint32_t max_count, uint32_t *actual_count)
{
    uint32_t count = 0;

    if (types == NULL || actual_count == NULL) {
        return AICAM_ERROR_INVALID_PARAM;
    }
    if (fake_failing("available_modules")) {
        return fake.fail_code;
    }
    // Like the real service: the networks of the unit, in the order of the type enum
    for (communication_type_t type = COMM_TYPE_WIFI; type < COMM_TYPE_MAX && count < max_count; type++) {
        if (fake.available_types & (1u << type)) {
            memset(&types[count], 0, sizeof(types[count]));
            types[count].type      = type;
            types[count].available = AICAM_TRUE;
            count++;
        }
    }
    *actual_count = count;
    return AICAM_OK;
}

aicam_bool_t communication_is_type_connected(communication_type_t type)
{
    return (fake.connected_types & (1u << type)) ? AICAM_TRUE : AICAM_FALSE;
}

aicam_result_t communication_switch_type(communication_type_t type, communication_switch_callback_t callback)
{
    (void)callback;
    fake_record("switch_type %u", (unsigned)type);
    fake.current_type = type;
    return AICAM_OK;
}

aicam_result_t communication_set_preferred_type(communication_type_t type)
{
    fake_record("set_preferred_type %u", (unsigned)type);
    fake.preferred_type = type;
    return AICAM_OK;
}

const char *communication_type_to_string(communication_type_t type)
{
    switch (type) {
        case COMM_TYPE_WIFI: return "wifi";
        case COMM_TYPE_HALOW: return "halow";
        case COMM_TYPE_CELLULAR: return "cellular";
        case COMM_TYPE_POE: return "poe";
        default: return "none";
    }
}

communication_type_t communication_type_from_string(const char *str)
{
    return type_from_string(str);
}

aicam_bool_t communication_is_interface_connected(const char *if_name)
{
    if (strcmp(if_name, NETIF_NAME_WIFI_AP) == 0) {
        return fake.ap_connected ? AICAM_TRUE : AICAM_FALSE;
    }
    if (strcmp(if_name, NETIF_NAME_WIFI_STA) == 0) {
        return fake.sta_connected ? AICAM_TRUE : AICAM_FALSE;
    }
    return AICAM_FALSE;
}

aicam_result_t communication_get_interface_config(const char *if_name, netif_config_t *config)
{
    memset(config, 0, sizeof(*config));
    if (strcmp(if_name, NETIF_NAME_ETH_WAN) == 0) {
        *config = fake.eth_cfg;
        return AICAM_OK;
    }
    if (strcmp(if_name, NETIF_NAME_WIFI_STA) == 0) {
        fake_copy_text(config->wireless_cfg.ssid, sizeof(config->wireless_cfg.ssid), fake.sta_ssid);
        return AICAM_OK;
    }
    if (strcmp(if_name, NETIF_NAME_WIFI_HALOW) == 0) {
        return AICAM_OK;   // HaLow keeps no settings in the netif manager: compiled-in defaults
    }
    return AICAM_ERROR_INVALID_PARAM;
}

/// @brief File the network as known; the newest entry has the highest timestamp.
static void store_known_network(const char *ssid, const char *password, const char *bssid)
{
    network_scan_result_t *slot = NULL;
    static uint32_t stamp;

    for (uint32_t i = 0; i < fake.known_network_count; i++) {
        if (strcmp(fake.known_networks[i].ssid, ssid) == 0) {
            slot = &fake.known_networks[i];
            break;
        }
    }
    if (slot == NULL && fake.known_network_count < FAKE_KNOWN_NETWORKS_MAX) {
        slot = &fake.known_networks[fake.known_network_count++];
    }
    if (slot == NULL) {
        return;
    }
    fake_copy_text(slot->ssid, sizeof(slot->ssid), ssid);
    fake_copy_text(slot->password, sizeof(slot->password), password);
    fake_copy_text(slot->bssid, sizeof(slot->bssid), (bssid != NULL) ? bssid : "00:00:00:00:00:00");
    slot->last_connected_time = ++stamp;
}

aicam_result_t communication_store_wifi_credentials(const char *ssid, const char *password, const char *bssid)
{
    // The length, not the value: the production code never logs a password either
    fake_record("store_wifi ssid=%s pw=%ubytes bssid=%s", ssid, (unsigned)strlen(password),
                (bssid != NULL) ? bssid : "-");
    if (fake_failing("store_wifi")) {
        return fake.fail_code;
    }
    store_known_network(ssid, password, bssid);
    return AICAM_OK;
}

aicam_result_t communication_apply_wifi_credentials(const char *ssid, const char *bssid)
{
    fake_record("apply_wifi ssid=%s bssid=%s", ssid, (bssid != NULL) ? bssid : "-");
    if (fake_failing("apply_wifi")) {
        return fake.fail_code;
    }
    fake_copy_text(fake.sta_ssid, sizeof(fake.sta_ssid), ssid);
    fake.sta_connected = true;
    return AICAM_OK;
}

aicam_result_t communication_start_interface(const char *if_name)
{
    fake_record("start_interface %s", if_name);
    if (strcmp(if_name, NETIF_NAME_WIFI_AP) == 0) {
        fake.ap_connected = true;
    }
    return AICAM_OK;
}

aicam_result_t communication_stop_interface(const char *if_name)
{
    fake_record("stop_interface %s", if_name);
    if (strcmp(if_name, NETIF_NAME_WIFI_AP) == 0) {
        fake.ap_connected = false;
    }
    return AICAM_OK;
}

aicam_result_t communication_start_network_scan(wireless_scan_callback_t callback)
{
    (void)callback;
    fake_record("start_network_scan");
    return fake.scan_result;
}

aicam_result_t communication_start_network_scan_deferred_sta(wireless_scan_callback_t callback,
                                                             bool *sta_paused_out)
{
    (void)callback;
    if (sta_paused_out != NULL) {
        *sta_paused_out = false;
    }
    fake_record("start_network_scan_deferred_sta");
    if (fake.scan_result != AICAM_ERROR_BUSY && fake.scan_result != AICAM_ERROR_NOT_INITIALIZED) {
        if (fake.sta_connected) {
            fake.sta_connected = false;
            if (sta_paused_out != NULL) {
                *sta_paused_out = true;
            }
        }
    }
    return fake.scan_result;
}

aicam_result_t communication_get_scan_results(network_scan_result_t *results, uint32_t max_count, uint32_t *count)
{
    uint32_t copied = (fake.scan_count < max_count) ? fake.scan_count : max_count;

    memcpy(results, fake.scan_results, copied * sizeof(*results));
    *count = copied;
    return AICAM_OK;
}

aicam_result_t communication_cellular_get_settings(cellular_connection_settings_t *settings)
{
    *settings = fake.cellular;
    return AICAM_OK;
}

aicam_result_t communication_cellular_set_settings(const cellular_connection_settings_t *settings)
{
    (void)settings;
    fake_record("apply_cellular");
    return AICAM_OK;
}

aicam_result_t communication_cellular_store_settings(const cellular_connection_settings_t *settings)
{
    fake_record("store_cellular apn=%s auth=%d roaming=%d", settings->apn, (int)settings->authentication,
                (int)settings->enable_roaming);
    if (fake_failing("store_cellular")) {
        return fake.fail_code;
    }
    fake.cellular = *settings;
    return AICAM_OK;
}

aicam_bool_t communication_cellular_is_available(void)
{
    return (fake.available_types & (1u << COMM_TYPE_CELLULAR)) ? AICAM_TRUE : AICAM_FALSE;
}

aicam_result_t communication_poe_apply_config(void)
{
    fake_record("apply_poe");
    if (fake_failing("apply_poe")) {
        return fake.fail_code;
    }
    fake.eth_cfg.ip_mode = (fake.poe.ip_mode == POE_IP_MODE_STATIC) ? NETIF_IP_MODE_STATIC : NETIF_IP_MODE_DHCP;
    if (fake.poe.ip_mode == POE_IP_MODE_STATIC) {
        memcpy(fake.eth_cfg.ip_addr, fake.poe.ip_addr, 4);
        memcpy(fake.eth_cfg.netmask, fake.poe.netmask, 4);
        memcpy(fake.eth_cfg.gw, fake.poe.gateway, 4);
    }
    return AICAM_OK;
}

// ==================== netif manager, services ====================

int nm_get_netif_cfg(const char *if_name, netif_config_t *netif_cfg)
{
    return (int)communication_get_interface_config(if_name, netif_cfg);
}

int nm_set_netif_cfg(const char *if_name, netif_config_t *netif_cfg)
{
    fake_record("set_netif_cfg %s mode=%d", if_name, (int)netif_cfg->ip_mode);
    if (strcmp(if_name, NETIF_NAME_ETH_WAN) == 0) {
        fake.eth_cfg = *netif_cfg;
    }
    return AICAM_OK;
}

int mm_halow_regdomain_is_supported(const char *country_code)
{
    return (strcmp(country_code, "CN") == 0 || strcmp(country_code, "US") == 0) ? 1 : 0;
}

aicam_result_t mqtt_service_reload_config(aicam_bool_t restart)
{
    (void)restart;
    fake_record("mqtt_reload");
    return AICAM_OK;
}

aicam_result_t upload_coordinator_reload_config(void)
{
    fake_record("upload_reload");
    return AICAM_OK;
}

// ==================== json_config ====================

aicam_result_t json_config_get_device_info_config(device_info_config_t *info)
{
    if (fake.info_read_result != AICAM_OK) {
        return fake.info_read_result;
    }
    memset(info, 0, sizeof(*info));
    fake_copy_text(info->device_name, sizeof(info->device_name), fake.device_name);
    fake_copy_text(info->mac_address, sizeof(info->mac_address), fake.mac_address);
    fake_copy_text(info->serial_number, sizeof(info->serial_number), fake.serial_number);
    fake_copy_text(info->power_supply_type, sizeof(info->power_supply_type), fake.power_supply_type);
    return AICAM_OK;
}

aicam_result_t json_config_get_network_service_config(network_service_config_t *net)
{
    cellular_config_persist_t *cellular;

    if (fake.network_read_result != AICAM_OK) {
        return fake.network_read_result;
    }
    memset(net, 0, sizeof(*net));
    memcpy(net->known_networks, fake.known_networks, sizeof(net->known_networks));
    net->known_network_count = fake.known_network_count;
    net->preferred_comm_type = (uint32_t)fake.preferred_type;
    cellular = &net->cellular;
    fake_copy_text(cellular->apn, sizeof(cellular->apn), fake.cellular.apn);
    fake_copy_text(cellular->username, sizeof(cellular->username), fake.cellular.username);
    fake_copy_text(cellular->password, sizeof(cellular->password), fake.cellular.password);
    fake_copy_text(cellular->pin_code, sizeof(cellular->pin_code), fake.cellular.pin_code);
    cellular->authentication = (uint8_t)fake.cellular.authentication;
    cellular->enable_roaming = fake.cellular.enable_roaming;
    fake_copy_text(net->halow_ssid, sizeof(net->halow_ssid), fake.halow_ssid);
    fake_copy_text(net->halow_password, sizeof(net->halow_password), fake.halow_password);
    net->halow_security = fake.halow_security;
    fake_copy_text(net->halow_country_code, sizeof(net->halow_country_code), fake.halow_country_code);
    net->poe = fake.poe;
    return AICAM_OK;
}

aicam_result_t json_config_get_poe_config(poe_config_persist_t *poe_config)
{
    if (fake.network_read_result != AICAM_OK) {
        return fake.network_read_result;
    }
    *poe_config = fake.poe;
    return AICAM_OK;
}

aicam_result_t json_config_set_poe_config(const poe_config_persist_t *poe_config)
{
    fake_record("set_poe_config");
    if (fake_failing("set_poe_config")) {
        return fake.fail_code;
    }
    fake.poe = *poe_config;
    return AICAM_OK;
}

aicam_result_t json_config_get_mqtt_service_config(mqtt_service_config_t *mqtt)
{
    *mqtt = fake.mqtt;
    return AICAM_OK;
}

aicam_result_t json_config_get_webhook_config(webhook_config_t *config)
{
    *config = fake.webhook;
    return AICAM_OK;
}

aicam_result_t json_config_get_capture_upload_config(capture_upload_config_t *config)
{
    config->upload_protocol = fake.upload_protocol;
    return AICAM_OK;
}

aicam_result_t json_config_set_device_info_config(device_info_config_t *info)
{
    fake_copy_text(fake.device_name, sizeof(fake.device_name), info->device_name);
    return AICAM_OK;
}

aicam_result_t json_config_set_network_service_config(network_service_config_t *net)
{
    fake_record("set_network_config");
    if (fake_failing("set_network_config")) {
        return fake.fail_code;
    }
    fake_copy_text(fake.halow_ssid, sizeof(fake.halow_ssid), net->halow_ssid);
    fake_copy_text(fake.halow_password, sizeof(fake.halow_password), net->halow_password);
    fake.halow_security = net->halow_security;
    fake_copy_text(fake.halow_country_code, sizeof(fake.halow_country_code), net->halow_country_code);
    return AICAM_OK;
}

aicam_result_t json_config_set_mqtt_service_config(const mqtt_service_config_t *mqtt)
{
    fake_record("set_mqtt_config");
    if (fake_failing("set_mqtt_config")) {
        return fake.fail_code;
    }
    fake.mqtt = *mqtt;
    return AICAM_OK;
}

aicam_result_t json_config_set_webhook_config(const webhook_config_t *webhook)
{
    fake_record("set_webhook_config");
    if (fake_failing("set_webhook_config")) {
        return fake.fail_code;
    }
    fake.webhook = *webhook;
    return AICAM_OK;
}

aicam_result_t json_config_set_capture_upload_config(const capture_upload_config_t *capture)
{
    fake_record("set_capture_upload");
    if (fake_failing("set_capture_upload")) {
        return fake.fail_code;
    }
    fake.upload_protocol = capture->upload_protocol;
    return AICAM_OK;
}

void json_config_capture_upload_defaults(capture_upload_config_t *config)
{
    config->upload_protocol = UPLOAD_PROTO_WEBHOOK;
}
