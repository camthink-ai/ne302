# Frozen upstream PR draft (HOLD — do not submit until A review + Harry authorization)

Target: `camthink-ai/ne302` `main` ← head: `harryhua-ai:feat/ne302-docsnap-neomind`

---

**Title:** `feat(docsnap): document-triggered capture with blink-on-send upload (NE302)`

**Body:**

## Summary

Adds the Docsnap product flow on NE302: the on-device DocPresence detector
(FP32, deployed model slot) triggers a full-resolution capture when a paper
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
  reports the real outcome through the coordinator chain — CONFIRMED
  (published, own-id PUBACK matched), PENDING (persisted, upload
  unconfirmed → kept and retransmitted, latch opens so the same placement
  is never re-captured, LED does **not** blink), LOST (not persisted and
  not delivered → nothing is reported, next detection retries). The
  INSTANT path propagates `upload_one_record`'s real return value instead
  of an unconditional success; the storage-full direct-publish fallback is
  matched the same way.
- **Per-message PUBACK matching**: a photo is confirmed sent only when the
  broker acks **its own** message id (`puback_match` unit); mismatched
  pubacks are handed back to the shared ack queue (`mqtt_service_requeue_acked_msg_id`)
  so a confirmation belonging to another concurrent upload task is never
  dropped, and they never confirm a newer photo.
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
- Host test suites (353): docsnap T1–T16 (upload-failure semantics,
  camera-failure retry), puback T17a–h (exact/stale/timeout/invalid +
  keep variants), coordinator T18–T23 — the **real `upload_coordinator.c`**
  is compiled and driven on the host (no mocked return values): confirmed
  → OK/CONFIRMED with the record moved to SENT; unconfirmed → non-OK/
  PENDING with the record kept for retransmit; persist+direct failure →
  LOST; foreign puback requeued and still poppable by its owner; BATCH
  persists as PENDING.

## Known limitations

- Capture resolution is the live pipe1 value (**1280×720**) — accepted as
  the official delivery spec (Harry 2026-11-30); the 4MP (2688×1520) path
  is deferred to a separate follow-up item.
- The memory guard validates only the handle magic; lock-field corruption
  with intact magic can still fault (root writer not identified; guarded
  operation has 6 clean days).
- SENT photos are not re-blinked; coordinator retransmits do not blink.
- Detection model is placement-sensitive (chaotic decision surface);
  deployment baseline 4/6, 4/10 @ 0.30.

## Deployment

SWD dual-slot flashing (APP1=0x70100000, APP2=0x70500000) with OTA-table
erase for self-heal rebuild; `docsnap/ACCEPTANCE.md` §0 runbook. Host test
suites (`docsnap/test_docsnap_host.c` T1–T16 incl. the T14 never-jam
regression, `docsnap/test_puback_match_host.c` T17a–h,
`docsnap/test_coord_outcome_host.c` T18–T23 over the real coordinator)
pass.

**Version**: 4.3.1.353 (fix commits `7602388e` qos confirmation closure,
`4bbb751a` upload-failure semantics + per-message puback,
`ce7cfc3f` three-state outcome through the real coordinator + no-drop
puback requeue; tests `ff6eba7c`; branch tip `ff6eba7c`).

**Deployment status**: the device fleet baseline runs 4.3.1.350 (six-day
soak); 4.3.1.353 is built, host-tested and submitted as the code-final
candidate — device flashing is a separate, individually authorized step.
