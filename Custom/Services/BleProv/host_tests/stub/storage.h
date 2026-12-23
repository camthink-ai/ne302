/*
 * Host-test stand-in for Custom/Hal/storage.h: the raw NVS key/value access
 * the config layer uses for the Ethernet settings. fake_backend.c keeps the
 * pairs in memory.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_STORAGE_H
#define BLE_PROV_HOST_TESTS_STUB_STORAGE_H

#include <stddef.h>

typedef enum {
    NVS_FACTORY = 0,
    NVS_USER,
} NVS_Type_t;

/// @return bytes written, or a negative errno
int storage_nvs_write(NVS_Type_t type, const char *key, const void *data, size_t len);
/// @return bytes read, or a negative errno
int storage_nvs_read(NVS_Type_t type, const char *key, void *data, size_t len);
int storage_nvs_delete(NVS_Type_t type, const char *key);

#endif
