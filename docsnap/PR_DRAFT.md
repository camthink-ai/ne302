# Frozen upstream PR draft (HOLD — do not submit until A review + Harry authorization)

Target: `camthink-ai/ne302` `main` ← head: `harryhua-ai:feat/ne302-docsnap-neomind`

---

**Title:** `feat(docsnap): document-triggered capture with blink-on-send upload (NE302)`

**Body:**

## Summary

Adds the Docsnap product flow on NE302: the on-device DocPresence detector
(FP32, deployed model slot) triggers a 1280x720 capture when a paper
document or shipping label appears; the JPEG is uploaded over the existing
MQTT report pipeline; the fill-light blinks once per **successfully
published** photo (product decision, Harry 2026-11-24: blink on send, do not
wait for a NeoMind ack). Removing the document re-arms the flow.

## What is included

- **Trigger source**: single-shot DocPresence FP32 detection wired into the
  docsnap service via the AI node callback (existing pp_doc_presence chain,
  exposure normalization kept — required for live detection).
- **docsnap_service**: ARMED/PLACED state machine, placement latch (one
  capture per placement, failed captures retry on next detection), 4-slot
  inflight table, absent×3 re-arm, reboot recovery seeded from the upload
  coordinator (ai_doc records only, filtered-then-limited, 32-record cap).
- **Blink-on-send semantics**: `capture_request` is fast-fail, so OK means
  the publish path ran; the LED blinks immediately (soft PWM 20%/250ms,
  brightness saved/restored, no NVS writes). `photo_ack` no longer blinks —
  it only reclaims the inflight slot and dedupes.
- **Reliable upload**: photos go through the persistent upload coordinator
  (PENDING→SENT, retries, offline backlog). Publish QoS for photo/metadata
  paths is **floored at 1** in all three publish paths (single-image,
  metadata-only, chunked header and chunks), and the confirmation side
  (`wait_for_event`, `get_acked_msg_id`) no longer fakes success when
  `data_report_qos` reads 0 — records cannot be marked SENT without a real
  PUBACK.
- **Upload-failure semantics (three-state outcome)**: `enqueue_capture`
  reports the caller-facing outcome through the coordinator chain —
  PUBLISHED (the photo's MQTT publish call returned success), PENDING
  (persisted, publish failed/unconfirmed → kept and retransmitted, latch
  opens so the same placement is never re-captured, LED does **not**
  blink), LOST (not persisted and not published → nothing survives, next
  detection retries). The outcome travels verbatim in
  `system_capture_response_t.upload_outcome` and docsnap switches on it
  directly.
- **Blink on publish success (A final product ruling, rev H)**: the LED
  blinks once when the current photo's MQTT publish API returns success —
  no broker PUBACK wait and no NeoMind ACK wait (a PUBACK is no longer a
  condition for blinking). Declared limitation: the normal persisted path
  still synchronously waits up to a 300 ms confirmation window before the
  blink executes, and the direct-publish paths keep their original longer
  waits; a slow or lost PUBACK only affects the coordinator's internal
  SENT bookkeeping and retransmit cadence. Reliable upload, anti-duplicate-capture and blinking are
  three decoupled responsibilities; background retransmits never blink.
- **MQTT robustness (347–351 lineage)**: `ms_network_t` magic guard
  (mitigation for an out-of-bounds writer that corrupted slab-pool lock
  fields; *mitigation only — see limitations*), cooperative MQTT stop with
  thread-object reclaim, deinit-order fix, `mqtt_image_seq` persistent
  monotonic image-id counter with fail-closed NVS semantics.
- **pp sources**: `pp_od_dcnn_uf.c` / `pp_text_trigger.c` committed — they
  are required by the pp entry table at link time (inert at runtime with the
  production model slot).

## Verification (device evidence, serial + broker logs)

- 350 soak: **6 days uptime, 397 captures / 397 blinks / 0 inflight jams /
  0 guard events**, one MQTT drop auto-recovered in 10s, one JPEG failure
  correctly retried without blink, 31-record offline backlog auto-retransmit
  31/31.
- QoS persistence: `data_report_qos=1` survives clean restart, power cycle
  and dual-slot flash; 45 PUBACKs observed on the wire.
- End-to-end with real NeoMind: photos received on the NeoMind broker and
  confirmed in its UI (1280×720 JPEG, q60).
- Reproducibility: rebuilding 350 from `b70c68f4` + branch worktree state
  reproduces the deployed package with only 464 differing bytes
  (build timestamps, packer signature consequences, 1 byte in an IRQ
  vector) — source↔artifact correspondence verified.
- Host test suites (355): docsnap T1–T16b (three-state consumption:
  upload-failure latch without blink, camera-failure retry, lost-outcome
  latch) and coordinator T18–T28 — the **real `upload_coordinator.c`**
  compiled and driven on the host (no mocked return values): publish
  success + PUBACK never arriving → outcome PUBLISHED with a <2 s return
  and the record kept PENDING; the unconfirmed record later delivered SENT
  by a real `do_flush_pass()` (reliable upload fully independent of the
  blink); bounded flush exit with only foreign acks, unconfirmed photos
  retained; direct-publish paths mapping PUBLISHED/LOST both ways.

## Known limitations

- **Legacy-ack misconfirmation (inherited from the pre-existing
  confirm mechanism, observed once during on-device acceptance)**: the
  record confirm accepts any PUBLISHED event within the confirm window,
  so an event belonging to an older publish can mark a record SENT
  early. PUBACK is NOT a condition for blinking and this does not affect
  the blink semantics; reliability of the transport is not claimed to be
  fully verified, and the acceptance should not be read as "zero lost
  photos". Kept at 350 parity per the final product ruling.
- **Confirmation-window delay**: the normal persisted path still waits
  synchronously up to 300 ms (the confirm window) before the blink
  executes; direct-publish paths keep their original longer waits
  (declared delivery limitation, not scheduled for rework).
- Capture resolution is the live pipe1 value (**1280×720**) — accepted as
  the official delivery spec (Harry 2026-11-30); the 4MP (2688×1520) path
  is deferred to a separate follow-up item.
- The memory guard validates only the handle magic; lock-field corruption
  with intact magic can still fault (root writer not identified; guarded
  operation has 6 clean days).
- SENT photos are not re-blinked; coordinator retransmits do not blink.
- Detection model is placement-sensitive (chaotic decision surface);
  deployment baseline 4/6, 4/10 @ 0.30.
- **Threshold control alias (by design)**: DocPresence emits a single box,
  so its NMS setting intentionally aliases the presence confidence
  threshold (keeps the web UI slider meaningful). The pipeline applies
  the confidence setting first and the NMS setting second, so the NMS
  value is the effective document threshold at runtime; changing either
  slider changes capture eligibility. Decoupling the two would silently
  reactivate the persisted confidence value instead - kept as one
  control.

## Deployment and on-device acceptance

SWD dual-slot flashing (APP1=0x70100000, APP2=0x70500000) with OTA-table
erase for self-heal rebuild; `docsnap/ACCEPTANCE.md` §0 runbook. Host test
suites (`docsnap/test_docsnap_host.c` T1–T16b incl. the T14 never-jam
regression, `docsnap/test_coord_outcome_host.c` T18–T28 over the real
`upload_coordinator.c`) pass.

App 4.3.1.355 was flashed to the reference device (dual slot + OTA-table
self-heal, readback SHA identical to the built package on all three
copies) and passed the final four-item on-device acceptance
(`docsnap/ACCEPTANCE_355.md`): normal placement (capture → publish →
one blink → upload SENT), publish success with a broker that never
returns PUBACK (blink still fires — verified with a no-PUBACK test
broker), network outage (photo kept PENDING without blink or duplicate
capture, auto-retransmit after recovery), and repeated place/remove
cycles without jam.

**Version**: 4.3.1.357 (production `aac5422d` — blink restored to
publish-success semantics, per-message-PUBACK machinery removed per the
final product ruling; tests `151ec0ce`; docs `32523f7d`/`3ab7c2ba`/`5be7d60c`;
plus the upstream-review fix commits at the branch tip — docsnap now holds
its own hub subscription so the inference pipeline keeps running on a
headless unit (telemetry disabled is the default and the hub otherwise
stops the pipeline at zero subscribers, silently starving docsnap of
detection callbacks); coordinator retransmit scheduling after a
quick-confirm timeout, fill-light on/off restore after the hint blink,
cooperative worker reclaim on stop, per-detection upload-eligibility
re-check, threshold-alias documentation and host-suite compile fixes).

**Deployment status**: 4.3.1.355 is flashed, accepted on the reference
device and frozen as the delivery candidate (report:
`docsnap/ACCEPTANCE_355.md`). The review-fix update (4.3.1.356) is built
and host-test verified; the reference device intentionally remains on the
accepted 4.3.1.355 pending deployment authorization.
