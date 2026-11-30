#ifndef STUB_DEV_H
#define STUB_DEV_H
#include "aicam_types.h"
#include "json_config_mgr.h"
aicam_result_t device_service_get_cached_info(device_info_config_t *info);
aicam_bool_t device_service_storage_is_sd_connected(void);
#endif
