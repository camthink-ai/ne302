/*
 * Host-test stand-in for Custom/Services/MQTT/mqtt_service.h.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_MQTT_SERVICE_H
#define BLE_PROV_HOST_TESTS_STUB_MQTT_SERVICE_H

#include "aicam_types.h"
#include "json_config_mgr.h"

aicam_result_t mqtt_service_reload_config(aicam_bool_t restart);

#endif
