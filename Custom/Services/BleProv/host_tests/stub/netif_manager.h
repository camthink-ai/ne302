/*
 * Host-test stand-in for Custom/Hal/Network/netif_manager/netif_manager.h:
 * the interface names, buffer sizes and types ble_prov_config.c uses. Values
 * are copied from the real header; keep them in step.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_NETIF_MANAGER_H
#define BLE_PROV_HOST_TESTS_STUB_NETIF_MANAGER_H

#include <stdint.h>

#include "aicam_types.h"

#define NETIF_NAME_WIFI_STA                 "wl"
#define NETIF_NAME_WIFI_AP                  "ap"
#define NETIF_NAME_WIFI_HALOW               "hw"
#define NETIF_NAME_ETH_WAN                  "wn"

#define NETIF_SSID_VALUE_SIZE               (33)
#define NETIF_PW_VALUE_SIZE                 (65)
#define NETIF_HALOW_COUNTRY_CODE_LEN        (16U)

// Interface switches of the build. Only the HaLow one can be overridden on a
// real compiler command line (the real header guards it with #ifndef too).
// The other two are plain defines there: run.sh overrides them to test a
// Wi-Fi-only build, which the firmware itself gets by editing the header.
#ifndef NETIF_ETH_WAN_IS_ENABLE
#define NETIF_ETH_WAN_IS_ENABLE             (1)
#endif
#ifndef NETIF_4G_CAT1_IS_ENABLE
#define NETIF_4G_CAT1_IS_ENABLE             (1)
#endif
#ifndef NETIF_WIFI_HALOW_IS_ENABLE
#define NETIF_WIFI_HALOW_IS_ENABLE          (1)
#endif

typedef enum {
    NETIF_IP_MODE_STATIC = 0,
    NETIF_IP_MODE_DHCP,
    NETIF_IP_MODE_DHCPS,
    NETIF_IP_MODE_MAX,
} netif_ip_mode_t;

typedef enum {
    WIRELESS_OPEN = 0,
    WIRELESS_SAE = 12,
} wireless_security_t;

typedef struct {
    char ssid[NETIF_SSID_VALUE_SIZE];
    char pw[NETIF_PW_VALUE_SIZE];
    wireless_security_t security;
} wireless_config_t;

#if NETIF_WIFI_HALOW_IS_ENABLE
typedef struct {
    char country_code[NETIF_HALOW_COUNTRY_CODE_LEN];
} halow_wireless_config_t;
#endif

typedef struct {
    wireless_config_t wireless_cfg;
#if NETIF_WIFI_HALOW_IS_ENABLE
    halow_wireless_config_t halow_cfg;
#endif
    netif_ip_mode_t ip_mode;
    uint8_t ip_addr[4];
    uint8_t netmask[4];
    uint8_t gw[4];
} netif_config_t;

int nm_get_netif_cfg(const char *if_name, netif_config_t *netif_cfg);
int nm_set_netif_cfg(const char *if_name, netif_config_t *netif_cfg);

#endif
