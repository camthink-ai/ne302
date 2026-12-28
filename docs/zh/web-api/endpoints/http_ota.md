---
title: HTTP 定时版本同步 端点参考
---

<!-- GENERATED FILE - 由 Script/gen_web_api_docs.py 自动生成，请勿手工编辑 -->

# HTTP 定时版本同步 端点参考

HTTP/HTTPS 定时固件版本检查与自动升级

源文件: [`Custom/Services/Web/api/api_http_ota_module.c`](https://github.com/camthink-ai/ne302/blob/main/Custom/Services/Web/api/api_http_ota_module.c)

共 **9** 个端点。鉴权列 ✅ 表示需要携带[认证凭据](../authentication.md)。

| 方法 | 路径 | 鉴权 | 处理函数 |
|------|------|:----:|----------|
| `GET` | `/api/v1/system/http-ota/config` | ✅ | `http_ota_config_get_handler` |
| `POST` | `/api/v1/system/http-ota/config` | ✅ | `http_ota_config_set_handler` |
| `PUT` | `/api/v1/system/http-ota/config` | ✅ | `http_ota_config_set_handler` |
| `GET` | `/api/v1/system/http-ota/status` | ✅ | `http_ota_status_get_handler` |
| `POST` | `/api/v1/system/http-ota/check` | ✅ | `http_ota_check_handler` |
| `GET` | `/api/v1/system/http-ota/ca-cert` | ✅ | `http_ota_ca_cert_get_handler` |
| `POST` | `/api/v1/system/http-ota/ca-cert` | ✅ | `http_ota_ca_cert_set_handler` |
| `DELETE` | `/api/v1/system/http-ota/ca-cert` | ✅ | `http_ota_ca_cert_delete_handler` |
| `POST` | `/api/v1/system/http-ota/clear-blacklist` | ✅ | `http_ota_clear_bl_handler` |
