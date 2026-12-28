---
title: HTTP OTA Sync Endpoints
---

<!-- GENERATED FILE - do not edit manually. Regenerate with Script/gen_web_api_docs.py -->

# HTTP OTA Sync Endpoints

Scheduled HTTP/HTTPS firmware version check and OTA upgrade

Source: [`Custom/Services/Web/api/api_http_ota_module.c`](https://github.com/camthink-ai/ne302/blob/main/Custom/Services/Web/api/api_http_ota_module.c)

**9** endpoints. The ✅ marker in the Auth column means the request must carry [credentials](../authentication.md).

| Method | Path | Auth | Handler |
|--------|------|:----:|---------|
| `GET` | `/api/v1/system/http-ota/config` | ✅ | `http_ota_config_get_handler` |
| `POST` | `/api/v1/system/http-ota/config` | ✅ | `http_ota_config_set_handler` |
| `PUT` | `/api/v1/system/http-ota/config` | ✅ | `http_ota_config_set_handler` |
| `GET` | `/api/v1/system/http-ota/status` | ✅ | `http_ota_status_get_handler` |
| `POST` | `/api/v1/system/http-ota/check` | ✅ | `http_ota_check_handler` |
| `GET` | `/api/v1/system/http-ota/ca-cert` | ✅ | `http_ota_ca_cert_get_handler` |
| `POST` | `/api/v1/system/http-ota/ca-cert` | ✅ | `http_ota_ca_cert_set_handler` |
| `DELETE` | `/api/v1/system/http-ota/ca-cert` | ✅ | `http_ota_ca_cert_delete_handler` |
| `POST` | `/api/v1/system/http-ota/clear-blacklist` | ✅ | `http_ota_clear_bl_handler` |
