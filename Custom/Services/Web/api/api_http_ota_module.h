/**
 * @file api_http_ota_module.h
 * @brief HTTP/HTTPS OTA (CT-OTA/1) Web API Module Header
 */

#ifndef API_HTTP_OTA_MODULE_H
#define API_HTTP_OTA_MODULE_H

#include "aicam_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register HTTP/HTTPS OTA REST API endpoints under /api/v1/system/http-ota/
 */
aicam_result_t web_api_register_http_ota_module(void);

#ifdef __cplusplus
}
#endif

#endif /* API_HTTP_OTA_MODULE_H */
