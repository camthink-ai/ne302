/**
 * @file board_hw.c
 * @brief NE302 board hardware description.
 *
 * Unlike NE301, the NE302 board has no hardware-revision strap pin: there is
 * no way to detect the board revision from firmware, and none is needed —
 * only one revision exists. The HaLow WAKE pin is fixed (PA13, see main.h),
 * so this file reduces to fixed accessors kept for call-site compatibility
 * with the shared NE301 code base.
 */

#include "board_hw.h"
#include "main.h"

#include <string.h>
#include "Log/debug.h"
#include "storage.h"

/* NVS key names for the factory-written hardware version. Keep in sync with
 * NVS_KEY_DEVICE_INFO_HW_VER ("dev_info_hw_ver") in json_config_internal.h
 * and NVS_KEY_HW_VERSION ("hw_version") in factory_test.c — defined locally
 * to avoid pulling Core/Services headers into the Hal layer. */
#define BOARD_USER_HW_VER_KEY      "dev_info_hw_ver"
#define BOARD_FACTORY_HW_VER_KEY   "hw_version"
#define BOARD_HW_VER_BUF_LEN       40U

#define BOARD_IR_UNCACHED          0xFFU

static uint8_t g_board_ir = BOARD_IR_UNCACHED;

/* NVS-only IR-variant detection; safe from any context that can call
 * storage_nvs_read (no osDelay / no strap sampling). */
static uint8_t board_ir_detect(void)
{
    char hw_ver[BOARD_HW_VER_BUF_LEN] = {0};
    int n = storage_nvs_read(NVS_USER, BOARD_USER_HW_VER_KEY,
                             hw_ver, sizeof(hw_ver) - 1);
    if (n <= 0 || hw_ver[0] == '\0') {
        memset(hw_ver, 0, sizeof(hw_ver));
        n = storage_nvs_read(NVS_FACTORY, BOARD_FACTORY_HW_VER_KEY,
                             hw_ver, sizeof(hw_ver) - 1);
    }
    if (n > 0 && hw_ver[0] != '\0') {
        for (const char *p = hw_ver; p[0] != '\0' && p[1] != '\0'; ++p) {
            if ((p[0] == 'i' || p[0] == 'I') &&
                (p[1] == 'r' || p[1] == 'R')) {
                LOG_DRV_INFO("Board variant: IR (hardware version \"%s\")", hw_ver);
                return 1U;
            }
        }
        LOG_DRV_INFO("Board variant: standard (hardware version \"%s\")", hw_ver);
        return 0U;
    }
    /* No factory-written hardware version: treat as standard board. */
    LOG_DRV_INFO("Board variant: standard (hardware version not set)");
    return 0U;
}

void board_hw_init(void)
{
    /* NE302 has no hardware-revision strap pin (fixed pin map); only prime
     * the NVS-based IR-variant cache here right after storage registration. */
    if (g_board_ir == BOARD_IR_UNCACHED) {
        g_board_ir = board_ir_detect();
    }
}

aicam_bool_t board_is_ir(void)
{
    if (g_board_ir == BOARD_IR_UNCACHED) {
        /* Defensive lazy fallback; board_hw_init() normally primes this
         * right after storage registration in driver_core_init(). */
        g_board_ir = board_ir_detect();
    }
    return (g_board_ir == 1U) ? AICAM_TRUE : AICAM_FALSE;
}

const char *board_hw_version_str(void)
{
    /* NE302 has no board-revision detection; report the fixed HW version.
     * Used for device_info.hardware_version in config/factory/storage. */
    return "V1.0.0";
}

GPIO_TypeDef *board_hw_halow_wake_port(void)
{
    return MM_HALOW_WAKE_GPIO_Port;
}

uint16_t board_hw_halow_wake_pin(void)
{
    return MM_HALOW_WAKE_Pin;
}
