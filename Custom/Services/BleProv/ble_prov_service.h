/**
 * @file ble_prov_service.h
 * @brief BLE provisioning service — CT-Prov/1 GATT server for the
 *        communication configuration (Wi-Fi / cellular / HaLow / MQTT /
 *        webhook). Its open/close lifecycle is synced with the Wi-Fi AP:
 *        enabled at boot / 2 s long press alongside AP, and closed together
 *        with AP when ap_sleep_time expires (or kept open when set to 0).
 */
#ifndef BLE_PROV_SERVICE_H
#define BLE_PROV_SERVICE_H
#include "aicam_types.h"
#include "service_interfaces.h"
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* ==================== Service Lifecycle ==================== */
aicam_result_t ble_prov_service_init(void *config);
aicam_result_t ble_prov_service_start(void);
aicam_result_t ble_prov_service_stop(void);
aicam_result_t ble_prov_service_deinit(void);
service_state_t ble_prov_service_get_state(void);

/**
 * @brief Open the BLE provisioning window (synced with AP start / long-press wake).
 *        Safe from any thread and before ble_prov_service_start(): if called
 *        before the service starts, the open request is applied on start.
 */
void ble_prov_service_open(void);

/**
 * @brief Close the BLE provisioning window (synced with AP sleep / shutdown).
 *        Safe from any thread: idempotent when already closed.
 */
void ble_prov_service_close(void);

/**
 * @brief Whether the window is open (advertising, or in a session)
 */
aicam_bool_t ble_prov_service_is_active(void);

/**
 * @brief Drop what the service stored outside the JSON configuration (the
 *        Ethernet/PoE IP settings written over CT-Prov): part of a factory
 *        reset. Stops the service first and waits up to a second for its
 *        worker to leave, so no session is left to store them again. The BLE
 *        pairing keys are kept, so a host that still holds its bond
 *        reconnects without pairing again.
 */
void ble_prov_service_factory_reset(void);

#ifdef __cplusplus
}
#endif
#endif /* BLE_PROV_SERVICE_H */
