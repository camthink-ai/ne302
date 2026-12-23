/*
 * Host-test stand-in for Custom/Core/Data/buffer_mgr.h.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_BUFFER_MGR_H
#define BLE_PROV_HOST_TESTS_STUB_BUFFER_MGR_H

#include <stddef.h>

void *buffer_calloc(size_t count, size_t size);
void buffer_free(void *ptr);

#endif
