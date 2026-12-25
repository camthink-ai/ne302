# CamThink Generic HTTP/HTTPS OTA Version Management Protocol Specification (CT-OTA/1)

> **English** | **中文**: [CT_OTA_PROTOCOL_cn.md](./CT_OTA_PROTOCOL_cn.md)

| Item | Details |
|---|---|
| **Protocol ID** | `CT-OTA/1` |
| **Document Version** | `v1.0` |
| **Status** | Release |
| **Release Date** | 2026-12-24 |
| **Transport** | HTTP/1.1 or HTTPS (TLS 1.2+), UTF-8 JSON; **independent of MQTT or persistent connections** |
| **Scope** | Firmware version check, upgrade/rollback decision, streaming download & verification, and status/progress reporting |
| **Target Devices** | Always-online terminals (Linux / SoC / Ethernet / Wi-Fi / Cellular) and low-power scheduled-wake terminals (battery MCU / sensor / vision devices) |
| **Audience** | Embedded firmware engineers, cloud OTA backend engineers, third-party system integrators |

> **Conventions**: The key words **MUST**, **MUST NOT**, **SHOULD**, and **MAY** in this document are to be interpreted as described in RFC 2119.  
> **Forward Compatibility**: Both devices and servers **MUST** ignore unknown JSON fields so optional extensions remain backward compatible within `ct-ota/1`.

---

## 1. Architecture & Design Principles

1. **Unified JSON Contract**: Both version check-in (`Check-In`) and status/progress reporting (`Report`) use `POST` with `Content-Type: application/json`, ensuring consistent parsing across languages, platforms, and device classes.
2. **Control-Plane / Data-Plane Separation**: Check-in exchanges only lightweight JSON (≤ 16 KB); firmware binaries are fetched via streaming `GET` from `packages[].url`, allowing binaries to be hosted on any CDN, object store (S3 / OSS / MinIO), or same-origin static server.
3. **Device-Agnostic Abstraction**: The protocol does not assume a specific MCU, OS, or partition layout. Every device self-declares its identity (`device`), installed inventory (`components`), and upgrade capabilities (`capabilities`).
4. **Tiered Progress & Closed-Loop Reporting**: Supports real-time percentage progress for multi-socket devices, stage-milestone reporting for single-TLS constrained MCUs, and fallback closed-loop sync via `last_ota` on the next check-in.
5. **Fleet Governance Built In**: Supports release channels, hardware/SKU filtering, canary rollout, instant pause/kill-switch, controlled downgrade/rollback, battery/power/network constraints, server-side rate limiting (`429` / `defer`), and anti-thundering-herd client jitter.

### Interaction Sequence

```mermaid
sequenceDiagram
    participant Dev as "Device"
    participant Srv as "OTA Management Server"
    participant CDN as "Firmware Store (Same-Origin or CDN)"

    Note over Dev: Scheduled wake (+ jitter) / Business-wake piggyback / Manual trigger
    Dev->>Dev: Power gate & local OTA mutual-exclusion check
    Dev->>Srv: POST <check_url> (application/json)<br/>[Auth / Device Info / Components / Capabilities / last_ota]
    alt No update (204 or 200 action="none")
        Srv-->>Dev: 204 No Content or action="none"
        Dev->>Dev: Mark schedule node handled; sleep if low-power
    else Rate-limited / deferred (429 or action="defer")
        Srv-->>Dev: action="defer", policy.next_check_sec=3600
        Dev->>Dev: Persist one-shot deferred deadline; sleep
    else Upgrade available (200 OK, action="upgrade")
        Srv-->>Dev: JSON Upgrade Manifest (constraints / policy / packages[])
        Dev->>Dev: Validate proto/model/constraints/version/blacklist
        opt policy.report_url set
            Dev->>Srv: POST <report_url> (phase="accepted")
        end
        loop Process eligible packages[] in safe order
            Dev->>CDN: GET <package.url> (follow <=5 3xx redirects; no HTTPS->HTTP downgrade)
            CDN-->>Dev: Streaming firmware binary
            opt policy.report_progress=true & device supports percent
                Dev->>Srv: POST <report_url> (phase="downloading", percent=20/40/60/80)
            end
            Dev->>Dev: Write storage + verify SHA-256 / signature
            opt policy.report_url set
                Dev->>Srv: POST <report_url> (phase="verifying" / "done" / "rebooting")
            end
        end
        Dev->>Dev: Persist pending-confirm state -> single reboot if required
        Note over Dev: New firmware boot self-check (auto-rollback if dual-slot capable)
        opt policy.report_url set
            Dev->>Srv: POST <report_url> (phase="boot_confirmed" / "rolled_back")
        end
        Note over Dev: If post-boot callback fails, next Check-In syncs via last_ota
    end
```

---

## 2. Authentication & Transport Security

### 2.1 HTTP Authentication Modes (Optional Secret)

Devices expose `auth_type` and an optional `secret`. All `POST` requests sent to the OTA management server (Check-In and Report) attach headers according to `auth_type`:

| `auth_type` | HTTP Request Header | Use Case |
|---|---|---|
| `"none"` (default) | *(none)* | Isolated intranet or public server |
| `"bearer"` | `Authorization: Bearer <secret>` | Standard API token / JWT / gateway auth (**recommended**) |
| `"basic"` | `Authorization: Basic <secret>` | HTTP Basic (`secret` = Base64-encoded `user:pass`) |
| `"custom"` | `Authorization: <secret>` | Raw custom header value (e.g., `ApiKey <key>`) |

> **Download Auth Isolation**: Firmware files are frequently hosted on object stores (S3 / OSS presigned URLs) or CDNs that reject unexpected `Authorization` headers with `400`/`403`. Each package entry therefore uses `auth_inherit` (default `false`) to control whether the Check-In `Authorization` header is forwarded when downloading `packages[].url`.

### 2.2 TLS & Package Integrity

1. **TLS Verification**: For `https://`, devices **SHOULD** verify the server certificate using their built-in trust store and **SHOULD** support an optional user-provisioned PEM CA certificate (e.g., ≤ 8 KB) for private enterprise CAs.
2. **Redirect Safety**: Devices **MUST** support HTTP `301 / 302 / 303 / 307 / 308` redirects (up to **5 hops**) and **MUST NOT** follow a downgrade redirect from `https://` to `http://`.
3. **Binary Verification**:
   - Devices **MUST** verify `packages[].sha256` when provided before committing an upgrade;
   - Devices using signed firmware containers or detached signatures (`sig_alg` + `signature`) **MUST** verify signatures prior to slot switch or activation.

---

## 3. Version Check-In Endpoint

- **Method & URL**: `POST <check_url>`
- **Headers**:
  - `Content-Type: application/json`
  - `User-Agent: CT-OTA/1.0 (<model>; <primary_ver>)`
  - `Authorization: ...` (when `auth_type != "none"` and `secret` is non-empty)

### 3.1 Request Payload (Device → Server)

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

#### Top-Level Request Fields

| Field | Type | Required | Description |
|---|---|---|---|
| `proto` | string | **Yes** | Fixed `"ct-ota/1"` |
| `req_id` | string | Recommended | Unique request correlation ID (≤ 64 B), echoed in response & progress reports |
| `trigger` | string | Recommended | Trigger source: `"scheduled"` (fixed time node) / `"piggyback"` (opportunistic on business wake) / `"manual"` (user triggered) |
| `device` | object | **Yes** | Device identity and runtime telemetry |
| `components` | object | **Yes** | Installed component inventory map keyed by component `type` |
| `capabilities` | object | Recommended | Supported component types, formats, limits, and reporting capability |
| `last_ota` | object | Optional | Terminal outcome of the most recent OTA attempt (closed-loop fallback when `report_url` is absent or failed) |

#### `device` Fields

| Field | Type | Required | Description |
|---|---|---|---|
| `device_id` | string | **Yes** | Globally unique stable device identifier (≤ 64 B; prefer SN / UUID / EUI, fallback MAC) |
| `model` | string | **Yes** | Product model identifier (≤ 32 B) |
| `hw_rev` | string | Recommended | Hardware board revision (≤ 32 B) |
| `variant` | string | Optional | Hardware / SKU variant (≤ 32 B, e.g. memory size or regional SKU) |
| `sn` / `mac` | string | Optional | Serial number and primary MAC address (omit if not applicable) |
| `channel` | string | Optional | Release channel (default `"stable"`, e.g. `"beta"`, `"canary"`) |
| `group` | string | Optional | Fleet/site/tenant grouping tag (≤ 32 B) |
| `connectivity` | string | Optional | `"always_online"` or `"sleep_wakeup"` |
| `power` | string | Optional | `"external"` / `"battery"` / `"unknown"` |
| `battery_pct` | int | Optional | Battery level `0..100` (omit or `-1` when external or unavailable) |
| `net_type` | string | Optional | Active transport: `"ethernet"` / `"wifi"` / `"cellular"` / `"subghz"` / `"other"` |
| `uptime_s` | uint64 | Optional | Seconds since boot |
| `time_synced` | bool | Optional | Whether local wall-clock time is synchronized |

#### `components.<type>` Fields

| Field | Type | Required | Description |
|---|---|---|---|
| `version` | string | **Yes** | Currently installed version string (≤ 32 B) |
| `sha256` | string | Optional | 64-char lowercase hex SHA-256 digest of installed content (enables `hash` comparison) |
| `slot` | string | Optional | Active slot identifier (e.g. `"A"` / `"B"`) |

> **Recommended Component Vocabulary (non-exhaustive)**: `app`, `bootloader` / `fsbl`, `os`, `web`, `wifi` / `ble` / `modem` / `radio`, `ai`, `mcu`, `bundle`.

#### `capabilities` Fields

| Field | Type | Description |
|---|---|---|
| `types` | string[] | Supported component `type` values; unknown types in a manifest are skipped with `501` |
| `formats` | string[] | Accepted container formats (e.g. `["raw"]`, `["otau"]`, `["swu"]`, `["tar.gz"]`) |
| `version_schemes` | string[] | Supported version comparison schemes (`numeric` / `semver` / `hash`) |
| `sig_algs` | string[] | Supported signature algorithms (`embedded`, `ed25519`, `ecdsa-p256`, etc.) |
| `max_pkg_bytes` | uint64 | Maximum single-package size in bytes |
| `rollback_capable` | bool | Whether automatic boot-failure rollback is supported |
| `resume_supported` | bool | Whether HTTP `Range` download resume is supported |
| `progress_report` | string | `"none"` \| `"milestones"` (stage transitions only; single-TLS MCU friendly) \| `"percent"` (mid-download percentage callbacks) |

---

### 3.2 HTTP Status Codes & Response Payload (Server → Device)

| Status | Meaning | Device Behavior |
|---|---|---|
| `200 OK` | JSON decision payload (recommended cap **16 KB**) | Execute according to `action` |
| `204 No Content` | Up to date (minimal empty response) | Mark scheduled node handled; return to sleep if low-power |
| `401 / 403` | Authentication failed or device blocked | Log error; wait for next scheduled node (**MUST NOT** tight-retry) |
| `429 Too Many Requests` | Server rate limit | Defer by `Retry-After` seconds (or default 1800s) |
| `5xx` / Timeout | Transient server or network error | Log error; wait for next scheduled node (never block sleep) |

#### Response Example A: No Update / Kill-Switch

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

#### Response Example B: Deferred Retry (Rate Limiting / Maintenance Window)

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

#### Response Example C: Upgrade Plan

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

#### Response Field Reference

**Top-level**:
- `proto` (**required**): fixed `"ct-ota/1"`; mismatch **MUST** be rejected.
- `req_id` (recommended): echoed from request.
- `action` (**required**): `"none"` | `"upgrade"` | `"defer"`.
- `release_id` (required for `upgrade`): unique release/batch ID (≤ 64 B).
- `model` / `hw_rev` / `variant` (optional string or string[]): secondary anti-misflash guard; when present, **MUST** match the device.
- `server_time` (int64 Unix seconds): required when `constraints.not_before` or `constraints.expires_at` is specified.
- `constraints` / `policy` / `packages[]`: see below.

**`constraints`**:
- `min_battery_pct` (int, default `50`): minimum battery percentage; effective gate is `max(local, server)`. Exempt when `power == "external"`.
- `power_only` (bool, default `false`): if `true`, only `power == "external"` devices may upgrade.
- `not_before` / `expires_at` (int64, default `0`): valid Unix time window; evaluated against synced device clock or `server_time`.
- `allowed_net` (string[], default all): permitted `net_type` values for downloading binaries.
- `max_retries` (int, default `3`): maximum consecutive failures before blacklisting `(release_id, type, version)`.

**`policy`**:
- `next_check_sec` (uint32, default `0`): one-shot deferred check interval in seconds (`0` = keep local schedule). Devices **MUST** enforce a safe minimum floor (e.g., ≥ 60–300 s) so misconfiguration cannot drain battery. When active, a deferred deadline **MUST** survive unrelated intermediate wakes (e.g., sensor/capture wakes) and **MUST NOT** be bypassed early by piggyback checks.
- `jitter_sec` (uint32): optional override for anti-thundering-herd jitter window.
- `report_url` (string): optional callback endpoint for progress & terminal reports.
- `report_progress` (bool, default `false`): whether server requests mid-transfer percentage updates.
- `progress_step_pct` (uint8, default `20`, recommended `5..50`): minimum percentage step between mid-transfer reports.
- `progress_min_interval_sec` (uint16, default `3`): minimum interval in seconds between mid-transfer reports.

**`packages[]`**:
- `type` (**required**): target component type.
- `version` (**required**): target version string (≤ 32 B).
- `version_scheme` (optional, default `"numeric"`): `"numeric"` | `"semver"` | `"hash"`.
- `format` (optional): package container format; unsupported format → reject (`422`).
- `mode` (optional, default `"full"`): `"full"` | `"delta"` (with `base_version` / `base_sha256`).
- `url` (**required**): download URL (`GET`), absolute `http(s)://` or relative to `check_url` directory.
- `size` (uint64, recommended): expected byte size for storage pre-check, `Content-Length` validation, and progress percent calculation.
- `sha256` (strongly recommended): 64-char lowercase hex SHA-256 of the entire downloaded file.
- `sig_alg` / `signature` (optional): detached signature algorithm and encoded signature.
- `min_version` / `max_version` (optional): eligible current version range for staged multi-hop upgrades.
- `allow_downgrade` (bool, default `false`): `false` requires `target > current`; `true` allows `target != current` (identical version is always skipped).
- `reboot` (optional bool): whether a reboot is required after writing; omitted = device default for `type`.
- `auth_inherit` (bool, default `false`): whether to forward Check-In `Authorization` header to `url`.
- `notes` (optional string): release notes (display/audit only).

---

## 4. Progress & Terminal Status Reporting (`Report`)

When `policy.report_url` is present, devices send **`POST <report_url>`** (`Content-Type: application/json`, using the configured `Authorization` header).

### 4.1 Report Payload (Device → Server)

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

### 4.2 Lifecycle Phases

| `phase` | Kind | Meaning |
|---|---|---|
| `accepted` | Milestone | Manifest passed all gates; starting upgrade batch |
| `downloading` | Progress / Milestone | Fetching firmware (`percent`, `bytes_done`, `bytes_total`) |
| `writing` | Progress / Milestone | Writing/installing firmware (streaming devices may report under `downloading` or `writing`) |
| `verifying` | Milestone | Verifying checksum and/or signature |
| `rebooting` | Milestone | Verified & slot switched; reboot imminent (`percent: 100`) |
| `done` | Terminal (OK) | Non-reboot component applied cleanly (`percent: 100`) |
| `boot_confirmed` | Terminal (OK) | Post-reboot self-check passed & slot committed (`percent: 100`) |
| `rolled_back` | Terminal (Fail) | Post-reboot self-check failed; rolled back to previous slot (`code: 409`) |
| `skipped` | Terminal (Skip) | Precondition not satisfied (`code: 412`) or unsupported component `type`/`mode` (`code: 501`) |
| `failed` | Terminal (Fail) | Download, verification, or write failure |

### 4.3 Throttling, Single-TLS & Non-Fatal Rules

1. **Dual-Condition Throttling**: Mid-transfer progress POSTs **MUST** satisfy both `(percent - last_pct >= progress_step_pct)` and `(elapsed_sec >= progress_min_interval_sec)`. Phase transitions (`accepted`, `verifying`, `rebooting`, and terminal phases) bypass throttling.
2. **Constrained Single-TLS Devices (`capabilities.progress_report == "milestones"`)**: Devices unable to open a second concurrent TLS connection during HTTPS download report stage milestones (`accepted` → download & verify → `rebooting`/`done`/`failed` → `boot_confirmed`/`rolled_back`) without mid-download percentage POSTs.
3. **Non-Fatal Guarantee (MUST)**: Any failure, timeout, or non-2xx response from `report_url` **MUST NOT** abort an active firmware download or flash write. Terminal outcomes **SHOULD** be persisted locally and synced on the next Check-In via `last_ota`; servers **SHOULD** deduplicate by `(device_id, release_id, type, phase)`.

### 4.4 Semantic Result Codes (`code`)

| `code` | Meaning |
|---|---|
| `200` | Success / in progress |
| `400` | Malformed manifest or missing required fields |
| `401` | Authentication failure |
| `409` | Boot self-check failed; automatic rollback triggered |
| `412` | Precondition failed (battery, power, network, time window, version range, or blacklisted) |
| `422` | Package validation failed (format, model/type mismatch, size, SHA-256, or signature) |
| `500` | Internal device error (OOM, storage/flash write failure) |
| `501` | Unsupported component `type` or `mode` |
| `502` | Firmware download failed (DNS/TLS/HTTP non-2xx/truncated stream) |
| `503` | Device busy (mutually exclusive local or remote OTA already in progress) |

---

## 5. Version Comparison, Ordering & Anti-Loop State Machine

### 5.1 Version Comparison

- **`numeric`** (default): Strip optional leading `v`/`V` and trailing `-`/`_` suffix; parse up to 4 dot-separated unsigned integers `(major, minor, patch, build)` right-padded with `0`; compare numerically left-to-right.
- **`semver`**: Standard SemVer 2.0.0 ordering (pre-release < release).
- **`hash`**: Case-insensitive equality check against installed component `sha256`; mismatch triggers update.

### 5.2 Multi-Package Execution Order

1. Devices **SHOULD** install non-rebooting auxiliary components first, then bootloader, then primary application (or follow `packages[]` order if no device-specific topology applies).
2. When any package has `reboot: true`, all eligible packages in the batch are written and verified before performing **one unified reboot**.
3. If an earlier critical package fails, abort remaining packages in the batch and report `failed`.

### 5.3 State Machine & Persistent Anti-Loop Blacklist

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Checking: "Scheduled node / Piggyback / Manual"
    Checking --> Idle: "204 / action=none / defer / gate failed"
    Checking --> Downloading: "Eligible package & not blacklisted"
    Downloading --> Verifying: "Stream transfer & write complete"
    Downloading --> Failed: "Network / HTTP / write error"
    Verifying --> Rebooting: "Verified & reboot required (save pending)"
    Verifying --> Done: "Verified & no reboot needed"
    Verifying --> Failed: "SHA256 / signature / header mismatch"
    Rebooting --> BootCheck: "Reboot to new slot"
    BootCheck --> Confirmed: "Self-check passed (commit slot)"
    BootCheck --> RolledBack: "Self-check failed (auto rollback)"
    RolledBack --> Blacklisted: "Blacklist immediately on rollback"
    Failed --> Blacklisted: "Consecutive failures >= max_retries"
    Done --> Idle: "Report done"
    Confirmed --> Idle: "Report boot_confirmed"
    Blacklisted --> Idle: "Report rolled_back / failed"
```

- **Post-Reboot Verification**: On dual-slot (A/B) platforms, devices **SHOULD** persist the expected boot slot (`expected_slot`) alongside `(release_id, type, version)` before rebooting and verify **both** the booted slot and the running component version on the next boot. Checking the active slot catches hardware/bootloader rollbacks even when a faulty image carries the same binary header version string as the previously running slot.
- **Persistent Anti-Loop Blacklist**: Devices **MUST** persist per-component failure/rollback records keyed by the string tuple `(release_id, type, version)` (not package hash):
  - Consecutive download/verify/write failures reaching `constraints.max_retries` (default `3`) → blacklist that exact `(release_id, type, version)`;
  - Post-reboot automatic rollback (`rolled_back`) → **blacklist immediately on first occurrence** to prevent battery-draining download→reboot→rollback loops;
  - On subsequent `scheduled` or `piggyback` checks, a matching blacklisted `(release_id, type, version)` **MUST** be skipped and reported as `phase: "skipped", code: 412`;
  - Any different `version` or `release_id` does not match the blacklist entry and proceeds normally; an explicit `manual` trigger (`trigger: "manual"`) clears the component's blacklist entry before evaluating the manifest.

---

## 6. Device-Side Scheduled Sync Configuration (Recommended Model)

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

1. **Fixed Time-of-Day Schedule (`time_nodes[]` + `weekdays[]`)**: Up to N daily wall-clock time points (`0..86399` seconds since local midnight, e.g. `10800` = `03:00`), each paired with a weekday filter (`0` = every day, `1..7` = Mon..Sun). Fixed daily anchors never drift over months of operation.
2. **Anti-Thundering-Herd Jitter (`jitter_sec`)**: Default `900s` (15 min). Deterministic per-device offset `hash(device_id) % jitter_sec` spreads fleet check-ins smoothly across the window.
3. **Opportunistic Piggyback (`piggyback_window_sec`)**: Default `600s` (10 min). When a low-power device is already online for regular business traffic within `piggyback_window_sec` of its next scheduled OTA node (and no server `defer` deadline is active), it performs the check immediately and marks that node handled, eliminating an extra wake cycle.
4. **Minimal Pure-Check Wake**: A low-power wake triggered solely for OTA check **SHOULD** skip unrelated peripheral initialization and return to sleep within seconds on `204` / `action="none"`.
5. **Manual Trigger**: Devices **SHOULD** support on-demand manual check (`trigger: "manual"`), bypassing `jitter_sec` and blacklist suppression.

---

## 7. Server-Side Version Management & Governance Model (Reference)

```mermaid
erDiagram
    PRODUCT_MODEL ||--o{ FIRMWARE_PACKAGE : "owns"
    FIRMWARE_PACKAGE ||--o{ RELEASE_POLICY : "referenced by"
    DEVICE_INVENTORY ||--o{ OTA_AUDIT_LOG : "reports"
    RELEASE_POLICY ||--o{ OTA_AUDIT_LOG : "tracks"

    PRODUCT_MODEL {
        string model PK "Product model"
        string hw_revs "Supported HW revisions"
        string variants "Supported SKU variants"
    }
    FIRMWARE_PACKAGE {
        string id PK
        string model FK
        string type "Component type"
        string version "Target version"
        string format "Package format"
        string url "CDN/OSS download URL"
        string sha256
        int size
    }
    RELEASE_POLICY {
        string release_id PK
        string model FK
        string channel "stable/beta/canary"
        string target_rule "all / device_id list / group / percent"
        string status "active / paused / rollback"
        json constraints_json
        json policy_json
        json packages_json
    }
    DEVICE_INVENTORY {
        string device_id PK "Global unique ID"
        string model
        string hw_rev
        string variant
        json components_json "Auto-refreshed on Check-In"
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

| Governance Scenario | Server Action |
|---|---|
| **Automatic Fleet Discovery** | Upsert `DEVICE_INVENTORY` on every Check-In with model, HW rev, SKU variant, all component versions, power state, and last seen time |
| **Canary / Staged Rollout** | Match `device_id` whitelist, `group`, or `hash(device_id + release_id) % 100 < ratio` → return `upgrade`; others receive `204` |
| **Instant Kill-Switch** | Switch policy status to `paused` → all subsequent check-ins immediately receive `204` or `action="none"` |
| **Controlled Emergency Rollback** | Issue a new `release_id` targeting the known-good older version with `allow_downgrade: true` (optionally scoped via `min_version`) |
| **Bandwidth & Battery Guardrails** | Enforce `constraints.allowed_net: ["ethernet","wifi"]`, `power_only: true`, or higher `min_battery_pct` |
| **Live Progress vs Power Saving** | Set `policy.report_progress: true` for mains/monitored fleets; `false` for battery fleets |
| **Load Shedding** | Return `429` or `action="defer"` with `policy.next_check_sec` and increased `policy.jitter_sec` |
