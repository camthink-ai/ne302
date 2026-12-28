# BLE Provisioning Server (CT-Prov/1)

The NE302 takes its communication configuration over Bluetooth with the
CT-Prov/1 protocol: a GATT server that an app such as NeoLinker drives to set
Wi-Fi, cellular, HaLow, Ethernet, MQTT and webhook parameters. This page is
the firmware-side reference: how the server is opened, what a client can do,
where it differs from the protocol documents, and how it is tested.

The protocol itself is specified in the NeoLinker repository
(`docs/ct-prov-protocol.md` and `docs/ct-config-schema.md`).

**Verification status.** The host tests below pass, and the firmware builds
with every network interface enabled and once more with cellular, HaLow and
Ethernet switched off. An end-to-end pass with NeoLinker on hardware is still
open at the time of writing.

## Source layout

| File | Responsibility |
|------|----------------|
| `Custom/Services/BleProv/ct_prov_codec.c` | Fragment layer (protocol section 5): assembler and slicer for the 5-byte fragment header |
| `Custom/Services/BleProv/ct_prov_dispatch.c` | Envelope layer (sections 6–12): JSON in, response or `protocol.error` out |
| `Custom/Services/BleProv/ble_prov_config.c` | The operations: device.info, capabilities, scan, config.set / config.get, validation and persistence |
| `Custom/Services/BleProv/ble_prov_service.c` | Worker thread, provisioning window, apply thread, bonds, `bleprov` command |
| `Custom/Hal/Network/sl_rsi_ble/sl_rsi_ble_ctprov.c` | GATT profile, Advertising Data, Scan Response and META builders |
| `Custom/Hal/Network/sl_rsi_ble/sl_rsi_ble_gatt.c` | GATT server on the WiseConnect SDK: permissions, pairing, encryption, indications |
| `Custom/Services/BleProv/host_tests/` | Host unit tests |

## Opening the provisioning window

The BLE provisioning window is synchronized with the Wi-Fi AP lifecycle:

- **Boot / 2 s long-press wake:** Whenever the Wi-Fi AP comes up (normal boot
  or 2-second button long-press wakeup from low-power sleep; skipped on
  fast-capture wakes where AP is not started), BLE advertising starts
  automatically alongside the AP. The status LED follows the AP state (solid on
  while AP/BLE are active, 1 Hz slow blink when off).
- **2 s long press while running:** Wakes both the Wi-Fi AP and BLE together if
  they have slept, or refreshes the shared idle timer and keeps both open if
  already active. (`bleprov on` and `bleprov off` remain available from the
  debug command line for manual control.)
- **Close / timeout:** Follows `ap_sleep_time` (`0` = never close; `600` /
  `1200` / `1800` s idle timeout) — when the AP idle timer expires, both AP and
  BLE shut down together; switching `ap_sleep_time` from non-zero to `0` wakes
  both back up. In low-power configuration mode, both stay open until the 90 s
  idle sleep triggers.
- **Activity & disconnects:** BLE advertising alone does not reset the AP/sleep
  timer; a BLE client connection or request refreshes it, mirroring AP client /
  HTTP activity. A silent link is dropped after **5 minutes** and returns to
  advertising without closing the window. After any disconnect (including after
  `config.set` / `session.close`), advertising resumes as long as the AP stays
  open.

`bleprov status` prints the window, desired sync flag, state, link and how many
bonds are stored.

## What a client can do

| Characteristic | Property | Access |
|----------------|----------|--------|
| C2D `7B1E0002-…` | Write | encrypted link only |
| D2C `7B1E0003-…` | Indicate | encrypted link only |
| META `7B1E0004-…` | Read | open: version, flags and name can be read before pairing |

The D2C Client Characteristic Configuration descriptor is open as well, so a
client can subscribe before it pairs. Everything that changes the device
needs an encrypted link.

Operations: `device.info.get`, `communication.capabilities.get`,
`communication.scan`, `config.set`, `config.get` and `session.close`. After
the `session.close` answer the device drops the link. The capabilities answer
is `communication.capabilities.result`; every other answer is
`<operation>.result`.

The network sections follow the modules the unit has, not what the build was
compiled with: the communication service reports a network as available once
the module for it is up (`communication_get_available_modules()`), and a
network without its module is not declared. The same decides what `config.set`
takes: a section the capabilities do not list answers
`SECTION_NOT_SUPPORTED`, and `comm.type` takes only networks the unit has.
The `comm` section is declared only when two or more networks are available;
with a single network there is nothing to choose.

A module counts as present once its start-up has finished, which can take
a while after boot; the service waits at most 30 seconds before it decides
which network to connect. The capabilities are worked out for every request:
one before a module is up does not list it, a later one does. A client that
reads them once per connection will not offer that module in the session.

A request is parsed only when it nests at most eight levels deep; a deeper one
is answered with a `protocol.error` (`INVALID_MESSAGE`). The protocol needs
three levels and the golden envelopes stay at five.

## Behaviour worth knowing

**`config.set` validates first and stores second.** Nothing is written when
any section of the request is invalid. The answer reports the stored sections
and whether they apply immediately or at the next network bring-up. The device
brings them up on a thread of its own, after it answered; until that is done,
`config.set` and `communication.scan` answer `BUSY`. What was stored holds the
passwords of the request and is forgotten once it has been applied.

**`communication.scan` is a synchronous sweep** of about 10 seconds during
which the device's own access point and station links are paused. A page holds
24 networks, strongest first, one entry per SSID, hidden networks left out.
The cursor continues the snapshot of the current connection only.

**The device name is `NE302-` plus six hex digits** (advertising `model_code = 0x05`). A name stored on the
device is advertised only when it already has that form; otherwise the name is
derived from the last six hex digits of the device MAC. Advertisement, Scan
Response, META and `device.info` all carry the same name.

**A factory reset stops the server first** (and waits for both the service
worker and any in-flight config apply to finish) before restoring
`json_config_mgr` (which also owns Ethernet/PoE settings) and purging any
legacy private NVS key. The pairing keys are kept (see below).

## Pairing

Pairing is Just Works with bonding. The legacy pairing method is deliberate:
with an LE Secure Connections bond, Windows 11 did not encrypt a reconnect by
itself (Wi-Fi chip firmware 2.17.6). Up to four clients are remembered in
NVS; when a fifth pairs, the oldest bond is dropped.

After a first successful pairing the device drops the link once, five seconds
later. The link that carried the pairing is encrypted with the short-term key,
which the device does not accept for its protected attributes, and Windows
keeps using that link; the client's next connection encrypts from the stored
key instead.

`bleprov forget` deletes every stored bond. The clients keep their side of the
pairing, so each of them has to remove it (on Windows: Settings → Bluetooth
and devices) before it can connect again.

## Limits

| Item | Value |
|------|-------|
| Logical packet (one request or answer) | 4096 bytes |
| Nesting depth of a request | 8 levels |
| One attribute value | 240 bytes |
| Reassembly timeout | 3 seconds, checked every 2 seconds |
| Queued events (HAL / service) | 20 |
| Scan page / snapshot | up to 24 networks (3500 B budget) / 64 networks |
| Stored bonds | 4 |
| Window lifetime | Synced with Wi-Fi AP (`ap_sleep_time`: 0 / 600 / 1200 / 1800 s) |

## Differences from the protocol documents

The documents and the golden vectors of the NeoLinker repository are the
reference. The server differs in these points:

1. **`BUSY` while the stored configuration is being applied.** The state
   machine (section 14) lets the device accept the next `config.set` as soon
   as the write finished; here the apply runs right after the answer.
2. **`device.info.get.result`.** The documents write `device.info.result`;
   this server, like the NE101 and EK410 firmware, answers
   `device.info.get.result`, which the NeoLinker client requires.
3. **Text fields end one byte under the schema limits** where they are copied
   into the fixed buffers of a service configuration: `mqtt.host`,
   `client_id`, `username`, `password`, `topic`, `webhook.url` and
   `webhook.secret`. Three fields are shorter because their buffers belong
   to other services: `wifi.ssid` takes 31 bytes (schema: 32), `cellular.apn`
   takes 31 bytes (schema: 64) and `halow.ssid` takes 31 (schema: 32).
4. **`mqtt.tls` needs a CA certificate** on the device (uploaded on the web
   UI); without one the request is refused with `INVALID_ARGUMENT`.
5. **`cellular.apn` may be omitted.**
6. **`config.get` leaves password-type fields out** instead of masking them.
7. **Ethernet declares static IP fields** (`ip_mode`, `ip`, `gateway`,
   `netmask`), where the schema lists none; `webhook.header` is not declared.
8. **A storage failure does not roll back** sections that were already
   written. Validation failures never write anything.
9. **A factory reset keeps the pairing keys**, so a host that still holds its
   bond reconnects without pairing again.

## Host tests

```bash
make test-host          # or: Custom/Services/BleProv/host_tests/run.sh
COVERAGE=1 make test-host
```

The script builds the fragment, envelope, GATT and config sources with the
host compiler and the address and undefined-behavior sanitizers, and runs
five executables. The fragment and envelope suites are driven by the golden
vectors of the NeoLinker repository; `ct_prov_vectors.h` is generated there
with `dart run bin/export_c.dart` and committed here. The config layer runs
twice, once per build profile: every network interface enabled, and a
Wi-Fi-only build.

The stub headers in `host_tests/stub/` replace the device headers for the
config layer. Their buffer sizes and enum values are copies; keep them in step
when the real headers change.
