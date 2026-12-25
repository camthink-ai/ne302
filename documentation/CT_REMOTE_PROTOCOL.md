# CamThink Device Remote Control Protocol Specification (CT-Remote/1)

> **English** | **中文**: [CT_REMOTE_PROTOCOL_cn.md](./CT_REMOTE_PROTOCOL_cn.md)

| Item | Details |
|---|---|
| **Protocol ID** | `CT-Remote/1` |
| **Document Version** | `v1.1` |
| **Status** | Release |
| **Release Date** | 2026-12-25 |
| **Transport** | MQTT 3.1.1 / MQTT 5.0 (UTF-8 JSON) |
| **Target Devices** | CamThink vision and IoT terminals (always-online devices, deep-sleep wake-up devices, hybrid multi-mode devices) |
| **Audience** | Firmware engineers, cloud platform developers, third-party system integrators |

> **Conventions**: The key words **MUST**, **MUST NOT**, **SHOULD**, and **MAY** in this document are to be interpreted as described in RFC 2119.

---

## 1. Overview & Design Principles

`CT-Remote/1` is a general-purpose MQTT remote control and device operations protocol designed for heterogeneous hardware and deployment models. It covers remote capture, configuration read/write, remote reboot, over-the-air (OTA) firmware upgrades, capability discovery, and optional online presence tracking.

### Core Design Principles

1. **Connectivity Abstraction**: Reachability is expressed via the device's current connectivity model (`connectivity`: `always_online` / `sleep_wakeup`) and real-time presence state (`state`: `online` / `sleeping` / `offline`), decoupled from specific hardware power sources or vendor-private operating modes.
2. **Zero Overhead for Deep-Sleep Cycles**: Pure deep-sleep wake cycles **MUST NOT** require extra state-topic publications, pre-sleep farewell packets, or fixed listen windows. Cloud-staged retained commands (`retain=1`) are delivered in parallel with normal business uplinks, incurring near-0 ms extra wake overhead when idle.
3. **Flexible Presence Detection**: The protocol provides a standard MQTT Birth + LWT optional extension while remaining fully compatible with broker-native connection events (such as EMQX `$SYS` / webhooks) or passive uplink activity timestamps—with zero broker lock-in.
4. **Open Command Dispatch Strategies**: Four dispatch strategies—immediate direct send, broker retain, post-uplink callback queue, and queue with head-retain projection—are supported and selectable per device or per command.
5. **Progressive Capability Scaling**: The core envelope is minimal. Commands, OTA firmware types, configuration sync granularity (full / section-based), and presence extensions are declared according to hardware capability; unimplemented capabilities return `501 Not Supported`.

---

## 2. Connectivity Models & Integrator Selection Matrix

### 2.1 Device Connectivity Models (`connectivity`)

| Model | Typical Hardware | Communication Pattern | Recommended Presence | Recommended Dispatch |
|---|---|---|---|---|
| `always_online` | Mains / PoE / Wi-Fi / 4G always-connected terminals; hybrid devices in full-speed mode | Persistent MQTT session with keepalive | Birth + LWT or broker-native events | `immediate` (`retain=0` direct) |
| `sleep_wakeup` | Battery-powered timer/PIR deep-sleep terminals; hybrid devices in low-power mode | Wake → connect & upload → immediately enter deep sleep | Passive activity (0 state packets on routine wakes) | `queue+head_retain`, `retain`, or `after_uplink` |
| `unknown` | Legacy or minimally integrated devices that have not reported capabilities | Unknown; route conservatively | Passive activity | `retain` / `after_uplink` |

> **Hybrid Multi-Mode Devices**: A single device may transition between connectivity models at runtime (for example, `always_online` in full-speed mode and `sleep_wakeup` after switching to low-power mode).

### 2.2 Independent Integrator Dimensions

The protocol decouples four orthogonal dimensions so integrators can combine them to match their infrastructure:

| Dimension | Available Options | Decided By | Coupling & Notes |
|---|---|---|---|
| **1. Dispatch Strategy** | `immediate` / `retain` / `after_uplink` / `queue+head_retain` | Integrator (overridable per command) | Any single option or mix |
| **2. Presence Tracking** | MQTT Birth + LWT (`state` topic) / broker-native events / passive `last_seen` | Integrator + device toggle (`presence_enable`) | Optional extension (default off for legacy compatibility; always off on routine deep-sleep wakes) |
| **3. Command & OTA Subset** | Implement per hardware capability (e.g., `ota_update` + `reboot` only) | Device declaration (`caps`); unsupported → `501` | Only envelope is mandatory |
| **4. Config Sync Granularity** | Full JSON payload / section-filtered `sections` | Device declaration; cloud invokes on demand | Optional |

---

## 3. Topic Architecture & Naming Conventions

### 3.1 Topic Inventory

Only **2 required topics** are needed for complete business data uplink and remote control. A **3rd optional `state` topic** is used only when standard Birth/LWT presence tracking is enabled.

| Role | Required | Recommended Naming (Legacy Compatible) | Direction | Recommended QoS | Retain | Description |
|---|---|---|---|---|---|---|
| **Downlink Control** | **Required** | `ct/<dev_id>/down/control` (compat: `ne302/<MAC6>/down/control`, `ne301/<MAC6>/down/control`) | Cloud → Device | `1` (compat: `0`) | `0` or `1` per strategy | Cloud dispatches control and ops commands |
| **Uplink & Receipts** | **Required** | `ct/<dev_id>/up/report` (compat: `ne302/<MAC6>/upload/report`, `ne301/<MAC6>/upload/report`) | Device → Cloud | `0` or `1` | `0` | Device publishes telemetry/images and command phase receipts |
| **Presence State** | **Optional** | `ct/<dev_id>/state` (compat: `ne302/<MAC6>/state`, `ne301/<MAC6>/state`) | Device → Cloud | `1` | `1` | Always-online Birth, sleep-transition notice, and LWT; **not used on routine deep-sleep wakes** |

### 3.2 Naming & Derivation Rules

- **Device Identifier (`<dev_id>`)**: New devices SHOULD use lowercase alphanumeric IDs (such as the last 6 hex digits of the MAC address or a unique device ID). Legacy NE302/NE301 devices default to uppercase 6-hex MAC suffixes (e.g., `ne302/278C51/down/control`); servers SHOULD normalize `<dev_id>` case-insensitively.
- **Automatic `state` Topic Derivation**: When no custom state topic is configured, both device and cloud derive it identically: take the prefix before `/upload/`, `/down/`, or `/up/` from the Report or Control topic and append `/state`; if none matches, fall back to `ct/<client_id>/state`. Devices MAY expose a custom state-topic override in advanced settings (MUST reject `#`/`+` wildcards and keep length `< 128` bytes).
- **Dedicated Receipt Routing**: Integrators wishing to separate command receipts from large image uplinks may configure a separate receipt topic or specify `reply_to` in individual downlink commands.
- **Topic Isolation**: When Birth/LWT is enabled, a dedicated `state` topic SHOULD be used so unexpected-disconnect LWT payloads do not pollute business uplink consumers.

---

## 4. Message Envelopes, State Machine & Error Codes

### 4.1 Downlink Command Envelope (Cloud → Device)

UTF-8 JSON object published to the Control Topic:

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

| Field | Type | Required | Description |
|---|---|---|---|
| `ver` | int | Recommended (default `1`) | Major protocol version, currently fixed at `1` |
| `cmd` | string | **Required** | Command name (`snake_case`) |
| `request_id` | string | Recommended (≤ 63 bytes) | Idempotency deduplication and receipt correlation ID |
| `params` | object | Per command | Command parameters object; for config, OTA, and reboot commands, devices MAY also accept top-level flat fields (`params` takes precedence when both are present) |
| `ttl_s` | int | Optional | Relative lifetime in seconds, combined with `issued_at` to compute expiry |
| `issued_at` | int64 | Optional | Cloud issue timestamp (Unix seconds) |
| `expires_at` | int64 | Optional | Absolute expiry timestamp (Unix seconds); takes precedence over `issued_at + ttl_s` when both are provided |
| `reply_to` | string | Optional | Target topic for receipts of this command (defaults to the Report Topic) |
| `retained` | bool | Recommended (when `retain=1`) | **Retained payload hint**: when publishing a command with MQTT `retain=1`, the cloud SHOULD also include `"retained": true` |

> **Why `"retained": true` is needed (MQTT 3.1.1 §3.3.1.3)**: Per MQTT 3.1.1, when a client is **already subscribed** to the Control Topic and receives a live-published `retain=1` message, the broker delivers it with the MQTT header `RETAIN` flag set to `0` (preserving `RETAIN=1` only for subsequent new subscribers). Checking only the MQTT header flag would skip clearing the broker's retain slot, causing duplicate execution on the next reboot or wake. Therefore:
> - Clouds publishing with `retain=1` SHOULD include `"retained": true`;
> - Devices MUST treat a command as retained whenever **`MQTT header RETAIN == 1` OR `payload.retained == true`**, and clear the slot by publishing an empty payload with `retain=1` to the Control Topic once the command finishes or is rejected.

### 4.2 Uplink Receipt Envelope (Device → Cloud)

UTF-8 JSON object published to `reply_to` (or the default Report Topic):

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

| Field | Type | Required | Description |
|---|---|---|---|
| `ver` | int | Recommended (`1`) | Protocol version |
| `cmd` | string | **Required** | Echoes the requested `cmd` |
| `request_id` | string | **Required** if sent in request | Echoes the requested `request_id` verbatim |
| `phase` | string | **Required** | Lifecycle phase (see §4.3) |
| `success` | bool | **Required** | Whether this phase succeeded |
| `code` | int | **Required** | Unified status/error code (see §4.4) |
| `message` | string | Optional | Human-readable diagnostic summary |
| `ts` | number | Optional | Device Unix timestamp (seconds) |
| `data` | object | Per command | Command-specific payload (capabilities object, OTA progress bytes, live-apply summary, etc.) |

> **Forward Compatibility**: Both cloud consumers and device parsers MUST ignore unrecognized extension fields in the envelope or `data` (for instance, firmware may mirror `timestamp`, `result_code`, top-level `percent`, or `reboot_required` for backward compatibility).

### 4.3 Command Phase State Machine (`phase`)

```text
Synchronous short commands (sleep / task_completed):
  [Received] ──► done (200) | failed (4xx/5xx)

Asynchronous short/medium commands (caps_report / config_get / config_set / capture):
  [Received] ──► accepted (200, optional) ──► done (200) | failed (4xx/5xx)

Reboot commands (reboot):
  [Received] ──► accepted (200) ──► rebooting (200) ──► [Device Reset]

OTA upgrade commands (ota_update):
  [Received] ──► accepted (200)
                    ├──► downloading (200, optional progress)
                    ├──► writing     (200, bytes/total/percent)
                    ├──► rebooting   (200, always-online/config mode) ──► [Reboot] ──► boot_confirmed (200) | failed (500)
                    ├──► done        (200, deep-sleep fast-wake deferred to next boot)
                    └──► failed      (4xx/5xx)
```

- `accepted` indicates only that basic validation passed and the job was queued; it **MUST NOT** be treated as completion.
- Terminal phases are: `done`, `boot_confirmed`, `failed`, and `rebooting` for `reboot` commands.

### 4.4 Unified Status & Error Codes (`code`)

| `code` | Meaning | Typical Trigger Conditions |
|---|---|---|
| `200` | OK | Phase succeeded (`accepted` / `downloading` / `writing` / `rebooting` / `done` / `boot_confirmed`) |
| `400` | Bad Request | Missing required parameter or out-of-range value (e.g., OTA missing `url`, invalid `sys_clk_profile`) |
| `403` | Forbidden | Operation explicitly disabled by device policy (e.g., `ota_update` rejected when `remote_ota_enable` is `false`) |
| `410` | Expired | Command arrived past `expires_at` (or `issued_at + ttl_s`) |
| `412` | Precondition Failed | Precondition not met: low battery rejecting OTA (e.g., `< 30%`), `sleep` received in always-online mode, submission locked due to pending sleep/reboot, or `capture` received on a deep-sleep fast-wake after camera shutdown |
| `422` | Unprocessable Entity | Firmware package validation failed: invalid magic/header, CRC32/SHA256 mismatch, or `device_model` / firmware type mismatch |
| `500` | Internal Error | Internal device failure (OOM, NVS/Flash write failure, aborted download, OTA boot rollback, etc.) |
| `501` | Not Supported | Device does not implement this `cmd` or does not support the specified `firmware_type` |
| `502` | Bad Gateway | OTA download server returned a non-2xx HTTP status (e.g., 404/403) |
| `503` | Busy | Command queue is full or mutually exclusive operation in progress (e.g., local Web OTA active) |
| `408` / `409` | Reserved | Reserved for explicit download timeout and version/state conflict respectively; devices may implement on demand |

> **Malformed JSON Handling**: If the Control Topic receives unparseable JSON or a payload lacking `cmd` (making a structured receipt impossible), the device MAY silently drop it; if the message was retained (`RETAIN == 1`), the device MUST still clear the broker retain slot to prevent an infinite loop.

### 4.5 Idempotency & Time-to-Live (TTL)

- **Idempotency Deduplication**: Devices SHOULD maintain an in-memory ring buffer of recently accepted/executed `request_id` values (recommended ≥ 16 entries). Duplicate `request_id` deliveries are ignored (clearing retain if applicable). **Important**: Commands rejected with `503 Busy` or `412` SHOULD NOT be recorded in the dedup buffer so cloud retries are not silently dropped.
- **TTL Expiry Validation**: When a command specifies `expires_at` (or `issued_at + ttl_s`) and the device RTC has valid wall-clock time (e.g., `now_unix > 1700000000`), if `now_unix > expires_at`, the device MUST reject it with `phase: "failed", code: 410` and clear retain if applicable. If the RTC is unsynchronized, the device SHOULD skip expiry checks to avoid false rejections.

---

## 5. Dispatch Strategies & Deep-Sleep Zero-Wait Mechanism

### 5.1 Comparison of Four Dispatch Strategies

| Strategy | MQTT `retain` | Best Fit | Extra Wake Latency | Multi-Command Queueing |
|---|:---:|---|---:|---|
| **`immediate`** | `0` | Always-online connected devices (`always_online` + `online`) | 0 ms | Native concurrency |
| **`retain`** | `1` | Lightweight scripts controlling deep-sleep devices (single slot) | 0 ms | Single slot (overwrite confirmation advised) |
| **`after_uplink`** | `0` | Uplink-triggered callbacks or brokers with retain disabled | Depends on pre-sleep listen window | Server-side queue |
| **`queue+head_retain`** | Head only (`1`) | Management platforms controlling deep-sleep / offline devices (**Recommended**) | 0 ms | Unlimited queue with automatic head promotion |

### 5.2 Recommended Smart Routing (`auto`)

When a management platform offers an `auto` default policy (while letting operators explicitly override per command), the recommended decision flow is:

1. If `connectivity == "always_online"` AND `state == "online"` AND no unfinished retained head exists → dispatch via `immediate` (`retain=0`).
2. Otherwise (`sleep_wakeup`, `sleeping`, `offline`, `unknown`, or an unfinished retained head exists) → route via `queue+head_retain`:
   - When the queue is empty, mark the command as head and publish it to the broker with `retain=1` and `"retained": true`;
   - When the queue is non-empty, persist the new command in the server database without overwriting the active broker head;
   - Once the head reaches a terminal state (`done` / `boot_confirmed` / `failed` / `expired` / `cancelled`), automatically promote the next unexpired queued command to the broker retain slot (or dispatch directly with `retain=0` if the device has become `always_online` + `online`);
   - If a projected retained head expires server-side before delivery, the server SHOULD publish an empty `retain=1` message to the Control Topic to clear it.

### 5.3 Deep-Sleep Zero-Wait Parallel Sequence

```text
Deep-Sleep Device (remote_cmd_listen_ms = 0)            MQTT Broker                 Cloud Platform
  │                                                      │                           │
  │ 1. Timer / PIR wake → capture & connect              │ (staged retain=1 head)    │
  │ 2. CONNECT (no LWT, 0 state packets) ───────────────►│                           │
  │ 3. Parallel: SUBSCRIBE Control + PUBLISH uplink ────►│                           │
  │ ◄── SUBACK (if retained cmd exists, delivered now) ──│                           │
  │                                                      │                           │
  │  [Branch A: No pending command]                      │                           │
  │  4a. Uplink finished & SUBACK (+ brief 200 ms grace) │                           │
  │      → enter deep sleep (0 extra wait, 0 state pkt)  │                           │
  │                                                      │                           │
  │  [Branch B: Retained command delivered]              │                           │
  │  4b. Execute command → PUBLISH receipt ─────────────►│ ──► update & promote next │
  │  5b. When local queue idle: PUBLISH "" (retain=1) ──►│                           │
  │  6b. Drain QoS>0 outbox → enter deep sleep           │                           │
```

- **Conditional Clear Rule**: Devices publish an empty `retain=1` clear message to the Control Topic **only** when a command arrived with `RETAIN == 1` or `"retained": true` (and after local jobs drain or on immediate rejection). Direct `retain=0` commands **MUST NOT** emit unnecessary retain-clear packets.
- **Listen-Window Compatibility**: To support `after_uplink` workflows, devices MAY expose an optional `remote_cmd_listen_ms` setting (e.g., `0–15000 ms`); setting `0` selects the zero-wait parallel mode above.

---

## 6. Online Presence & Capability Discovery (Optional Extensions)

### 6.1 Three Decoupled Presence Options

#### Option A: Standard MQTT Birth + LWT (Dedicated `state` Topic)

Ideal for **always-online devices** and hybrid devices in always-online mode; works with any standard MQTT broker.

- **Mode & Switch Gating**: In always-online (`full_speed`) and low-power config modes, standard/extended commands (`config_get`, `config_set`, `reboot`, `caps_report`) are enabled by default (just like `capture`/`sleep`). Active state-topic presence reporting (Birth, LWT, and sleep/power-mode transitions) is gated by `presence_enable` (**default `false`** for legacy compatibility): when `false`, the device omits LWT on `CONNECT` and sends **0** messages to `state_topic` on connect, disconnect, or mode switch; when `true`, full-speed mode registers LWT, publishes Birth, and emits mode-change transitions, while routine deep-sleep wakes (`sleep_wakeup`) still **MUST omit Birth & LWT (0 extra packets)**. Downlink subscription during deep-sleep wakes is controlled by `remote_cmd_enable`, and MQTT `ota_update` is independently gated globally by `remote_ota_enable` (default `false`; returns `403` when disabled).
- **1. Register LWT in `CONNECT`** (`topic = <state_topic>`, `qos = 1`, `retain = true`, embedded in handshake with 0 extra packets):
  ```json
  { "ver": 1, "state": "offline", "reason": "lwt" }
  ```
- **2. Publish Birth after connect & subscribe** (`topic = <state_topic>`, `qos = 1`, `retain = true`):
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
      "ota_types": ["app", "web", "fsbl", "wifi", "ai"],
      "remote_ota_enabled": true,
      "presence_enabled": true,
      "config_schema": "ne301-full-v1",
      "config_sections": ["log_config", "ai_debug", "power_mode_config", "device_info", "device_service", "usb_config", "network_service", "mqtt_service", "work_mode_config", "webhook_config", "capture_upload_config", "video_stream_config", "http_ota_config", "auth_mgr", "sys_clk_profile"],
      "features": ["ttl", "section_config", "chunked_uplink", "presence"]
    }
  }
  ```
- **3. Sleep-Transition Announcement** (`topic = <state_topic>`, `qos = 1`, `retain = true`):
  When a hybrid device **intentionally transitions** from always-online mode into sleep mode, it publishes a retained `"sleeping"` payload to overwrite `"online"` and sends a clean MQTT `DISCONNECT` packet prior to power-down so the broker suppresses LWT:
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
  > `next_wake_s`, `keepalive_s`, `model`, `fw`, and `ts` are all optional.

#### Option B: Broker-Native Connection Events (e.g., EMQX `$SYS` / Webhooks)

Integrators may subscribe server-side to `$SYS/brokers/+/clients/+/connected` and `disconnected` (or configure broker webhooks), correlating events by `client_id`. Requires **0 firmware changes and 0 extra device packets**. Because `$SYS` is broker-specific rather than an MQTT standard, it is an optional server plugin.

#### Option C: Passive Uplink Activity Inference

Requires no state-topic subscriptions and infers status purely from `last_seen_at`:
- `sleep_wakeup` devices: brief `online` window after uplink (e.g., 60 s) → automatically transitions to `sleeping` → transitions to `offline` after extended silence (e.g., `max(6 × offline_timeout, 1 h)`);
- `unknown` or always-online devices without Birth: transitions to `offline` after `offline_timeout` without traffic.

#### Multi-Source Fusion Priority

In automatic fusion mode, authoritative connection signals take precedence: `EMQX $SYS` / `Birth + LWT` > passive uplink activity. An always-online session confirmed by Birth/LWT or `$SYS` **SHOULD NOT** be falsely marked offline due to passive uplink inactivity.

### 6.2 Capability Declaration (`caps`)

Devices MAY advertise capabilities inside Birth (`caps`) or in response to `caps_report` (`data`), enabling clouds to render device-appropriate controls dynamically:

| Field | Type | Description |
|---|---|---|
| `model` | string | Device model identifier (e.g., `"NE302"`, `"NE301"`, `"NE101"`) |
| `fw` | string | Running main firmware version |
| `hw` | string | Optional hardware revision |
| `connectivity` | string | Current connectivity model: `always_online` / `sleep_wakeup` |
| `commands` | string[] | Supported `cmd` names (may include aliases; `ota_update` is omitted when `remote_ota_enabled` is `false`) |
| `ota_types` | string[] | Supported `firmware_type` values (empty array `[]` when `remote_ota_enabled` is `false`) |
| `remote_ota_enabled` | bool | Optional. Whether MQTT remote `ota_update` commands are currently permitted by device policy |
| `presence_enabled` | bool | Optional. Whether active `state`-topic Birth/LWT presence reporting is currently enabled on the device |
| `config_schema` | string | Configuration schema identifier (e.g., `"ne301-full-v1"`, `"ct-prov-v1"`) |
| `config_sections` | string[] | Section names supported for partial read/write under `config_schema` |
| `features` | string[] | Capability tags such as `ttl`, `section_config`, `chunked_uplink`, `presence` (`presence` is included only when active presence reporting is enabled) |

---

## 7. Standard Command Specifications

### 7.1 `caps_report` — Query Device Capabilities

- **Request**: `{ "ver": 1, "cmd": "caps_report", "request_id": "r1" }`
- **Response**: `phase: "accepted"` (when queued asynchronously) → `phase: "done", code: 200`, with `data` containing the §6.2 capability object.

### 7.2 `capture` — Remote Image Capture

- **Request**:
  ```json
  {
    "ver": 1,
    "cmd": "capture",
    "request_id": "r2",
    "params": { "enable_ai": true, "store_to_sd": false, "chunk_size": 0 }
  }
  ```
  All `params` fields are optional: `enable_ai` (bool, run AI inference), `store_to_sd` (bool, persist locally), `chunk_size` (uint, override per-chunk raw bytes; `0` uses device default).
- **Response**: `phase: "done"` (or `failed`); devices MAY omit `accepted` and report the terminal phase directly. Captured imagery is published to the Report Topic using the standard single-shot or chunked image format defined in **§8**. If camera hardware is unavailable (e.g., closed after a deep-sleep fast-wake), return `code: 412`.

### 7.3 `sleep` & `task_completed` — Sleep Release & Task Completion

- **`sleep` Request**:
  ```json
  { "ver": 1, "cmd": "sleep", "request_id": "r3", "params": { "duration_sec": 0 } }
  ```
  `duration_sec` is optional (`0` honors the device's configured schedule).
  - In `sleep_wakeup` / low-power mode: terminates `remote_cmd_listen_ms` early, returns `phase: "done", code: 200`, drains pending jobs and the MQTT outbox, and enters deep sleep;
  - In `always_online` / full-speed mode: rejects forced sleep with **`phase: "failed", code: 412`** (`"Sleep is only available in low-power mode"`) and stays online (clearing retain if applicable). Pure always-online devices with no sleep hardware may alternatively return `501`.
- **`task_completed` Request**:
  `{ "ver": 1, "cmd": "task_completed", "request_id": "r4" }`
  Signals that the current cloud interaction is finished: releases the pre-sleep window to sleep in low-power mode, remains online in full-speed mode, and replies `phase: "done", code: 200` in both cases.

### 7.4 `reboot` (Alias: `restart`) — Remote Reboot

- **Request**: `{ "ver": 1, "cmd": "reboot", "request_id": "r5", "params": { "delay_seconds": 2 } }` (`delay_seconds` optional, range `0–60`; devices may enforce a minimum drain delay such as `2 s` so the receipt is flushed).
- **Response**: `accepted` → `phase: "rebooting", code: 200`. The device drains sibling queued jobs, clears broker retain if needed (`RETAIN == 1` or `"retained": true`), and performs a clean system reset. Returns `code: 503` if an OTA flash is in progress.

### 7.5 `config_get` (Alias: `config_report`) — Read Configuration

- **Request**:
  ```json
  { "ver": 1, "cmd": "config_get", "request_id": "r6", "params": { "sections": ["mqtt_service", "power_mode_config"] } }
  ```
  - Omitting `sections` reads the full configuration;
  - Providing `sections` (JSON string array or comma-separated string) returns only the requested sections (useful for large configs or narrowband links).
- **Response**: `accepted` → `phase: "done", code: 200`.
  - Contains `config` (JSON object), `config_schema`, optional `export_version`, and `partial` (bool, `true` when filtered by `sections`).
  - To accommodate memory-constrained MCUs without duplicating large JSON buffers, devices may place these fields inside `data` or at the top level of the receipt (as NE302/NE301 do); **cloud parsers MUST support both `payload.config` and `payload.data.config`**.
  - For unknown section names, devices MAY return `501` or skip unknown entries and return matched sections (`partial: true`).

### 7.6 `config_set` (Alias: `config_update`) — Partial Configuration Update

- **Request**:
  ```json
  {
    "ver": 1,
    "cmd": "config_set",
    "request_id": "r7",
    "params": { "config": { "power_mode_config": { "current_mode": 1 } } }
  }
  ```
- **Merge Semantics**: Deep merge—only keys present in the request are updated; omitted keys retain their current values and are **never** reset to factory defaults.
- **Apply Semantics & Response**: `accepted` → `phase: "done", code: 200`, reporting how changes took effect (inside `data` and optionally mirrored at top level):
  - `applied_live` (string[]): modules reloaded live without reboot;
  - `reboot_required` (bool) & `reboot_reasons` (string[]): modules requiring a reboot to take effect;
  - `rebooting` (bool): whether the device is rebooting automatically (e.g., switching from deep-sleep fast-wake to full-speed mode requires clearing wakeup flags and performing a clean reset);
  - `deferred_to_next_wake` (bool): persisted to NVS in low-power mode to take effect on the next wake cold boot.

### 7.7 `ota_update` — Remote Firmware Upgrade

- **Request**:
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
  - `url` (**Required**): firmware download URL (HTTP or HTTPS);
  - `firmware_type` (optional, default `"app"`): must belong to the device's declared `ota_types` (unsupported → `501`);
  - `version` / `sha256` (optional): expected version and digest for pre-check or integrity verification.
- **Safety Gates & Lifecycle Requirements**:
  1. **Power Gate**: External power is permitted unconditionally; battery-powered devices below their safety threshold (e.g., `< 30%`) **MUST** reject OTA with `code: 412`.
  2. **Mutual Exclusion**: Mutually exclusive with local Web OTA; conflicts return `code: 503`.
  3. **Download Retries & Single-Slot Safety**: Transient pre-erase network errors may retry (e.g., up to 3 times), whereas non-2xx HTTP responses (`502`) and header/model/integrity errors (`422`) **MUST** fail immediately without retry. Single-slot partitions (such as AI models) MUST unload the running module prior to erasing flash and MUST NOT reload the erased partition on mid-stream failure.
  4. **Progress Reporting**: During `writing`, report `bytes`, `total`, and `percent` inside `data` (throttled by both percentage step and minimum interval, e.g., every 5%–10% and ≥ 1 s apart).
  5. **Reboot & Post-Boot Confirmation**:
     - After writing and verifying the image, persist a pending-confirmation record (`request_id`, `firmware_type`, `version`, and on A/B-slot platforms the target `expected_slot`) in NVS;
     - In always-online / config mode, publish `phase: "rebooting"`, drain queued jobs and clear retain if needed (`RETAIN == 1` or `"retained": true`), then reboot; on deep-sleep fast-wakes, report `phase: "done"` and apply on the next boot;
     - On the next MQTT connection after reboot, verify both the active boot slot (against `expected_slot` when recorded, catching same-version A/B rollbacks) and the actual running version against the expected version: publish `phase: "boot_confirmed", success: true, code: 200` (with `running_version` / `data.version`) on match, or `phase: "failed", success: false, code: 500` on rollback/mismatch, then drain the outbox before clearing the NVS marker.

---

## 8. Uplink Image & AI Data Format (Single-Shot, Chunked, and Metadata-Only)

Business captures (scheduled, PIR/IO, manual Web, or remote `capture` commands) are published as UTF-8 JSON to the **Report Topic** (`data_report_topic`, using `data_report_qos`, `retain=0`).

### 8.1 Mode Selection Rules

1. **Metadata + AI Only (`report_content = 1`)**: Publishes `metadata`, `device_info`, and `ai_result` with no image payload.
2. **Full Image Upload (`report_content = 0`, default)**:
   - **Chunked Mode**: Triggered when `chunk_enable == true` **and** raw image byte size `image_size >= chunk_threshold` (NE302 defaults: `chunk_enable = true`, `chunk_threshold = 1048576` B [1 MB, range `1 KB–2 MB`], `chunk_size = 102400` B [100 KB raw binary before Base64, range `1 KB–512 KB`]). A per-command `capture.params.chunk_size > 0` overrides the default chunk size on the direct path; the firmware also auto-clamps `chunk_size` to fit inside `tx_buf_size` after Base64 + JSON framing (`((tx_buf_size - 2048) / 4) * 3`).
   - **Single-Shot Mode**: Used whenever `chunk_enable == false` or `image_size < chunk_threshold`.

### 8.2 Single-Shot Image Upload (Non-Chunked)

One JSON message containing metadata, device snapshot, optional AI results, and a Base64 Data-URL image string (verified against live NE302 v4.3.3 output):

```json
{
  "metadata": {
    "image_id": "cam01_1798190698",
    "timestamp": 1798190698,
    "format": "jpeg",
    "width": 1280,
    "height": 720,
    "size": 78236,
    "quality": 60,
    "trigger_type": "web"
  },
  "device_info": {
    "device_name": "NE302-278C51",
    "mac_address": "44:9f:da:27:8c:51",
    "serial_number": "SN202500001",
    "hardware_version": "V1.1",
    "software_version": "4.3.3.6",
    "power_supply_type": "full-power",
    "battery_percent": 0,
    "communication_type": "wifi"
  },
  "ai_result": {
    "model_name": "YOLOv8 Nano Object Detection Model - COCO 80 Classes (Float32)",
    "model_version": "1.0.0",
    "inference_time_ms": 0,
    "confidence_threshold": 0.4,
    "nms_threshold": 0.5,
    "ai_result": {
      "type": 1,
      "detections": [
        { "index": 0, "class_name": "person", "confidence": 0.87, "x": 0.12, "y": 0.18, "width": 0.35, "height": 0.64 }
      ],
      "detection_count": 1,
      "poses": [],
      "pose_count": 0,
      "type_name": "object_detection"
    }
  },
  "image_data": "data:image/jpeg;base64,/9j/2wBDAA0JCgsKCA0LCgsOD...",
  "encoding": "base64"
}
```

| Field | Type | Description |
|---|---|---|
| `metadata` | object | Capture metadata (`image_id` e.g. `cam01_<ts>` or `cap_<ts>_<seq>`, `timestamp` in Unix seconds, `format`: `jpeg`/`png`/`bmp`/`raw`, `width`, `height`, `size` raw bytes, `quality`, `trigger_type`: `rtc`/`pir`/`web`/`remote`/`gpio`/`button`/`schedule`/`unknown`) |
| `device_info` | object | Optional cached runtime device snapshot (`device_name`, lowercase `mac_address`, `serial_number`, `hardware_version`, `software_version`, `power_supply_type` e.g. `full-power`/`low-power`, `battery_percent`, lowercase `communication_type` e.g. `wifi`/`halow`/`cellular`/`poe`) |
| `ai_result` | object \| `null` | AI inference summary + nested `ai_result` (`type`: `1`=object_detection, `2`=multi_pose_estimation, `3`=segmentation, `4`=classification, `5`=person_detection, `6`=single_pose_estimation, `7`=instance_segmentation, `8`=semantic_segmentation; `detections[]`, `poses[]`, `segments[]`); `null` when AI was disabled or produced no valid result. Bounding boxes (`x`, `y`, `width`, `height`) and keypoints (`x`, `y`) are normalized `[0.0, 1.0]` top-left coordinates |
| `image_data` | string | Base64-encoded image **with RFC 2397 Data-URL prefix** (`data:image/jpeg;base64,...`); parsers SHOULD accept both prefixed Data-URLs and bare Base64 |
| `encoding` | string | Fixed `"base64"` |

### 8.3 Chunked Image Upload (`image_chunked_header` + `image_chunk`)

Large images are transmitted as `1 + total_chunks` sequential messages on the same Report Topic, correlated by `image_id`:

**1. Header Packet (`type = "image_chunked_header"`)** — sent first, carries `metadata`, `device_info`, and `ai_result` once:

```json
{
  "type": "image_chunked_header",
  "image_id": "cam01_1798190768",
  "total_size": 73319,
  "total_chunks": 3,
  "chunk_size": 32768,
  "metadata": { "...same as §8.2..." },
  "device_info": { "...same as §8.2..." },
  "ai_result": null
}
```

**2. Data Chunk Packets (`type = "image_chunk"`)** — sent for `chunk_index = 0` through `total_chunks - 1`:

```json
{
  "type": "image_chunk",
  "image_id": "cam01_1798190768",
  "chunk_index": 0,
  "total_chunks": 3,
  "chunk_size": 32768,
  "data": "/9j/2wBDAA0JCgsKCA0LCgsODg0PEyAVExISEyccHhcgLikx...",
  "encoding": "base64"
}
```

| Field | Packet | Type | Description |
|---|---|---|---|
| `type` | Header / Chunk | string | `"image_chunked_header"` or `"image_chunk"` |
| `image_id` | Header / Chunk | string | Unique correlation ID shared across header and all chunks |
| `total_size` | Header | uint32 | Complete raw binary image size in bytes |
| `total_chunks` | Header / Chunk | uint32 | Total chunk count `ceil(total_size / chunk_size)` |
| `chunk_size` | Header / Chunk | uint32 | Header: nominal max raw bytes per chunk; Chunk: **actual raw bytes** carried in this chunk (smaller on the final chunk) |
| `chunk_index` | Chunk | uint32 | Zero-based chunk index (`0 .. total_chunks - 1`) |
| `data` | Chunk | string | **Raw Base64 of this chunk's binary slice (NO `data:...;base64,` prefix)** |
| `encoding` | Chunk | string | Fixed `"base64"` |

> **Cloud Reassembly Requirements**:
> - Decode each chunk's `data` from Base64 **independently** into raw bytes before concatenating in `chunk_index` order (`0 .. total_chunks - 1`) — **MUST NOT** concatenate Base64 strings before decoding, because intermediate chunks whose raw length is not divisible by 3 contain `=` padding.
> - Support out-of-order chunk arrival (e.g., chunk arriving slightly ahead of header) and expire incomplete sessions after a bounded timeout (e.g., 60 s) to prevent memory leaks.
> - Once all `total_chunks` are received, verify concatenated byte length matches `total_size` and persist alongside the header's `metadata`, `device_info`, and `ai_result`.

### 8.4 Metadata + AI Only Upload (`report_content = 1`)

Identical to §8.2 except `image_data` and `encoding` are omitted:

```json
{
  "metadata": { "...same as §8.2..." },
  "device_info": { "...same as §8.2..." },
  "ai_result": { "...or null..." }
}
```

---

## 9. Security & Reliability Recommendations

1. **Transport Encryption**: Public-internet deployments SHOULD enable MQTTS (TLS 1.2+) and HTTPS OTA downloads with certificate-chain validation; isolated private LANs may use plaintext MQTT / HTTP.
2. **Least-Privilege Broker ACLs**: Each device credential SHOULD only be permitted to subscribe to its own Control Topic, publish to its own Report Topic and (optional) State Topic, and publish empty `retain=1` payloads to its own Control Topic to clear consumed retained commands.
3. **Sensitive Configuration Protection**: `config_get` / `config_report` responses may include Wi-Fi passwords, MQTT credentials, admin passwords, or streaming keys. They MUST traverse trusted channels and MUST NOT be written in plaintext to public logs.
4. **Loop & Overwrite Prevention**: Devices MUST clear invalid, expired, duplicate, or rejected retained commands promptly. When using single-slot `retain` mode, clouds SHOULD prompt before overwriting an unfinished retained command (or prefer `queue+head_retain`).
5. **Pre-Sleep Outbox Drain**: Before powering down into deep sleep, devices SHOULD wait for pending QoS > 0 receipts, `boot_confirmed`, and retain-clear packets to drain from the MQTT outbox (bounded, e.g., 3 s) to prevent power-off packet loss.

---

## 10. Multi-Device Capability Profiles & Integration Reference

### 10.1 Typical Device Profiles

| Dimension | Hybrid Multi-Mode Vision (e.g., NE302 / NE301) | Pure Deep-Sleep Low-Power (e.g., NE101) | Always-Online (4G / PoE / Wi-Fi) |
|---|---|---|---|
| `connectivity` | Full-speed: `always_online`; Low-power: `sleep_wakeup` | Fixed `sleep_wakeup` | Fixed `always_online` |
| Presence (Birth/LWT) | Optional in full-speed (`presence_enable`, default off; `state` topic when on); always off on LP wakes | Off (0 extra state packets) | Recommended (1 Birth on connect + LWT) |
| `ota_types` | `["app","web","fsbl","wifi","ai"]` | `["app"]` | Declared per hardware layout |
| Config Sync | Full and `sections`-filtered (`ne301-full-v1`) | Section-based recommended | Full or section-based |
| OTA Power Gate | Reject `< 30%` on battery; allow on external power | Reject low battery; allow on external power | Exempt on mains; reject `< 30%` on battery |

### 10.2 Typical Integration Paths

| Integrator Profile | Recommended Stack | Effort |
|---|---|---|
| **Lightweight Tool / Script** | 2 topics (Control + Report) + single-slot `retain=1` + ignore `state` | Minimal (~10 min) |
| **Existing EMQX / Rule-Engine Platform** | 2 topics + broker `$SYS`/webhook presence + online `immediate` / offline `retain` or `after_uplink` | Low (0 extra device packets) |
| **Full Device Management Platform** | 3 topics (with `state`) + `auto` routing (`immediate` / `queue+head_retain` + TTL) + fused Birth/LWT presence | Moderate (full cross-device lifecycle ops) |

---

## 11. Revision History

| Version | Date | Summary |
|---|---|---|
| `v1.1` | 2026-12-25 | Added §8 Uplink Image & AI Data Format (single-shot, chunked `image_chunked_header` + `image_chunk`, metadata-only, and `ai_result` schema); documented `presence_enable` default-off gating, `caps` permission booleans (`remote_ota_enabled` / `presence_enabled`), and A/B `expected_slot` rollback verification. |
| `v1.0` | 2026-12-22 | Formal release of `CT-Remote/1`: unified envelopes, error codes, four dispatch strategies, deep-sleep zero-wait retain mechanism, optional Birth/LWT presence, capability discovery, and seven standard command groups. |
