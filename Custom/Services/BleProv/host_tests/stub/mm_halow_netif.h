/*
 * Host-test stand-in for Custom/Hal/Network/netif_manager/mm_halow_netif.h:
 * only the regdomain query the HaLow validator calls.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_MM_HALOW_NETIF_H
#define BLE_PROV_HOST_TESTS_STUB_MM_HALOW_NETIF_H

int mm_halow_regdomain_is_supported(const char *country_code);

#endif
