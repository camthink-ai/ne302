# CamThink 设备远程控制协议规范（CT-Remote/1）

> **English**: [CT_REMOTE_PROTOCOL.md](./CT_REMOTE_PROTOCOL.md) | **中文**

| 项目 | 内容 |
|---|---|
| **协议标识** | `CT-Remote/1` |
| **文档版本** | `v1.0` |
| **发布状态** | 正式版（Release） |
| **发布日期** | 2026-12-22 |
| **承载传输** | MQTT 3.1.1 / MQTT 5.0（UTF-8 JSON） |
| **适用设备** | CamThink 系列视觉与物联网终端（常连保活设备、纯深睡唤醒设备、混合多模设备） |
| **适用对象** | 设备端固件研发、云端管理平台研发、第三方系统集成方 |

> **规范用语说明**：本文档中的 **必须（MUST）**、**禁止（MUST NOT）**、**应该（SHOULD）**、**可以（MAY）** 遵循 RFC 2119 语义。

---

## 1. 概述与设计原则

`CT-Remote/1` 是一套面向多硬件形态、多接入模式的通用 MQTT 远程控制与运维协议，覆盖远程抓拍、配置读写、远程重启、固件 OTA 升级、能力发现与可选在线感知。

### 核心设计原则

1. **连接形态解耦**：协议以设备当前连接模型（`connectivity`：`always_online` / `sleep_wakeup`）与实时在线态（`state`：`online` / `sleeping` / `offline`）表达可达性，不绑定具体硬件供电类型或私有工作模式字段。
2. **深睡零冗余开销**：纯深睡唤醒周期**禁止**强制增加额外状态主题上报、睡前通知包或固定监听等待窗；云端预置保留消息（`retain=1`）与设备业务上行并行执行，无待执行指令时额外唤醒耗时接近 0 ms。
3. **在线感知多路可选**：协议提供标准 MQTT Birth + LWT 可选扩展，同时也兼容接入方通过 Broker 原生事件（如 EMQX `$SYS` / Webhook）或被动业务活跃时间戳判断在线状态，不绑定特定 Broker 厂商。
4. **指令下发策略开放**：协议支持即时直发、Broker Retain、上行回调队列、队列 + 队首 Retain 投影四种下发策略，接入方可按设备或按单条指令自由选择。
5. **渐进式能力裁剪**：核心信封极简；命令集、OTA 固件类型、配置同步粒度（全量 / 分节）与 Presence 扩展均按设备硬件能力按需实现，未实现能力统一返回 `501 Not Supported`。

---

## 2. 连接模型与接入方选型矩阵

### 2.1 设备连接模型（`connectivity`）

| 连接模型 | 典型硬件形态 | 通信特征 | 推荐在线感知 | 推荐指令下发 |
|---|---|---|---|---|
| `always_online` | 常电 / PoE / Wi-Fi / 4G 保活终端、混合机型全速模式 | 持续保持 MQTT 长连接与心跳 | Birth + LWT 或 Broker 原生事件 | `immediate`（`retain=0` 直发） |
| `sleep_wakeup` | 电池深睡定时/PIR 唤醒终端、混合机型低功耗模式 | 唤醒 → 建连上报 → 立即断电深睡 | 被动活跃度（深睡常规唤醒 0 状态包） | `queue+head_retain` 或 `retain` / `after_uplink` |
| `unknown` | 尚未上报能力或仅做最小接入的存量设备 | 未知，按保守策略路由 | 被动活跃度 | `retain` / `after_uplink` |

> **混合多模设备说明**：同一台设备可在不同运行态之间切换 `connectivity`（例如全速态为 `always_online`，切换至低功耗态后变为 `sleep_wakeup`）。

### 2.2 接入方独立选型维度

协议将四个能力维度解耦，接入方可按自身基础设施独立组合：

| 维度 | 可选实现 | 决策方 | 依赖关系 |
|---|---|---|---|
| **1. 指令下发方式** | `immediate` / `retain` / `after_uplink` / `queue+head_retain` | 接入方（可按单条指令切换） | 任选其一或混用 |
| **2. 在线状态感知** | MQTT Birth + LWT（`state` 主题） / Broker 原生事件 / 被动 `last_seen` | 接入方 + 设备开关 | 可选扩展（深睡唤醒默认关闭） |
| **3. 命令与 OTA 子集** | 按硬件实际能力实现（如仅 `ota_update` + `reboot`） | 设备端声明，不支持回 `501` | 仅信封必选 |
| **4. 配置同步粒度** | 全量 JSON 整包 / 按 `sections` 分节读写 | 设备端声明，接入方按需调用 | 可选 |

---

## 3. Topic 架构与命名规范

### 3.1 Topic 清单

仅需 **2 个必选 Topic** 即可完成全部业务与远程控制；**第 3 个 `state` Topic 为可选扩展**，仅在启用标准 Birth/LWT 在线感知时使用。

| 角色 | 是否必选 | 推荐命名（兼容命名） | 方向 | 推荐 QoS | Retain | 说明 |
|---|---|---|---|---|---|---|
| **下行控制（Control）** | **必选** | `ct/<dev_id>/down/control`（兼容 `ne302/<MAC6>/down/control`、`ne301/<MAC6>/down/control`） | Cloud → Device | `1`（兼容 `0`） | 按策略 `0` 或 `1` | 云端下发控制与运维指令 |
| **上行与回执（Report）** | **必选** | `ct/<dev_id>/up/report`（兼容 `ne302/<MAC6>/upload/report`、`ne301/<MAC6>/upload/report`） | Device → Cloud | `0` 或 `1` | `0` | 设备上报业务数据与指令阶段回执 |
| **在线状态（State）** | **可选** | `ct/<dev_id>/state`（兼容 `ne302/<MAC6>/state`、`ne301/<MAC6>/state`） | Device → Cloud | `1` | `1` | 常连态 Birth / 切换深睡宣告 / LWT 遗嘱；**深睡常规唤醒不使用此 Topic** |

### 3.2 命名与派生规则

- **设备标识 `<dev_id>`**：新接入设备推荐采用小写字母/数字（如 MAC 后 6 位或唯一设备号）；存量 NE302/NE301 默认采用大写 6 位十六进制 MAC（如 `ne302/278C51/down/control`），服务端匹配时**应该**对 `<dev_id>` 做大小写不敏感归一。
- **`state` 主题自动派生**：未显式配置自定义状态主题时，设备端与云端均按同一规则派生：从 Report 或 Control 主题中截取 `/upload/`、`/down/` 或 `/up/` 之前的前缀并拼接 `/state`；若无法匹配，则回退为 `ct/<client_id>/state`。设备端亦**可以**在高级配置中提供自定义状态主题覆盖项（禁用 `#`/`+` 通配符，长度 `< 128` 字节）。
- **独立回执路由**：若接入方希望将指令回执与大图业务流隔离，可将默认回执主题独立配置，或在单条下行指令中通过 `reply_to` 字段指定本次回执 Topic。
- **Topic 隔离要求**：启用 Birth/LWT 时，**应该**使用独立 `state` 主题，避免非预期断线的 LWT 载荷混入业务上行消费者。

---

## 4. 消息信封、状态机与错误码

### 4.1 下行指令信封（Cloud → Device）

发布到 Control Topic 的 UTF-8 JSON 对象：

```json
{
  "ver": 1,
  "cmd": "ota_update",
  "request_id": "req-20261222-001",
  "issued_at": 1797907200,
  "ttl_s": 3600,
  "expires_at": 1797910800,
  "reply_to": "ct/278c51/up/ack",
  "retained": true,
  "params": {
    "url": "https://ota.example.com/fw/ne302_v4.3.2.pkg",
    "firmware_type": "app",
    "version": "4.3.2.14"
  }
}
```

| 字段 | 类型 | 必选 | 说明 |
|---|---|---|---|
| `ver` | int | 推荐（缺省按 `1`） | 协议主版本号，当前固定为 `1` |
| `cmd` | string | **必选** | 指令名（小写下划线风格） |
| `request_id` | string | 推荐（≤63 字节） | 幂等去重与回执关联 ID |
| `params` | object | 按命令 | 命令参数对象；对于配置、OTA、重启等命令，设备端亦**可以**兼容顶层扁平字段（当 `params` 与顶层同时存在时，`params` 优先） |
| `ttl_s` | int | 可选 | 相对有效期（秒），配合 `issued_at` 计算过期时刻 |
| `issued_at` | int64 | 可选 | 云端签发时间戳（Unix 秒） |
| `expires_at` | int64 | 可选 | 绝对过期时间戳（Unix 秒）；同时提供 `expires_at` 与 `issued_at+ttl_s` 时以 `expires_at` 为准 |
| `reply_to` | string | 可选 | 指定本次指令回执的目标 Topic（缺省发布到默认 Report Topic） |
| `retained` | bool | 推荐（`retain=1` 时） | **保留消息载荷提示**：云端以 MQTT `retain=1` 发布指令时**应该**同步携带 `"retained": true` |

> **为什么需要 `"retained": true`（MQTT 3.1.1 §3.3.1.3 兼容）**：按 MQTT 3.1.1 规范，当设备**已经订阅** Control Topic 时，云端发来的 `retain=1` 消息在实时投递给该客户端时，Broker 会将 MQTT 报文头中的 `RETAIN` 标志置为 `0`（仅对后续新订阅者保持 `RETAIN=1`）。若设备仅检查报文头标志，将漏清 Broker 槽位，导致下次重启或唤醒重复执行。因此：
> - 云端发 `retain=1` 指令时**应该**附带 `"retained": true`；
> - 设备端只要满足 **`MQTT 报文头 RETAIN == 1` 或 `payload.retained == true`**，即视为保留消息并在执行终结/拒绝后向 Control Topic 发布空字节 `retain=1` 予以清理。

### 4.2 上行回执信封（Device → Cloud）

发布到 `reply_to`（若未指定则发到默认 Report Topic）的 UTF-8 JSON 对象：

```json
{
  "ver": 1,
  "cmd": "ota_update",
  "request_id": "req-20261222-001",
  "phase": "writing",
  "success": true,
  "code": 200,
  "message": "Writing firmware",
  "ts": 1797907215,
  "data": {
    "bytes": 1048576,
    "total": 4094464,
    "percent": 25
  }
}
```

| 字段 | 类型 | 必选 | 说明 |
|---|---|---|---|
| `ver` | int | 推荐（`1`） | 协议版本号 |
| `cmd` | string | **必选** | 回显请求中的 `cmd` |
| `request_id` | string | 若请求携带则**必选** | 原样回显请求中的 `request_id` |
| `phase` | string | **必选** | 阶段状态（见 §4.3） |
| `success` | bool | **必选** | 本阶段是否成功 |
| `code` | int | **必选** | 统一状态码（见 §4.4） |
| `message` | string | 可选 | 面向排查的可读描述 |
| `ts` | number | 可选 | 设备端 Unix 时间戳（秒） |
| `data` | object | 按命令 | 命令载荷（如能力对象、OTA 字节进度、配置热生效摘要等） |

> **前向兼容约定**：云端消费者与设备端解析器**必须**忽略信封及 `data` 中未识别的扩展字段（例如部分固件为兼容历史解析器，可能同时镜像 `timestamp`、`result_code`、顶层 `percent` 或 `reboot_required` 等字段）。

### 4.3 指令阶段状态机（`phase`）

```text
同步短指令 (sleep / task_completed):
  [收到指令] ──► done (200) | failed (4xx/5xx)

异步短/中耗时指令 (caps_report / config_get / config_set / capture):
  [收到指令] ──► accepted (200, 可选) ──► done (200) | failed (4xx/5xx)

重启类指令 (reboot):
  [收到指令] ──► accepted (200) ──► rebooting (200) ──► [设备复位]

OTA 升级指令 (ota_update):
  [收到指令] ──► accepted (200)
                    ├──► downloading (200, 可选进度)
                    ├──► writing     (200, bytes/total/percent)
                    ├──► rebooting   (200, 常连/配置态触发重启) ──► [重启] ──► boot_confirmed (200) | failed (500)
                    ├──► done        (200, 深睡快启延后至下次启动生效)
                    └──► failed      (4xx/5xx)
```

- `accepted` 仅代表指令已通过基础校验并入队，**不得**作为任务成功依据；
- 终态集合为：`done`、`boot_confirmed`、`failed`，以及 `reboot` 命令的 `rebooting`。

### 4.4 统一状态与错误码（`code`）

| `code` | 含义 | 典型触发条件 |
|---|---|---|
| `200` | OK | 成功（含 `accepted` / `downloading` / `writing` / `rebooting` / `done` / `boot_confirmed`） |
| `400` | Bad Request | 必填参数缺失或参数越界（如 OTA 缺少 `url`、非法的 `sys_clk_profile`） |
| `410` | Expired | 指令到达设备时已超过 `expires_at`（或 `issued_at + ttl_s`） |
| `412` | Precondition Failed | 前置条件不满足：电池电量不足拒绝 OTA（如 `< 30%`）、远程扩展指令开关关闭、常连模式收到 `sleep`、提交已因进入休眠/重启被锁止、深睡快启相机已关闭时收到 `capture` |
| `422` | Unprocessable Entity | 固件包校验失败：魔数/包头非法、CRC32/SHA256 校验失败、设备型号（`device_model`）或固件类型不匹配 |
| `500` | Internal Error | 设备内部错误（内存分配失败、NVS/Flash 写入失败、网络下载中断、OTA 重启回滚等） |
| `501` | Not Supported | 设备未实现该 `cmd` 或不支持指定的 `firmware_type` |
| `502` | Bad Gateway | OTA 下载源返回非 2xx HTTP 状态码（如 404/403） |
| `503` | Busy | 任务队列已满或存在互斥操作（如正在进行本地 Web OTA 升级） |
| `408` / `409` | 协议保留码 | 分别保留用于显式下载超时与业务版本/状态冲突，设备端可按需实现 |

> **非法 JSON 容错**：若 Control Topic 收到无法解析为合法 JSON 或缺少 `cmd` 的报文（无法构造有效回执），设备端**可以**静默丢弃；若该报文为保留消息（`RETAIN == 1`），**必须**同步清除 Broker Retain 防止死循环。

### 4.5 幂等去重与有效窗（TTL）

- **幂等去重**：设备端**应该**维护近期已受理/已执行 `request_id` 的内存环形缓冲（建议 ≥ 16 条），重复收到相同 `request_id` 时忽略执行并按需清理 Retain。**注意**：因 `503 Busy` 或 `412` 被拒绝的指令**不应**写入去重缓冲，以免云端重试被静默丢弃。
- **TTL 过期校验**：当指令携带 `expires_at`（或 `issued_at + ttl_s`）且设备 RTC 已校时（如 `now_unix > 1700000000`）时，若 `now_unix > expires_at`，设备**必须**拒绝执行、返回 `phase: "failed", code: 410`，并按需清理 Retain；若设备 RTC 尚未校时，**应该**跳过过期判定以免误拒。

---

## 5. 指令下发策略与深睡零等待机制

### 5.1 四种下发策略对比

| 策略 | MQTT `retain` | 适用场景 | 额外唤醒延迟 | 多指令并发 |
|---|:---:|---|---:|---|
| **`immediate`**（直发） | `0` | 常连在线设备（`always_online` + `online`） | 0 ms | 天然并发 |
| **`retain`**（单槽保留） | `1` | 轻量接入方控制深睡设备（单条预置） | 0 ms | 单槽（覆盖需确认） |
| **`after_uplink`**（上行回调队列） | `0` | 业务回调触发、禁用 Broker Retain 的环境 | 依赖设备睡前等待窗 | 服务端排队 |
| **`queue+head_retain`**（队列 + 队首投影） | 仅队首 `1` | 管理平台管理深睡/离线设备（**推荐**） | 0 ms | 无限排队、自动递补 |

### 5.2 智能路由（`auto`）推荐决策

管理平台提供默认 `auto` 策略时，推荐按以下规则路由，同时允许操作员显式覆盖为任意策略：

1. 若设备满足 `connectivity == "always_online"` 且 `state == "online"` 且无未完结 Retain 队首 → 使用 `immediate`（`retain=0` 直发）；
2. 其他情况（`sleep_wakeup`、`sleeping`、`offline`、`unknown` 或已有未完结 Retain 队首）→ 进入 `queue+head_retain`：
   - 队列为空时，将新指令标记为队首并立即以 `retain=1` + `"retained": true` 投影到 Broker；
   - 队列非空时，新指令在服务端数据库排队（不覆盖 Broker 当前队首）；
   - 当前队首到达终态（`done` / `boot_confirmed` / `failed` / `expired` / `cancelled`）后，自动将下一条未过期指令递补到 Broker Retain 槽位（或当设备已转为常连在线时直接 `retain=0` 下发）；
   - 若已投影的 Retain 队首在云端检查时已过 TTL，服务端**应该**主动向 Control Topic 发布空消息 `retain=1` 予以清理。

### 5.3 深睡唤醒零等待并行时序

```text
深睡设备（如 remote_cmd_listen_ms = 0）               MQTT Broker                 云端平台
  │                                                      │                           │
  │ 1. 定时 / PIR 唤醒 → 采图 & 建连                      │  (预置 retain=1 队首指令)  │
  │ 2. CONNECT（不配 LWT，0 状态包） ────────────────────►│                           │
  │ 3. 并发：SUBSCRIBE Control + PUBLISH 业务图 ─────────►│                           │
  │ ◄── SUBACK（若存在保留指令，Broker 立刻并行投递） ──────│                           │
  │                                                      │                           │
  │  [分支 A：无指令]                                     │                           │
  │  4a. 图片发完 & 收到 SUBACK (+ 短促宽限如 200 ms)      │                           │
  │      → 直接进入深睡（0 额外等待、0 状态包）             │                           │
  │                                                      │                           │
  │  [分支 B：收到 retain 指令]                           │                           │
  │  4b. 执行指令 → PUBLISH 回执 ────────────────────────►│ ──► 更新状态 & 递补下条    │
  │  5b. 队列清空后 PUBLISH "" (retain=1) 清理槽位 ──────►│                           │
  │  6b. 等待 QoS>0 Outbox 排空 → 进入深睡                │                           │
```

- **清理原则**：仅当指令满足 `RETAIN == 1` 或 `"retained": true` 时，设备在任务终结/拒绝且本地队列空闲后向 Control Topic 发送空载荷 `retain=1`；对于 `retain=0` 直发指令，设备**不得**多余发送清 Retain 报文。
- **等待窗兼容**：对于使用 `after_uplink` 策略的场景，设备端**可以**提供可选配置项 `remote_cmd_listen_ms`（如 `0–15000 ms`）；设为 `0` 即启用上述零额外等待模式。

---

## 6. 在线状态感知与能力发现（可选扩展）

### 6.1 三种解耦的在线感知方案

#### 方案 A：标准 MQTT Birth + LWT（独立 `state` 主题）

适用于**常连保活设备**及混合多模设备的常连模式，兼容任意标准 MQTT Broker。

- **开关门控**：受设备端扩展开关控制（如 NE302/NE301 绑定 `remote_cmd_enable`）；**纯深睡常规唤醒与开关关闭时必须省略 Birth 与 LWT（0 额外报文）**。
- **1. `CONNECT` 注册 LWT**（`topic = <state_topic>`, `qos = 1`, `retain = true`，嵌入握手报文 0 额外包）：
  ```json
  { "ver": 1, "state": "offline", "reason": "lwt" }
  ```
- **2. 建连并订阅完成后发布 Birth**（`topic = <state_topic>`, `qos = 1`, `retain = true`）：
  ```json
  {
    "ver": 1,
    "state": "online",
    "connectivity": "always_online",
    "keepalive_s": 180,
    "model": "NE302",
    "fw": "4.3.2.14",
    "ts": 1797907200,
    "caps": {
      "model": "NE302",
      "fw": "4.3.2.14",
      "connectivity": "always_online",
      "commands": ["caps_report", "capture", "sleep", "task_completed", "config_get", "config_report", "config_set", "config_update", "ota_update", "reboot", "restart"],
      "ota_types": ["app", "web", "fsbl", "wifi", "ai_1", "ai_2"],
      "config_schema": "ne301-full-v1",
      "config_sections": ["log_config", "ai_debug", "power_mode_config", "device_service", "work_mode_config", "mqtt_service", "network_service", "auth_mgr", "capture_upload_config", "webhook_config", "usb_config", "video_stream_config", "ble_prov_config", "sys_clk_profile"],
      "features": ["ttl", "section_config", "chunked_uplink", "presence"]
    }
  }
  ```
- **3. 常连主动切入深睡宣告**（`topic = <state_topic>`, `qos = 1`, `retain = true`）：
  当混合设备从常连态**主动切换**为深睡态时，发布 1 条保留消息覆盖先前的 `"online"` 态，并在断电休眠前发送正常 MQTT `DISCONNECT` 报文以抑制 Broker 触发 LWT：
  ```json
  {
    "ver": 1,
    "state": "sleeping",
    "connectivity": "sleep_wakeup",
    "keepalive_s": 180,
    "model": "NE302",
    "fw": "4.3.2.14",
    "ts": 1797907500,
    "next_wake_s": 3600
  }
  ```
  > 其中 `next_wake_s`、`keepalive_s`、`model`、`fw`、`ts` 均为可选字段。

#### 方案 B：Broker 原生连接事件（如 EMQX `$SYS` / Webhook）

接入方可在服务端直接订阅 `$SYS/brokers/+/clients/+/connected` 与 `disconnected`（或配置 Broker Webhook），通过 `client_id` 关联设备。设备端 **0 改动、0 额外报文**；因 `$SYS` 非 MQTT 国际标准，仅作为服务端可选插件。

#### 方案 C：被动业务活跃度推算

不订阅任何状态主题，仅基于设备业务上行时间 `last_seen_at` 推算：
- `sleep_wakeup` 设备：上行后短时处于 `online`（如 60 s），随后自动转为 `sleeping`，长期失联（如 `max(6 × offline_timeout, 1 h)`）后转为 `offline`；
- 未知/常连无 Birth 设备：超过 `offline_timeout` 未见上行后转为 `offline`。

#### 多源融合优先级

当管理平台启用自动融合模式时，权威连接态优先：`EMQX $SYS` / `Birth + LWT` > 业务上行活跃度。已通过 Birth/LWT 或 `$SYS` 确认的常连会话，**不应**被被动空闲超时误标离线。

### 6.2 设备能力声明（`caps`）

设备**可以**在 Birth 的 `caps` 字段或 `caps_report` 回执的 `data` 中声明自身能力，供云端按能力动态渲染 UI：

| 字段 | 类型 | 说明 |
|---|---|---|
| `model` | string | 设备型号标识（如 `"NE302"`、`"NE301"`、`"NE101"`） |
| `fw` | string | 当前运行主固件版本 |
| `hw` | string | 可选，硬件版本号 |
| `connectivity` | string | 当前连接模型：`always_online` / `sleep_wakeup` |
| `commands` | string[] | 支持的 `cmd` 名称列表（可包含别名） |
| `ota_types` | string[] | 支持的 `firmware_type` 列表 |
| `config_schema` | string | 配置结构标识（如 `"ne301-full-v1"`、`"ct-prov-v1"`） |
| `config_sections` | string[] | 支持按节读写的分节名列表（命名遵循对应 `config_schema`） |
| `features` | string[] | 扩展特性标签，如 `ttl`、`section_config`、`chunked_uplink`、`presence` |

---

## 7. 标准命令规范

### 7.1 `caps_report` — 能力查询

- **请求**：`{ "ver": 1, "cmd": "caps_report", "request_id": "r1" }`
- **响应**：`phase: "accepted"`（异步入队时） → `phase: "done", code: 200`，`data` 字段直接为 §6.2 能力对象。

### 7.2 `capture` — 远程抓拍

- **请求**：
  ```json
  {
    "ver": 1,
    "cmd": "capture",
    "request_id": "r2",
    "params": { "enable_ai": true, "store_to_sd": false, "chunk_size": 0 }
  }
  ```
  `params` 字段均可选：`enable_ai`（bool，是否执行 AI 推理）、`store_to_sd`（bool，是否落盘）、`chunk_size`（uint，覆盖单包字节数，`0` 为使用设备默认配置）。
- **响应**：`phase: "done"`（或 `failed`）；设备端**可以**省略 `accepted` 阶段直接回报终态，抓拍图片按设备既定图片上报格式（单包或分包）发布到 Report Topic。在相机硬件不可用状态（如低功耗快启已关闭相机）下，返回 `code: 412`。

### 7.3 `sleep` 与 `task_completed` — 休眠放行与任务结束

- **`sleep` 请求**：
  ```json
  { "ver": 1, "cmd": "sleep", "request_id": "r3", "params": { "duration_sec": 0 } }
  ```
  `duration_sec` 可选（`0` 表示遵循设备既有定时排程）。
  - 在 `sleep_wakeup` / 低功耗模式下：立即结束 `remote_cmd_listen_ms` 等待窗，返回 `phase: "done", code: 200`，待在途任务与 MQTT Outbox 排空后进入深睡；
  - 在 `always_online` / 全速模式下：拒绝强制休眠，返回 **`phase: "failed", code: 412`**（`"Sleep is only available in low-power mode"`），设备保持在线（若来自 Retain 则同步清理 Retain）；纯常连且完全无休眠硬件的设备亦可返回 `501`。
- **`task_completed` 请求**：
  `{ "ver": 1, "cmd": "task_completed", "request_id": "r4" }`
  通知设备当前云端交互任务已结束：低功耗模式下提前结束等待窗并触发休眠流程，全速模式下保持在线，均返回 `phase: "done", code: 200`。

### 7.4 `reboot`（别名：`restart`）— 远程重启

- **请求**：`{ "ver": 1, "cmd": "reboot", "request_id": "r5", "params": { "delay_seconds": 2 } }`（`delay_seconds` 可选，范围 `0–60`，设备端可强制最小排空延迟如 `2 s` 以确保回执送达）。
- **响应**：`accepted` → `phase: "rebooting", code: 200`。设备排空同队列兄弟任务，若曾收到保留指令（`RETAIN == 1` 或 `"retained": true`）则先清理 Broker Retain，随后执行洁净系统复位。若当前正在执行 OTA 烧录，返回 `code: 503`。

### 7.5 `config_get`（别名：`config_report`）— 配置读取

- **请求**：
  ```json
  { "ver": 1, "cmd": "config_get", "request_id": "r6", "params": { "sections": ["mqtt_service", "power_mode_config"] } }
  ```
  - 省略 `sections` 表示读取全量配置；
  - 携带 `sections`（JSON 字符串数组或逗号分隔字符串）表示按节过滤读取（适配大配置裁剪或窄带链路）。
- **响应**：`accepted` → `phase: "done", code: 200`。
  - 响应中携带 `config`（配置对象）、`config_schema`（架构标识）、`export_version`（可选）及 `partial`（bool，按节过滤时为 `true`）。
  - 为兼顾内存受限终端与标准信封解析，设备端可将上述字段置于 `data` 对象内或置于响应顶层（如 NE302/NE301 置于顶层以避免双份大 JSON 拷贝）；**云端解析器必须同时兼容 `payload.config` 与 `payload.data.config`**。
  - 若请求包含未知分节名，设备端**可以**返回 `501` 或忽略未知分节并返回已匹配子集（`partial: true`）。

### 7.6 `config_set`（别名：`config_update`）— 配置局部更新

- **请求**：
  ```json
  {
    "ver": 1,
    "cmd": "config_set",
    "request_id": "r7",
    "params": { "config": { "power_mode_config": { "current_mode": 1 } } }
  }
  ```
- **合并语义**：深度合并（Deep Merge），仅覆盖请求中出现的键；未出现的键保持设备当前值，**不会**恢复出厂默认。
- **生效模式与响应**：`accepted` → `phase: "done", code: 200`，通过以下字段告知云端生效方式（可置于 `data` 并镜像到顶层）：
  - `applied_live`（string[]）：已实时热生效的配置模块列表；
  - `reboot_required`（bool）与 `reboot_reasons`（string[]）：需重启才生效的模块原因列表；
  - `rebooting`（bool）：是否正在自动重启（例如低功耗快启态切向全速态时，需清除唤醒标志并洁净复位以拉起全速服务）；
  - `deferred_to_next_wake`（bool）：低功耗态下仅持久化至 NVS、下次唤醒冷启动自动生效。

### 7.7 `ota_update` — 远程固件升级

- **请求**：
  ```json
  {
    "ver": 1,
    "cmd": "ota_update",
    "request_id": "r8",
    "params": {
      "url": "https://ota.example.com/fw/ne302_app_v4.3.2.14.pkg",
      "firmware_type": "app",
      "version": "4.3.2.14",
      "sha256": "optional-hex-digest"
    }
  }
  ```
  - `url`（**必选**）：固件下载 URL（支持 HTTP / HTTPS）；
  - `firmware_type`（可选，默认 `"app"`）：须位于设备声明的 `ota_types` 集合内，不支持返回 `501`；
  - `version` / `sha256`（可选）：预期版本与摘要，供支持前置校验的设备跳过同版本或校验完整性。
- **安全门控与传输要求**：
  1. **供电门控**：外接供电直接放行；电池供电且电量低于设备安全阈值（如 `< 30%`）时**必须**拒绝并返回 `code: 412`；
  2. **互斥锁**：与本地 Web 升级互斥，冲突时返回 `code: 503`；
  3. **下载重试**：传输层瞬时故障可重试（如最多 3 次），HTTP 非 2xx（`502`）与校验/包头/型号错误（`422`）**必须**立即失败不重试；单槽分区（如 AI 模型）擦除前必须先卸载运行中模块，擦除后失败禁止重试或恢复加载旧分区；
  4. **进度上报**：`writing` 阶段在 `data` 中上报 `bytes`、`total`、`percent`（按百分比步进与最小时间间隔联合节流，如每 5%–10% 且间隔 ≥ 1 s）；
  5. **重启与闭环确认**：
     - 写入并回读校验通过后，设备将待确认记录（`request_id`、`firmware_type`、`version`）持久化到 NVS；
     - 常连/配置态先上报 `phase: "rebooting"`，待队列排空并按需清理 Retain（`RETAIN == 1` 或 `"retained": true`）后重启；深睡快启态可上报 `phase: "done"` 延后至下次唤醒生效；
     - 下次启动连上 MQTT 后，设备核对实际运行版本与预期版本：一致则向默认 Report Topic 上报 `phase: "boot_confirmed", success: true, code: 200`（附 `running_version` / `data.version`），不一致（发生回滚）则上报 `phase: "failed", success: false, code: 500`，待 Outbox 排空后清除 NVS 标记。

---

## 8. 安全与可靠性建议

1. **链路加密**：公网部署**应该**启用 MQTTS（TLS 1.2+）与 HTTPS OTA 下载，并校验证书链；内网隔离环境可使用明文 MQTT / HTTP。
2. **Broker ACL 最小权限**：每台设备凭证**应该**仅允许订阅自身 Control Topic、仅允许发布自身 Report Topic 与（可选）State Topic，并允许向自身 Control Topic 发布空字节 `retain=1` 以清理已消费的保留指令。
3. **敏感配置保护**：`config_get` / `config_report` 返回的配置可能包含 Wi-Fi 密码、MQTT 凭据、管理密码或推流密钥，**必须**在受信任通道传输，云端与日志系统**禁止**将其明文转存至公开日志。
4. **防死循环与防覆盖**：设备对非法、过期、重复或被拒的保留消息**必须**及时清理 Broker 槽位；采用单槽 `retain` 模式时，云端在覆盖未完结保留指令前**应该**提示确认（或优先采用 `queue+head_retain` 模式）。
5. **休眠前报文排空**：设备在进入断电深睡前，对于 QoS > 0 的回执、`boot_confirmed` 与清 Retain 报文，**应该**等待 MQTT Outbox 排空（设上限超时如 3 s），防止掉电丢包造成指令重放或确认丢失。

---

## 9. 多机型能力画像与接入参考

### 9.1 典型设备画像

| 维度 | 混合多模视觉终端（如 NE302 / NE301） | 纯深睡超低功耗终端（如 NE101） | 常连保活终端（4G/PoE/Wi-Fi） |
|---|---|---|---|
| `connectivity` | 全速态 `always_online`；低功耗态 `sleep_wakeup` | 固定 `sleep_wakeup` | 固定 `always_online` |
| Presence（Birth/LWT） | 全速态开启（独立 `state` 主题）；低功耗唤醒关闭 | 关闭（0 额外状态包） | 推荐开启（建连 1 次 + LWT） |
| `ota_types` | `["app","web","fsbl","wifi","ai_1","ai_2"]` | `["app"]` | 按硬件分区声明 |
| 配置同步 | 支持全量与按 `sections` 过滤（`ne301-full-v1`） | 推荐按 `sections` 分节同步 | 全量或分节 |
| 供电门控 | 电池 `< 30%` 拒收 OTA；外接供电放行 | 电池低压拒收 OTA；外接供电放行 | 常电免门控；电池保活 `< 30%` 拒收 |

### 9.2 典型接入方案

| 接入方类型 | 推荐组合 | 接入成本 |
|---|---|---|
| **轻量工具 / 脚本** | 2 Topic（Control + Report）+ `retain=1` 单条预置 + 忽略 `state` | 极低（10 分钟接入） |
| **已有 EMQX / 规则引擎平台** | 2 Topic + Broker `$SYS`/Webhook 在线态 + 在线直发 / 离线 `retain` 或 `after_uplink` | 低（复用现有在线体系，设备 0 额外包） |
| **完整设备管理平台** | 3 Topic（含 `state`）+ `auto` 智能路由（常连直发 / 深睡 `queue+head_retain` + TTL）+ Birth/LWT 融合在线态 | 中（全生命周期跨机型统一管控） |

---

## 10. 版本记录

| 版本 | 日期 | 说明 |
|---|---|---|
| `v1.0` | 2026-12-22 | `CT-Remote/1` 协议正式版发布：统一消息信封、错误码、四种下发策略、深睡零等待 Retain 机制、可选 Birth/LWT 在线感知、能力发现与七组标准运维命令规范。 |
