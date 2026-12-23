/**
 * @file factory_test.h
 * @brief NE302 Factory Test Module
 * @details Hardware self-test and factory configuration interface
 */

#ifndef _FACTORY_TEST_H_
#define _FACTORY_TEST_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== Definitions ==================== */

#define FACTORY_TEST_VERSION    "1.0.0"

/* Factory configuration structure */
typedef struct {
    char serial_number[32];     // Device serial number
    char hw_version[16];        // Hardware version
    char mfg_date[16];          // Manufacturing date YYYY-MM-DD
    char factory_fw_ver[32];    // Factory firmware version
    uint8_t mac_address[6];     // MAC address
    uint32_t mfg_timestamp;     // Manufacturing timestamp
    uint8_t test_passed;        // Factory test passed flag
    uint8_t reserved[3];
} factory_config_t;

/* ==================== Factory Test API ==================== */

/**
 * @brief Initialize factory test module
 * @return 0 on success, negative on error
 */
int factory_test_init(void);

/* ==================== Factory Configuration API ==================== */

/**
 * @brief Read factory configuration from NVS
 * @param config Pointer to store configuration
 * @return 0 on success, negative on error
 */
int factory_config_read(factory_config_t *config);

/**
 * @brief Write factory configuration to NVS
 * @param config Pointer to configuration
 * @return 0 on success, negative on error
 */
int factory_config_write(const factory_config_t *config);

/**
 * @brief Check if device has valid factory configuration
 * @return true if valid, false otherwise
 */
bool factory_config_is_valid(void);

/**
 * @brief Generate serial number from MCU UID
 * @param buffer Output buffer
 * @param size Buffer size
 * @return 0 on success, negative on error
 */
int factory_generate_serial_number(char *buffer, size_t size);

/**
 * @brief Generate MAC address from MCU UID
 * @param mac Output MAC address (6 bytes)
 * @return 0 on success, negative on error
 */
int factory_generate_mac_address(uint8_t *mac);

/**
 * @brief Get the factory-burned WiFi MAC address
 * @param mac Output buffer (6 bytes)
 * @return 0 if a valid unicast MAC is burned in the FACTORY partition,
 *         -1 if not burned (system falls back to the chip-reported MAC)
 */
int factory_mac_get_burned(uint8_t *mac);

/**
 * @brief Mark factory test as passed
 * @return 0 on success, negative on error
 */
int factory_test_mark_passed(void);

/**
 * @brief Check if factory test has passed
 * @return true if passed, false otherwise
 */
bool factory_test_has_passed(void);

/* ==================== CLI Command Registration ==================== */

/**
 * @brief Register factory test CLI commands
 */
void factory_test_register_commands(void);

#ifdef __cplusplus
}
#endif

#endif /* _FACTORY_TEST_H_ */

