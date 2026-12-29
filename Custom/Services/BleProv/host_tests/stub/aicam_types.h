/*
 * Host-test stand-in for Custom/Common/Inc/aicam_types.h: the result and
 * boolean types ble_prov_config.c compares against.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_AICAM_TYPES_H
#define BLE_PROV_HOST_TESTS_STUB_AICAM_TYPES_H

typedef enum {
    AICAM_OK = 0,
    AICAM_ERROR = -1,
    AICAM_ERROR_INVALID_PARAM = -2,
    AICAM_ERROR_NO_MEMORY = -4,
    AICAM_ERROR_TIMEOUT = -5,
    AICAM_ERROR_BUSY = -6,
    AICAM_ERROR_NOT_INITIALIZED = -36,
} aicam_result_t;

typedef enum {
    AICAM_FALSE = 0,
    AICAM_TRUE = 1,
} aicam_bool_t;

#endif
