# CamThink 通用 HTTP/HTTPS OTA 版本管理协议规范（CT-OTA/1）

> **中文** | **English**: [CT_OTA_PROTOCOL.md](./CT_OTA_PROTOCOL.md)

| 项目 | 说明 |
|---|---|
| **协议标识** | `CT-OTA/1` |
| **文档版本** | `v1.0` |
| **状态** | 发布 |
| **发布日期** | 2026-12-24 |
| **传输层** | HTTP/1.1 或 HTTPS（TLS 1.2+），载荷统一为 UTF-8 JSON；**不依赖 MQTT 或任何长连接通道** |
| **职责边界** | 专注于固件版本检查、升级/回退决策、固件流式拉取升级与全过程状态/进度闭环 |
| **适用终端** | 各类常在线终端（Linux / SoC / 有线 / Wi-Fi / 4G）及低功耗定时唤醒终端（电池供电 MCU / 传感 / 视觉设备） |
| **阅读对象** | 嵌入式固件研发、云端版本管理平台研发、第三方系统集成商 |

> **规范约定**：本文档中的 **必须（MUST）**、**禁止（MUST NOT）**、**建议（SHOULD）**、**可选（MAY）** 遵循 RFC 2119 语义。  
> **向前兼容原则**：设备端与服务端在解析 JSON 时，**必须忽略不认识的扩展字段**，以便协议在 `ct-ota/1` 大版本内平滑扩展。

---

## 1. 协议架构与核心特性

1. **统一 JSON 契约**：版本检查（Check-In）与状态/进度上报（Report）统一采用 `POST` + `application/json`，请求与响应结构清晰，跨平台、跨语言零歧义。
2. **控制面与数据面解耦**：版本检查接口仅交换轻量 JSON（≤ 16 KB）；固件二进制通过 `GET` 流式拉取，可直接托管于独立 CDN / 对象存储（OSS / S3 / MinIO）或同源静态文件服务，降低业务服务器带宽压力。
3. **跨设备通用抽象**：不绑定特定芯片、分区表或操作系统；设备通过 `device`、`components`、`capabilities` 自声明身份、全组件版本、包格式、进度上报能力及是否具备硬件回滚能力。
4. **分层进度与闭环上报**：支持实时百分比进度（多连接设备）与阶段里程碑上报（单 TLS 连接受限 MCU）两种模式，并在下次检查通过 `last_ota` 兜底同步，兼顾低功耗与可观测性。
5. **面向大规模管控设计**：原生支持分渠道、分硬件变体、灰度放量、一键暂停/熔断、受控回退、网络/电量门控、服务端动态限流与客户端防雪崩抖动。

### 完整交互时序

```mermaid
sequenceDiagram
    participant Dev as "终端设备"
    participant Srv as "版本管理服务器"
    participant CDN as "固件文件存储 (同源或独立CDN)"

    Note over Dev: 到达定点检查时间 (+ 随机抖动) / 业务联网顺带检查 / 手动触发
    Dev->>Dev: 电量门控 & 本地升级互斥检查
    Dev->>Srv: POST <check_url> (application/json)<br/>[认证头 / 设备身份 / 全组件版本 / 能力声明 / 上次OTA结果]
    alt 无更新 (204 或 200 action="none")
        Srv-->>Dev: 204 No Content 或 action="none"
        Dev->>Dev: 标记本次检查节点已处理，低功耗设备立即回休眠
    else 服务端限流/暂缓 (429 或 action="defer")
        Srv-->>Dev: action="defer", policy.next_check_sec=3600
        Dev->>Dev: 持久化一次性延后截止时间，回休眠
    else 命中升级 (200 OK, action="upgrade")
        Srv-->>Dev: JSON 升级清单 (constraints / policy / packages[])
        Dev->>Dev: 校验 proto/机型/门控/版本规则/失败黑名单
        opt policy.report_url 已配置
            Dev->>Srv: POST <report_url> (phase="accepted")
        end
        loop 按安全顺序逐包处理 packages[]
            Dev->>CDN: GET <package.url> (支持<=5次3xx跳转，禁止HTTPS降级)
            CDN-->>Dev: 流式固件二进制
            opt policy.report_progress=true 且设备支持百分比上报
                Dev->>Srv: POST <report_url> (phase="downloading", percent=20/40/60/80)
            end
            Dev->>Dev: 写入存储 + 校验 SHA-256 / 签名
            opt policy.report_url 已配置
                Dev->>Srv: POST <report_url> (phase="verifying" / "done" / "rebooting")
            end
        end
        Dev->>Dev: 持久化待确认状态 -> 需重启组件统一重启 1 次
        Note over Dev: 新固件启动自检 (具备双槽回滚能力者失败自动回退)
        opt policy.report_url 已配置
            Dev->>Srv: POST <report_url> (phase="boot_confirmed" / "rolled_back")
        end
        Note over Dev: 若开机回调失败，下次 Check-In 经 last_ota 兜底同步
    end
```

---

## 2. 认证与传输安全

### 2.1 HTTP 认证模式（可选密钥）

设备端提供统一认证配置项：`auth_type` + `secret`（选填）。所有发往版本管理服务器的 `POST` 请求（检查接口与状态上报接口）按以下规则附加请求头：

| `auth_type` | 发送的 HTTP 请求头 | 说明与典型场景 |
|---|---|---|
| `"none"`（默认） | 无认证头 | 公开镜像或隔离内网环境 |
| `"bearer"` | `Authorization: Bearer <secret>` | 标准 Token / API Key / 网关鉴权（**推荐**） |
| `"basic"` | `Authorization: Basic <secret>` | HTTP Basic 认证（`secret` 为 Base64 编码的 `user:pass`） |
| `"custom"` | `Authorization: <secret>` | 原样发送自定义认证值（如 `ApiKey xxx`、`Token xxx`） |

> **下载链接鉴权隔离原则**：固件文件常托管于第三方对象存储（如 S3 / OSS 预签名链接）或公网 CDN，携带额外的 `Authorization` 头会导致对象存储返回 `400/403`。因此清单中每包通过 `auth_inherit`（默认 `false`）显式控制是否在下载 `packages[].url` 时透传上述 `Authorization` 头。

### 2.2 传输安全与包校验要求

1. **TLS 证书校验**：使用 `https://` 时，设备**建议**默认基于内置根证书库校验服务端证书；同时**建议**支持用户导入自定义 PEM 根证书（如 ≤ 8 KB）以适配企业私有 CA。
2. **重定向安全**：设备**必须**支持跟随 `301 / 302 / 303 / 307 / 308` 跳转（最多 **5 跳**），且**禁止**从 `https://` 降级跳转到 `http://`。
3. **固件完整性与真实性**：
   - 下载完成后**必须**校验清单中的 `sha256`（若提供）；
   - 若设备固件自带签名包头或支持分离签名（`signature` + `sig_alg`），**必须**在切换启动槽位或覆盖生效前完成验签。

---

## 3. 版本检查接口（Check-In）

- **请求方法**：`POST <check_url>`
- **请求头**：
  - `Content-Type: application/json`
  - `User-Agent: CT-OTA/1.0 (<model>; <primary_ver>)`
  - `Authorization: ...`（当 `auth_type != "none"` 且 `secret` 非空时）

### 3.1 请求体 JSON（Device → Server）

```json
{
  "proto": "ct-ota/1",
  "req_id": "chk-1798104000-a3f1",
  "trigger": "scheduled",
  "device": {
    "device_id": "SN2026120001",
    "model": "CAM-X1",
    "hw_rev": "1.0",
    "variant": "64mb-std",
    "sn": "SN2026120001",
    "mac": "AA:BB:CC:27:8C:51",
    "channel": "stable",
    "group": "site-east-01",
    "connectivity": "sleep_wakeup",
    "power": "battery",
    "battery_pct": 82,
    "net_type": "wifi",
    "uptime_s": 18,
    "time_synced": true
  },
  "components": {
    "app":        { "version": "4.3.3.5", "slot": "A" },
    "web":        { "version": "1.5.1.1" },
    "bootloader": { "version": "1.0.3.2" },
    "wifi":       { "version": "2.17.6.83" },
    "ai":         { "version": "1.0.0", "sha256": "9f86d081884c..." }
  },
  "capabilities": {
    "types": ["app", "web", "bootloader", "wifi", "ai"],
    "formats": ["pkg-v1"],
    "version_schemes": ["numeric", "hash"],
    "sig_algs": ["embedded"],
    "max_pkg_bytes": 16777216,
    "rollback_capable": true,
    "resume_supported": false,
    "progress_report": "milestones"
  },
  "last_ota": {
    "release_id": "rel-20261220-01",
    "type": "app",
    "from_version": "4.3.2.68",
    "to_version": "4.3.3.5",
    "phase": "boot_confirmed",
    "code": 200,
    "ts": 1798001200
  }
}
```

#### 请求字段详细说明

**顶层字段**：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `proto` | string | **是** | 固定 `"ct-ota/1"` |
| `req_id` | string | 建议 | 本次检查唯一 ID（≤ 64 字节），用于串联服务端日志与后续进度/结果回调 |
| `trigger` | string | 建议 | 触发原因：`"scheduled"`（定点检查）/ `"piggyback"`（业务联网顺带）/ `"manual"`（手动触发） |
| `device` | object | **是** | 设备身份与运行上下文 |
| `components` | object | **是** | 当前已安装各组件的版本台账（键值对，`key` 为组件类型名） |
| `capabilities` | object | 建议 | 设备升级能力声明（服务端据此决定包格式、大小、是否要求百分比进度等） |
| `last_ota` | object | 可选 | 上一次 OTA 终态结果（用于无 `report_url` 或开机回调断网失败时的兜底同步） |

**`device` 对象字段**：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `device_id` | string | **是** | 设备全局唯一标识（≤ 64 字节，优先 SN / UUID / EUI，无则回退 MAC），作为服务端设备台账与灰度主键 |
| `model` | string | **是** | 产品型号标识（≤ 32 字节），服务端版本树路由主维度 |
| `hw_rev` | string | 建议 | 硬件版本号（≤ 32 字节），用于区分不兼容硬件批次 |
| `variant` | string | 可选 | 硬件/SKU 变体标识（≤ 32 字节，如内存容量、传感器/频段版本），避免跨 SKU 误刷 |
| `sn` / `mac` | string | 可选 | 设备序列号与主网卡 MAC（无对应属性的设备可省略） |
| `channel` | string | 可选 | 版本订阅渠道（默认 `"stable"`，常见 `"stable"` / `"beta"` / `"canary"`） |
| `group` | string | 可选 | 设备分组/站点/租户标签（≤ 32 字节），辅助服务端按分组放量 |
| `connectivity` | string | 可选 | 连接模型：`"always_online"`（常在线）或 `"sleep_wakeup"`（休眠唤醒） |
| `power` | string | 可选 | 供电状态：`"external"`（外接供电/PoE）/ `"battery"`（电池）/ `"unknown"` |
| `battery_pct` | int | 可选 | 电量百分比 `0..100`；外接供电或无电量计时省略或传 `-1` |
| `net_type` | string | 可选 | 当前联网介质：`"ethernet"` / `"wifi"` / `"cellular"` / `"subghz"` / `"other"` |
| `uptime_s` | uint64 | 可选 | 开机运行时长（秒） |
| `time_synced` | bool | 可选 | 本地时钟是否已有效同步（为 `false` 时，设备依赖响应中的 `server_time` 判定时间窗） |

**`components.<type>` 对象字段**：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `version` | string | **是** | 当前版本号（≤ 32 字节） |
| `sha256` | string | 可选 | 当前已安装内容的 64 位小写 SHA-256（适合模型/资源等按内容摘要判重的组件） |
| `slot` | string | 可选 | 当前运行槽位标识（如 `"A"` / `"B"`），用于双槽诊断 |

> **通用组件命名建议（非穷举，设备按自身硬件自由声明）**：  
> `app`（主应用）、`bootloader` / `fsbl`（引导程序）、`os`（系统/根文件系统镜像）、`web`（前端资源）、`wifi` / `ble` / `modem` / `radio`（通信模组固件）、`ai`（AI 模型/权重）、`mcu`（协处理器固件）、`bundle`（整机复合包）。

**`capabilities` 对象字段**：

| 字段 | 类型 | 说明 |
|---|---|---|
| `types` | string[] | 设备支持的升级组件类型白名单；服务端下发此集合之外的 `type` 将被设备跳过并返回 `501` |
| `formats` | string[] | 设备支持的固件容器格式列表（如 `["raw"]`、`["otau"]`、`["swu"]`、`["tar.gz"]`） |
| `version_schemes` | string[] | 支持的版本比对算法：`numeric` / `semver` / `hash` |
| `sig_algs` | string[] | 支持的固件验签算法（如 `["embedded"]`、`["ed25519"]`、`["ecdsa-p256"]`，空数组表示仅校验 `sha256`） |
| `max_pkg_bytes` | uint64 | 允许下载/烧录的单包最大字节数 |
| `rollback_capable` | bool | 是否具备启动失败自动回滚能力（服务端可对 `false` 的设备提高灰度审核门槛） |
| `resume_supported` | bool | 是否支持 HTTP `Range` 断点续传 |
| `progress_report` | string | 进度上报能力声明：<br>• `"none"`：不支持回调上报（仅依赖下次 Check-In 的 `last_ota`）<br>• `"milestones"`：仅支持关键阶段上报（适合单 TLS 通道受限 MCU，避免下载时并发第二条 TLS 连接）<br>• `"percent"`：支持下载/写入过程中的实时百分比进度上报 |

---

### 3.2 响应状态码与响应体 JSON（Server → Device）

#### HTTP 状态码语义

| 状态码 | 含义 | 设备端处理 |
|---|---|---|
| `200 OK` | 返回标准 JSON 决策响应（建议上限 **16 KB**） | 按 `action` 字段执行 |
| `204 No Content` | 无更新（最轻量空响应） | 标记检查完成，低功耗立即休眠 |
| `401 / 403` | 认证失败或设备被禁止访问 | 记录鉴权失败，等待下个周期（**禁止**短时密集重试） |
| `429 Too Many Requests` | 服务端过载限流 | 按 `Retry-After` 头（若无则默认顺延 30 分钟）推迟检查 |
| `5xx` / 网络超时 | 服务端或链路临时故障 | 记录失败并按正常周期等待（**禁止**阻塞正常休眠） |

#### 响应示例 A：无更新 / 紧急暂停

```json
{
  "proto": "ct-ota/1",
  "req_id": "chk-1798104000-a3f1",
  "action": "none",
  "server_time": 1798104001,
  "policy": {
    "next_check_sec": 0
  }
}
```

#### 响应示例 B：限流顺延（维护窗 / 削峰）

```json
{
  "proto": "ct-ota/1",
  "req_id": "chk-1798104000-a3f1",
  "action": "defer",
  "server_time": 1798104001,
  "policy": {
    "next_check_sec": 3600,
    "jitter_sec": 600
  }
}
```

#### 响应示例 C：下发单包或多包升级计划

```json
{
  "proto": "ct-ota/1",
  "req_id": "chk-1798104000-a3f1",
  "model": "CAM-X1",
  "hw_rev": ["1.0", "1.1"],
  "variant": ["64mb-std"],
  "release_id": "rel-20261224-v4.3.3",
  "action": "upgrade",
  "server_time": 1798104001,
  "constraints": {
    "min_battery_pct": 50,
    "power_only": false,
    "not_before": 1798100400,
    "expires_at": 1798708800,
    "allowed_net": ["ethernet", "wifi"],
    "max_retries": 3
  },
  "policy": {
    "next_check_sec": 0,
    "jitter_sec": 900,
    "report_url": "https://ota.example.com/api/v1/ota/report",
    "report_progress": true,
    "progress_step_pct": 20,
    "progress_min_interval_sec": 3
  },
  "packages": [
    {
      "type": "web",
      "version": "1.5.1.2",
      "version_scheme": "numeric",
      "format": "pkg-v1",
      "url": "https://cdn.example.com/cam-x1/web_v1.5.1.2.bin",
      "size": 524288,
      "sha256": "11223344...",
      "reboot": false
    },
    {
      "type": "app",
      "version": "4.3.3.10",
      "version_scheme": "numeric",
      "format": "pkg-v1",
      "mode": "full",
      "min_version": "4.3.0.0",
      "max_version": "4.9.9.9",
      "allow_downgrade": false,
      "url": "https://cdn.example.com/cam-x1/app_v4.3.3.10.bin",
      "size": 2321632,
      "sha256": "aabbccdd...",
      "sig_alg": "embedded",
      "reboot": true,
      "auth_inherit": false,
      "notes": "Stability and power improvements"
    }
  ]
}
```

#### 响应字段规范

**顶层字段**：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `proto` | string | **是** | 固定 `"ct-ota/1"`，不匹配必须拒绝 |
| `req_id` | string | 建议 | 原样回显请求中的 `req_id` |
| `action` | string | **是** | 管控指令：`"none"`（无更新/暂停）\| `"upgrade"`（执行升级评估）\| `"defer"`（暂缓并按 `next_check_sec` 重试） |
| `release_id` | string | `upgrade` 必填 | 发布批次唯一标识（≤ 64 字节），用于状态关联与失败黑名单隔离 |
| `model` / `hw_rev` / `variant` | string 或 string[] | 建议 | 目标设备防误刷二次校验（非空时须匹配本机属性，防止代理/配置错误导致跨机型刷砖） |
| `server_time` | int64 | 条件必填 | 服务端 Unix 秒级时间；当配置了 `not_before`/`expires_at` 时**必须**提供 |
| `constraints` | object | 可选 | 升级执行前置门控 |
| `policy` | object | 可选 | 服务端对设备的检查频次与进度上报管控策略 |
| `packages` | array | `upgrade` 必填 | 待评估与升级的固件包列表 |

**`constraints`（升级门控）**：

| 字段 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `min_battery_pct` | int | `50` | 电池供电时的最低电量（生效值取 `max(本地配置, 服务端要求)`）；外接供电豁免 |
| `power_only` | bool | `false` | `true` 表示仅 `power == "external"` 时允许升级 |
| `not_before` / `expires_at` | int64 | `0` | 生效时间窗（Unix 秒）；当前时间（优先已同步时钟，否则取 `server_time`）不在窗口内则跳过 |
| `allowed_net` | string[] | 全部 | 允许下载固件的联网介质白名单（例如排除 `cellular` 避免高额流量费） |
| `max_retries` | int | `3` | 同一 `release_id + type + version` 允许的最大连续失败次数，超限拉黑 |

**`policy`（频率与上报管控）**：

| 字段 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `next_check_sec` | uint32 | `0` | 临时覆盖下次检查间隔（`0` = 遵循设备本地定点日程；非 `0` 时仅本次生效，设备**必须**实施安全下限保护如 ≥ `60–300s`，防止错误策略耗干电池；延后截止点**必须**在中间其他业务唤醒后仍保持有效，且**禁止**被顺带检查提前绕过） |
| `jitter_sec` | uint32 | 本地配置 | 动态覆盖随机抖动窗口（秒） |
| `report_url` | string | 空 | 状态与进度回传 URL；省略则设备不发起主动回调 |
| `report_progress` | bool | `false` | 是否期望设备在下载/烧录期间上报百分比进度（设备结合自身 `capabilities.progress_report` 响应） |
| `progress_step_pct` | uint8 | `20` | 进度上报最小百分比步进（建议范围 `5..50`） |
| `progress_min_interval_sec` | uint16 | `3` | 进度上报最小时间间隔（秒，防止高速局域网下瞬时连发请求） |

**`packages[]`（单包规范）**：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `type` | string | **是** | 目标组件类型，须在设备声明的 `capabilities.types` 内 |
| `version` | string | **是** | 目标版本号（≤ 32 字节） |
| `version_scheme` | string | 否 | 比对算法：`"numeric"`（默认）\| `"semver"` \| `"hash"` |
| `format` | string | 否 | 包容器格式；若指定且不在设备 `capabilities.formats` 内，拒绝并返回 `422` |
| `mode` | string | 否 | `"full"`（默认整包）\| `"delta"`（差分包；为 `"delta"` 时须同时提供 `base_version` 或 `base_sha256`） |
| `url` | string | **是** | 固件下载地址（`GET`），支持完整 `http(s)://` 或相对 `check_url` 目录的相对路径 |
| `size` | uint64 | 建议 | 固件总字节数（用于容量预检、`Content-Length` 核对及百分比进度计算） |
| `sha256` | string | **强烈建议** | 64 位小写十六进制 SHA-256 摘要 |
| `sig_alg` / `signature` | string | 可选 | 分离签名算法与 Base64/Hex 签名值（适用于无内嵌签名头的裸镜像格式） |
| `min_version` / `max_version` | string | 否 | 允许升级的当前版本区间（用于强制多跳过渡升级） |
| `allow_downgrade` | bool | 否 | 默认 `false`（仅 `target > current` 才升）；`true` 时允许受控回退（`target != current` 即刷，同版本永不重刷） |
| `reboot` | bool | 否 | 该包写入后是否需要重启；省略时由设备根据组件类型自行决定 |
| `auth_inherit` | bool | 否 | 默认 `false`（不向第三方 CDN/OSS 透传检查接口 `Authorization` 头） |
| `notes` | string | 否 | 变更说明（仅展示/审计，设备无需解析逻辑） |

---

## 4. 进度与终态上报接口（Report）

当响应提供了 `policy.report_url` 时，设备通过 **`POST <report_url>`**（`Content-Type: application/json`，复用检查接口的 `Authorization` 头）上报升级阶段、实时进度与最终结果。

### 4.1 上报载荷 JSON（Device → Server）

```json
{
  "proto": "ct-ota/1",
  "req_id": "chk-1798104000-a3f1",
  "device_id": "SN2026120001",
  "model": "CAM-X1",
  "release_id": "rel-20261224-v4.3.3",
  "pkg_index": 2,
  "pkg_total": 2,
  "type": "app",
  "from_version": "4.3.3.5",
  "to_version": "4.3.3.10",
  "phase": "downloading",
  "percent": 40,
  "bytes_done": 928653,
  "bytes_total": 2321632,
  "success": true,
  "code": 200,
  "message": "Downloading firmware",
  "ts": 1798104052
}
```

### 4.2 生命周期 `phase` 定义

| `phase` | 性质 | 触发时机与含义 |
|---|---|---|
| `accepted` | 阶段里程碑 | 通过门控与版本校验，准备开始升级批次 |
| `downloading` | 进度 / 里程碑 | 正在拉取固件（携带 `percent`、`bytes_done`、`bytes_total`） |
| `writing` | 进度 / 里程碑 | 正在写入闪存/安装（流式边下边写设备可合并在 `downloading` 或 `writing` 中择一上报） |
| `verifying` | 阶段里程碑 | 下载/写入完成，正在校验哈希与签名 |
| `rebooting` | 阶段里程碑 | 校验通过并已切换槽位，即将重启（`percent: 100`） |
| `done` | 终态（成功） | 无需重启的组件已生效完成（`percent: 100`） |
| `boot_confirmed` | 终态（成功） | 重启后新固件通过自检并固化槽位（`percent: 100`） |
| `rolled_back` | 终态（失败） | 重启后自检失败，已自动回滚至旧版本（`code: 409`） |
| `skipped` | 终态（跳过） | 因门控不满足（电量不足/网络不符/黑名单，`code: 412`）或不支持的组件类型/升级模式（`code: 501`）跳过 |
| `failed` | 终态（失败） | 下载、校验或写入出错中止 |

### 4.3 进度上报节流与受限设备兼容规则

1. **双条件防连发节流**：上报中间进度时，须同时满足 **百分比增量 ≥ `progress_step_pct`** 且 **距上次上报间隔 ≥ `progress_min_interval_sec`**（阶段切换如 `accepted` / `verifying` / `rebooting` / 终态不受节流限制，立即上报）。
2. **单 TLS 通道受限设备（`capabilities.progress_report == "milestones"`）**：
   - 许多轻量 MCU 无法在 HTTPS 流式下载的同时再开第二条 TLS 连接（RAM/Socket 受限）。此类设备**无需**在下载中途并发上报百分比，只需按顺序上报关键里程碑：`accepted`（下载前）→ 独立下载并校验 → `rebooting` / `done` / `failed`（下载结束后）→ `boot_confirmed` / `rolled_back`（重启后）；
   - 具备多并发连接能力的设备（`capabilities.progress_report == "percent"`）在 `policy.report_progress == true` 时，按节流规则在下载/写入中实时上报百分比。
3. **非致命容错（MUST）**：`report_url` 的任意超时、断网或非 2xx 响应都**严禁中止正在进行的固件下载或烧录**；终态结果应持久化到本地，待下次 Check-In 通过 `last_ota` 补报，服务端按 `(device_id, release_id, type, phase)` 去重。

### 4.4 统一语义错误码（`code`）

| `code` | 含义 |
|---|---|
| `200` | 成功 / 进行中 |
| `400` | 清单格式非法或必填字段缺失 |
| `401` | 鉴权失败 |
| `409` | 升级后启动自检失败并发生自动回滚 |
| `412` | 门控不满足（电量不足、非外接供电、网络介质不允许、不在时间窗或版本区间内、命中黑名单） |
| `422` | 固件包校验失败（容器格式不支持、型号/类型不匹配、`size`/`sha256`/签名不通过） |
| `500` | 设备内部错误（内存不足、存储擦写失败） |
| `501` | 不支持的组件 `type` 或 `mode`（如不支持差分包） |
| `502` | 固件文件下载失败（DNS/TLS/HTTP 非 2xx/中途断流） |
| `503` | 设备忙（与其他本地或远程 OTA 任务互斥冲突） |

---

## 5. 版本比对、多包顺序与防死循环状态机

### 5.1 版本比对算法

| `version_scheme` | 规则 | 适用组件 |
|---|---|---|
| `numeric`（默认） | 忽略前导 `v`/`V` 与 `-`/`_` 后缀；按 `.` 解析最多 4 段无符号整数，不足右侧补 `0`，自左向右逐段数值比较（如 `4.3.3` == `4.3.3.0` < `4.3.3.5`） | 绝大多数嵌入式固件 |
| `semver` | 遵循 SemVer 2.0.0（主.次.修订 + 预发布段字典/数值排序，如 `1.2.0-alpha.1 < 1.2.0-rc.1 < 1.2.0`） | 通用应用 / Linux 系统 |
| `hash` | 直接比对 `packages[].sha256` 与本地组件记录的 `sha256`（忽略大小写），不同则更新 | AI 模型、词表、资源包 |

- **默认防降级（`allow_downgrade: false`）**：仅当 `target > current` 且满足 `[min_version, max_version]` 区间时执行升级；
- **受控回退（`allow_downgrade: true`）**：当 `target != current` 时执行刷写（若版本已一致则始终跳过，杜绝重复刷写）。

### 5.2 多包执行顺序与原子性

当响应的 `packages[]` 存在多个待升级项时：
1. 设备**建议**按“免重启辅助组件 → 引导程序 → 主应用”的拓扑顺序执行（若设备无内置拓扑偏好，则严格按 `packages[]` 数组顺序执行）；
2. 若批次中任一组件 `reboot == true`，应将所有组件全部写入并校验完毕后**统一重启一次**；
3. 若任一前置关键组件写入或校验失败，应立即中止本批次剩余包并上报 `failed`。

### 5.3 状态机与防回滚死循环（MUST）

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Checking: "到达检查点 / 手动触发"
    Checking --> Idle: "204 / action=none / defer / 门控不满足"
    Checking --> Downloading: "命中待升级包且未在黑名单"
    Downloading --> Verifying: "流式拉取与写入完成"
    Downloading --> Failed: "网络/HTTP/写存储失败"
    Verifying --> Rebooting: "校验通过且需重启 (持久化待确认)"
    Verifying --> Done: "校验通过且免重启"
    Verifying --> Failed: "SHA256 / 签名 / 包头不匹配"
    Rebooting --> BootCheck: "重启加载新槽位"
    BootCheck --> Confirmed: "自检通过 (固化新槽位)"
    BootCheck --> RolledBack: "自检失败 (自动回滚旧槽位)"
    RolledBack --> Blacklisted: "首次回滚即拉黑该版本"
    Failed --> Blacklisted: "同批次版本连续失败 >= max_retries"
    Done --> Idle: "上报 done"
    Confirmed --> Idle: "上报 boot_confirmed"
    Blacklisted --> Idle: "上报 rolled_back / failed"
```

**重启后双因子确认（双槽位 A/B 平台推荐）**：
- 重启前将待确认记录持久化时，除 `(release_id, type, version)` 外，建议一并记录预期启动槽位（`expected_slot`）；下次启动确认时**同时校验实际启动槽位与运行版本号**，即便坏包与当前槽位固件版本号相同，也能可靠识别引导程序触发的自动回滚并上报 `rolled_back`（`409`）。

**防死循环黑名单规则（持久化于非易失存储）**：
- 按组件以字符串元组 `(release_id, type, version)` 为键（而非包体哈希）记录失败次数与回滚标记：
  - 下载/校验/写入连续失败达到 `constraints.max_retries`（默认 `3` 次）→ 将该 `(release_id, type, version)` 加入黑名单；
  - 发生重启自动回滚（`rolled_back`）→ **首次即加入黑名单**，防止坏包导致设备反复下载→重启→回滚耗尽电量或写损闪存；
  - 后续定时（`scheduled`）或顺带（`piggyback`）检查命中黑名单时，跳过下载并上报 `phase: "skipped", code: 412`；
  - 服务端变更 `version` 或 `release_id` 即不再命中原黑名单，将正常执行更新；用户显式发起手动触发（`trigger: "manual"`）时，会先清除该组件的黑名单记录再评估升级。

---

## 6. 设备端定时同步与低功耗调度模型（推荐配置规范）

对于支持定点拉取更新的终端，推荐提供以下统一配置项，兼顾常在线与低功耗电池设备：

```json
"http_ota_config": {
  "enable": false,
  "url": "https://ota.example.com/api/v1/ota/check",
  "auth_type": "none",
  "secret": "",
  "channel": "stable",

  "time_node_count": 1,
  "time_nodes": [10800],
  "weekdays": [0],

  "jitter_sec": 900,
  "piggyback_window_sec": 600,
  "min_battery_pct": 50,
  "power_only": false
}
```

### 调度与省电策略说明

1. **定点同步计划（`time_nodes[]` + `weekdays[]`）**：
   - 支持配置多个每日固定时间点 `time_nodes[]`（当日秒数 `0..86399`，如 `10800` = `03:00`）及一一对应的星期规则 `weekdays[]`（`0`=每天、`1..7`=周一至周日，如“每天 03:00”或“每周日 03:00”），天然对齐夜间低峰维护窗且长期不漂移。
2. **集群防雪崩抖动（`jitter_sec`）**：
   - 默认 `900s`（15 分钟）；设备基于 `hash(device_id) % jitter_sec` 计算固定偏移（或每次随机偏移），确保同批次成百上千台设备均匀分散在时间窗内访问服务器，避免整点洪峰。
3. **业务联网顺带检查（`piggyback_window_sec`）**：
   - 默认 `600s`（10 分钟）；若低功耗设备因常规业务（如定时上传）恰好已连上网，且距离下一个 OTA 检查时间点在 `piggyback_window_sec` 以内（且当前无服务端 `defer` 延后截止点生效），则直接顺带完成本次版本检查并标记该节点已执行，省去一次额外唤醒与联网开销。
4. **纯检查极简唤醒**：
   - 低功耗设备若本次仅因 OTA 检查唤醒，**建议**跳过与联网/升级无关的外设初始化（如采集传感、视频编解码、AI 推理等）；收到 `204` 或 `action="none"` 后应在数秒内迅速重入休眠。
5. **手动立即触发**：
   - 设备**建议**提供本地手动触发入口（`trigger: "manual"`），便于现场调试与紧急运维；手动触发不受 `jitter_sec` 与历史失败黑名单限制。

---

## 7. 服务器端版本管理与设备管控参考模型

本协议字段可直接映射为 5 张标准管理表，支撑多产品线统一运维：

```mermaid
erDiagram
    PRODUCT_MODEL ||--o{ FIRMWARE_PACKAGE : "owns"
    FIRMWARE_PACKAGE ||--o{ RELEASE_POLICY : "referenced by"
    DEVICE_INVENTORY ||--o{ OTA_AUDIT_LOG : "reports"
    RELEASE_POLICY ||--o{ OTA_AUDIT_LOG : "tracks"

    PRODUCT_MODEL {
        string model PK "产品型号"
        string hw_revs "支持的硬件版本"
        string variants "支持的SKU变体"
    }
    FIRMWARE_PACKAGE {
        string id PK
        string model FK
        string type "组件类型"
        string version "目标版本号"
        string format "包格式"
        string url "CDN/OSS下载地址"
        string sha256
        int size
    }
    RELEASE_POLICY {
        string release_id PK
        string model FK
        string channel "stable/beta/canary"
        string target_rule "all / device_id白名单 / group / percent"
        string status "active / paused / rollback"
        json constraints_json
        json policy_json
        json packages_json
    }
    DEVICE_INVENTORY {
        string device_id PK "全局唯一ID"
        string model
        string hw_rev
        string variant
        json components_json "每次Check-In自动刷新"
        json capabilities_json
        string power_state
        datetime last_check_at
        string last_ota_phase
    }
    OTA_AUDIT_LOG {
        int id PK
        string device_id FK
        string release_id FK
        string type
        string from_version
        string to_version
        string phase "downloading/boot_confirmed/rolled_back/failed"
        int percent
        int code
        datetime created_at
    }
```

### 服务端核心管控能力速查

| 管控需求 | 服务端实现方式 |
|---|---|
| **自动建档与全网版本台账** | 每次 `Check-In` 自动更新 `DEVICE_INVENTORY` 的机型、硬件版本、全部组件版本、供电与最后在线时间 |
| **灰度放量 / 白名单内测** | 按 `device_id` 白名单、`group` 分组或 `hash(device_id + release_id) % 100 < ratio` 命中返 `upgrade`，未命中返 `204` |
| **异常一键熔断** | 将策略状态切为 `paused` → 后续所有来检设备立刻收到 `204` 或 `action="none"`，零扩散 |
| **紧急受控回退** | 新建 `release_id`，对目标稳定旧包设 `allow_downgrade: true`（可选 `min_version` 限定只回退问题版本），已升坏包的设备自动回退，未升设备自动跳过 |
| **按网络/供电保护现场设备** | 下发 `constraints.allowed_net: ["ethernet","wifi"]`、`power_only: true` 或调高 `min_battery_pct` |
| **实时进度观测 & 省电切换** | 针对常在线或重点运维设备下发 `policy.report_progress: true` 查看百分比进度；对电池设备设 `false` 仅收终态 |
| **大批量削峰限流** | 服务端过载时返 `429` 或 `action="defer", policy.next_check_sec=1800`，或动态拉大 `policy.jitter_sec` |
