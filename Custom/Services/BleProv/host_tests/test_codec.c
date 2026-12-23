/*
 * Host-side unit tests for the NE301 CT-Prov/1 BLE
 * provisioning server, fragment layer: ct_prov_codec.c (protocol section 5).
 * Reassembly, rejection reason tokens, the 3 s reassembly timeout, the
 * receiver's MTU tolerance and the slicer are all driven by the golden
 * vectors generated from the Dart source of truth (ct_prov_vectors.h).
 */
#include <string.h>

#include "ct_prov_codec.h"
#include "ct_prov_vectors.h"
#include "harness.h"

/* The assembler holds a 4 KB buffer: keep it off the stack. */
static ct_prov_assembler_t s_assembler;
static ct_prov_slicer_t s_slicer;
static uint8_t s_frame[CTPROV_PACKET_MAX + 32];
static uint8_t s_reassembled[CTPROV_PACKET_MAX];
static uint8_t s_payload[CTPROV_PACKET_MAX];

static bool kind_from_token(const char *token, ct_prov_packet_kind_t *out)
{
    if (strcmp(token, "request") == 0) {
        *out = CTPROV_PACKET_REQUEST;
    } else if (strcmp(token, "response") == 0) {
        *out = CTPROV_PACKET_RESPONSE;
    } else if (strcmp(token, "event") == 0) {
        *out = CTPROV_PACKET_EVENT;
    } else if (strcmp(token, "protocol_error") == 0) {
        *out = CTPROV_PACKET_PROTOCOL_ERROR;
    } else {
        return false;
    }
    return true;
}

static void test_golden_vectors_assemble(void)
{
    for (size_t i = 0; i < CT_PROV_FRAGMENT_VECTOR_COUNT; i++) {
        const ct_prov_fragment_vector_t *v = &k_ct_prov_fragment_vectors[i];
        ct_prov_packet_kind_t kind = CTPROV_PACKET_REQUEST;
        ct_prov_feed_result_t st = CTPROV_FEED_ASSEMBLING;
        ct_prov_packet_t packet = {0};

        if (v->rejected) {
            continue;
        }
        CHECK(kind_from_token(v->packet_kind, &kind), v->id, "unknown kind token %s", v->packet_kind);
        ct_prov_assembler_reset(&s_assembler);
        for (size_t f = 0; f < v->frame_count; f++) {
            st = ct_prov_assembler_feed(&s_assembler, v->frames[f].data, (uint16_t)v->frames[f].len,
                                        (uint32_t)(1000 + f), &packet, NULL);
            if (f + 1 < v->frame_count) {
                CHECK(st == CTPROV_FEED_ASSEMBLING, v->id, "frame %zu must stay assembling", f);
            }
        }
        CHECK(st == CTPROV_FEED_COMPLETE, v->id, "last frame must complete the packet");
        if (st != CTPROV_FEED_COMPLETE) {
            continue;
        }
        CHECK(packet.kind == kind, v->id, "packet kind %u want %u", packet.kind, kind);
        CHECK(packet.message_id == v->message_id, v->id, "message_id %u want %u",
              packet.message_id, v->message_id);
        CHECK(packet.len == strlen(v->json_text), v->id, "payload len %u want %zu",
              packet.len, strlen(v->json_text));
        CHECK(packet.len == strlen(v->json_text) &&
                  memcmp(packet.bytes, v->json_text, packet.len) == 0,
              v->id, "payload bytes differ from the golden json");
    }
}

static void test_golden_vectors_reject(void)
{
    for (size_t i = 0; i < CT_PROV_FRAGMENT_VECTOR_COUNT; i++) {
        const ct_prov_fragment_vector_t *v = &k_ct_prov_fragment_vectors[i];
        const char *reason = NULL;
        bool rejected = false;

        if (!v->rejected || strcmp(v->reason, "incomplete") == 0) {
            continue;
        }
        ct_prov_assembler_reset(&s_assembler);
        for (size_t f = 0; f < v->frame_count && !rejected; f++) {
            ct_prov_feed_result_t st =
                ct_prov_assembler_feed(&s_assembler, v->frames[f].data, (uint16_t)v->frames[f].len,
                                       (uint32_t)(2000 + f), NULL, &reason);
            if (st == CTPROV_FEED_REJECTED) {
                CHECK(reason != NULL && strcmp(reason, v->reason) == 0, v->id,
                      "reason %s want %s", reason != NULL ? reason : "(null)", v->reason);
                rejected = true;
            } else {
                CHECK(st == CTPROV_FEED_ASSEMBLING, v->id, "frame %zu must not complete", f);
            }
        }
        CHECK(rejected, v->id, "vector must be rejected");
    }
}

/* A rejection must leave the assembler idle: the next first fragment starts
 * a fresh packet instead of being swallowed by the aborted one. */
static void test_assembler_idle_after_rejection(void)
{
    const char *reason = NULL;

    ct_prov_assembler_reset(&s_assembler);
    for (size_t f = 0; f < k_frag_bad_magic.frame_count; f++) {
        if (ct_prov_assembler_feed(&s_assembler, k_frag_bad_magic.frames[f].data,
                                   (uint16_t)k_frag_bad_magic.frames[f].len, 3000 + f, NULL,
                                   &reason) == CTPROV_FEED_REJECTED) {
            break;
        }
    }
    ct_prov_packet_t packet = {0};
    ct_prov_feed_result_t st = ct_prov_assembler_feed(
        &s_assembler, k_frag_single_large_mtu.frames[0].data,
        (uint16_t)k_frag_single_large_mtu.frames[0].len, 3500, &packet, NULL);
    CHECK(st == CTPROV_FEED_COMPLETE, "after-rejection",
          "a new first fragment must start a fresh packet");
    CHECK(st == CTPROV_FEED_COMPLETE && packet.len == strlen(k_frag_single_large_mtu.json_text) &&
              memcmp(packet.bytes, k_frag_single_large_mtu.json_text, packet.len) == 0,
          "after-rejection", "fresh packet payload differs from the golden json");
}

/* frag-missing-last expects the "incomplete" token: this codec reports it
 * through the timeout path, 3000 ms after the FIRST fragment. */
static void test_missing_last_times_out(void)
{
    const ct_prov_fragment_vector_t *v = &k_frag_missing_last;

    ct_prov_assembler_reset(&s_assembler);
    for (size_t f = 0; f < v->frame_count; f++) {
        ct_prov_feed_result_t st = ct_prov_assembler_feed(&s_assembler, v->frames[f].data,
                                                          (uint16_t)v->frames[f].len,
                                                          (uint32_t)(5000 + 100 * f), NULL, NULL);
        CHECK(st == CTPROV_FEED_ASSEMBLING, v->id, "frame %zu must stay assembling", f);
    }
    CHECK(!ct_prov_assembler_timed_out(&s_assembler, 5000), v->id, "must not time out at once");
    CHECK(!ct_prov_assembler_timed_out(&s_assembler, 7999), v->id,
          "must not time out at +2999 ms from the first fragment");
    CHECK(ct_prov_assembler_timed_out(&s_assembler, 8000), v->id,
          "must time out at +3000 ms from the first fragment");
}

/* The service drops a stalled reassembly when its periodic tick finds it past
 * the timeout, without waiting for the client's next write. */
static void test_expire_drops_a_timed_out_assembly(void)
{
    const ct_prov_fragment_vector_t *v = &k_frag_missing_last;
    ct_prov_packet_t packet = {0};

    ct_prov_assembler_reset(&s_assembler);
    CHECK(!ct_prov_assembler_expire(&s_assembler, 99999), "expire", "an idle assembler has nothing to drop");

    for (size_t f = 0; f < v->frame_count; f++) {
        (void)ct_prov_assembler_feed(&s_assembler, v->frames[f].data, (uint16_t)v->frames[f].len, 5000, &packet, NULL);
    }
    CHECK(!ct_prov_assembler_expire(&s_assembler, 7999), "expire", "nothing is dropped before the timeout");
    CHECK(ct_prov_assembler_expire(&s_assembler, 8000), "expire", "the stalled assembly is dropped at the timeout");
    CHECK(!ct_prov_assembler_expire(&s_assembler, 9000), "expire", "the drop happens once");

    // idle again: the next first fragment starts a new packet instead of
    // being taken for a duplicate
    ct_prov_feed_result_t st = ct_prov_assembler_feed(&s_assembler, v->frames[0].data, (uint16_t)v->frames[0].len,
                                                      9000, &packet, NULL);
    CHECK(st == CTPROV_FEED_ASSEMBLING, "expire", "a new first fragment is accepted after the drop");
    CHECK(!ct_prov_assembler_expire(&s_assembler, 9000), "expire", "the new assembly has its own timeout");
}

/* Section 5: the receiver validates only order, header consistency and the
 * 4096 cap, never the local view of fragment_payload_max. */
static void test_accepts_short_and_oversized_nonfinal_fragments(void)
{
    uint8_t first[6] = {CTPROV_FRAG_MAGIC, CTPROV_PACKET_REQUEST, 0x05, 0x00, 0x02, 'X'};
    uint8_t second[5 + 40];
    ct_prov_packet_t packet = {0};

    memset(second, 'Y', sizeof(second));
    second[0] = CTPROV_FRAG_MAGIC;
    second[1] = CTPROV_PACKET_REQUEST;
    second[2] = 0x05;
    second[3] = 0x01;
    second[4] = 0x02;

    ct_prov_assembler_reset(&s_assembler);
    ct_prov_feed_result_t st = ct_prov_assembler_feed(&s_assembler, first, sizeof(first), 100, NULL, NULL);
    CHECK(st == CTPROV_FEED_ASSEMBLING, "mtu-tolerance", "1-byte non-final fragment must be accepted");
    st = ct_prov_assembler_feed(&s_assembler, second, sizeof(second), 200, &packet, NULL);
    CHECK(st == CTPROV_FEED_COMPLETE, "mtu-tolerance",
          "40-byte fragment (larger than MTU 23 allows) must be accepted");
    CHECK(st == CTPROV_FEED_COMPLETE && packet.len == 41, "mtu-tolerance", "payload len %u want 41",
          packet.len);
    CHECK(st == CTPROV_FEED_COMPLETE && packet.bytes[0] == 'X' && packet.bytes[40] == 'Y',
          "mtu-tolerance", "payload content mismatch");
}

static void test_malformed_frames_rejected(void)
{
    const uint8_t zero_count[6] = {CTPROV_FRAG_MAGIC, CTPROV_PACKET_REQUEST, 0x07, 0x00, 0x00, '{'};
    const uint8_t too_short[4] = {CTPROV_FRAG_MAGIC, CTPROV_PACKET_REQUEST, 0x07, 0x00};
    const char *reason = NULL;

    ct_prov_assembler_reset(&s_assembler);
    ct_prov_feed_result_t st = ct_prov_assembler_feed(&s_assembler, zero_count, sizeof(zero_count), 100,
                                                      NULL, &reason);
    CHECK(st == CTPROV_FEED_REJECTED, "malformed", "fragment_count 0 must be rejected");
    CHECK(st == CTPROV_FEED_REJECTED && reason != NULL && strcmp(reason, "malformed_frame") == 0,
          "malformed", "reason %s want malformed_frame", reason != NULL ? reason : "(null)");

    ct_prov_assembler_reset(&s_assembler);
    reason = NULL;
    st = ct_prov_assembler_feed(&s_assembler, too_short, sizeof(too_short), 200, NULL, &reason);
    CHECK(st == CTPROV_FEED_REJECTED, "malformed", "frame shorter than the 5-byte header must be rejected");
    CHECK(st == CTPROV_FEED_REJECTED && reason != NULL && strcmp(reason, "malformed_frame") == 0,
          "malformed", "reason %s want malformed_frame", reason != NULL ? reason : "(null)");
}

/* Slice, verify every header field and fragment length, concatenate the
 * payloads and feed the fragments back through the assembler. */
static void check_slicing(const uint8_t *payload, size_t len, uint16_t mtu, const char *ctx)
{
    const uint16_t payload_max = (uint16_t)(mtu - 3 - CTPROV_FRAG_HEADER_SIZE);
    const size_t want_count = (len + payload_max - 1) / payload_max;
    ct_prov_packet_t packet = {0};
    size_t got = 0;
    size_t index = 0;
    uint16_t frame_len = 0;

    CHECK(ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_RESPONSE, 0x42, payload, (uint16_t)len, mtu),
          ctx, "slicer_init must be accepted");
    if (len == 0 || len > CTPROV_PACKET_MAX || mtu <= CTPROV_FRAG_HEADER_SIZE + 3 || want_count > 255) {
        return;
    }
    ct_prov_assembler_reset(&s_assembler);
    while ((frame_len = ct_prov_slicer_next(&s_slicer, s_frame, sizeof(s_frame))) > 0) {
        const size_t want_len = CTPROV_FRAG_HEADER_SIZE +
                                (index + 1 < want_count ? payload_max : (len - index * payload_max));
        CHECK(frame_len == want_len, ctx, "fragment %zu len %u want %zu", index, frame_len, want_len);
        CHECK(s_frame[0] == CTPROV_FRAG_MAGIC, ctx, "fragment %zu magic", index);
        CHECK(s_frame[1] == CTPROV_PACKET_RESPONSE, ctx, "fragment %zu kind", index);
        CHECK(s_frame[2] == 0x42, ctx, "fragment %zu message_id", index);
        CHECK(s_frame[3] == index, ctx, "fragment %zu index byte %u", index, s_frame[3]);
        CHECK(s_frame[4] == want_count, ctx, "fragment %zu count byte %u want %zu", index,
              s_frame[4], want_count);
        if (index + 1 < want_count) {
            CHECK(frame_len == mtu - 3, ctx, "non-final fragment %zu must be mtu-3 bytes", index);
        }
        memcpy(&s_reassembled[got], &s_frame[CTPROV_FRAG_HEADER_SIZE],
               frame_len - CTPROV_FRAG_HEADER_SIZE);
        got += frame_len - CTPROV_FRAG_HEADER_SIZE;

        ct_prov_feed_result_t st = ct_prov_assembler_feed(&s_assembler, s_frame, frame_len,
                                                          (uint32_t)(4000 + index), &packet, NULL);
        if (index + 1 < want_count) {
            CHECK(st == CTPROV_FEED_ASSEMBLING, ctx, "round trip: fragment %zu must assemble", index);
        } else {
            CHECK(st == CTPROV_FEED_COMPLETE, ctx, "round trip: final fragment must complete");
            CHECK(st == CTPROV_FEED_COMPLETE && packet.kind == CTPROV_PACKET_RESPONSE, ctx,
                  "round trip: packet kind");
            CHECK(st == CTPROV_FEED_COMPLETE && packet.message_id == 0x42, ctx,
                  "round trip: message_id");
            CHECK(st == CTPROV_FEED_COMPLETE && packet.len == len, ctx,
                  "round trip: payload len %u want %zu", packet.len, len);
            CHECK(st == CTPROV_FEED_COMPLETE && packet.len == len &&
                      memcmp(packet.bytes, payload, len) == 0,
                  ctx, "round trip: payload bytes differ");
        }
        index++;
    }
    CHECK(index == want_count, ctx, "fragment count %zu want %zu", index, want_count);
    CHECK(got == len && memcmp(s_reassembled, payload, len) == 0, ctx,
          "concatenated payloads differ from the original");
}

static void test_slicer_layout_and_roundtrip(void)
{
    const char *config_set_text = NULL;

    for (size_t i = 0; i < CT_PROV_ENVELOPE_VECTOR_COUNT; i++) {
        if (strcmp(k_ct_prov_envelope_vectors[i].id, "env-req-config-set-multi") == 0) {
            config_set_text = k_ct_prov_envelope_vectors[i].json_text;
        }
    }
    CHECK(config_set_text != NULL, "slicer", "env-req-config-set-multi vector is missing");

    s_payload[0] = 'Q';
    check_slicing(s_payload, 1, 23, "slice-1b-mtu23");
    if (config_set_text != NULL) {
        check_slicing((const uint8_t *)config_set_text, strlen(config_set_text), 23,
                      "slice-config-set-mtu23");
        check_slicing((const uint8_t *)config_set_text, strlen(config_set_text), 247,
                      "slice-config-set-mtu247");
        check_slicing((const uint8_t *)config_set_text, strlen(config_set_text), 517,
                      "slice-config-set-mtu517");
    }
    for (size_t i = 0; i < sizeof(s_payload); i++) {
        s_payload[i] = (uint8_t)(i % 251 + 1);
    }
    check_slicing(s_payload, 3825, 23, "slice-3825-mtu23");
    check_slicing(s_payload, 4096, 247, "slice-4096-mtu247");
    check_slicing(s_payload, 4096, 517, "slice-4096-mtu517");
}

static void test_slicer_guards(void)
{
    uint8_t one[1] = {'A'};
    uint8_t payload40[40];

    memset(payload40, 'P', sizeof(payload40));
    CHECK(!ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_REQUEST, 1, NULL, 1, 23), "guard",
          "NULL payload must be refused");
    CHECK(!ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_REQUEST, 1, one, 0, 23), "guard",
          "zero length must be refused");
    CHECK(!ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_REQUEST, 1, s_payload, 4097, 247), "guard",
          "4097 bytes over the packet cap must be refused");
    // Only an MTU without room for a payload is refused; an ATT link never
    // negotiates less than 23, so a smaller value is the caller's mistake.
    CHECK(!ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_REQUEST, 1, one, 1, 8), "guard",
          "MTU 8 leaves no room for a payload and must be refused");
    CHECK(ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_REQUEST, 1, one, 1, 9), "guard",
          "MTU 9 carries one payload byte per fragment");
    CHECK(!ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_REQUEST, 1, s_payload, 3826, 23), "guard",
          "3826 bytes at MTU 23 need 256 fragments and must be refused");

    CHECK(ct_prov_slicer_init(&s_slicer, CTPROV_PACKET_REQUEST, 1, payload40, sizeof(payload40), 23),
          "guard", "40 bytes at MTU 23 must slice");
    CHECK(ct_prov_slicer_next(&s_slicer, s_frame, 19) == 0, "guard",
          "frame_cap below the fragment length must return 0");
    uint16_t frame_len = ct_prov_slicer_next(&s_slicer, s_frame, sizeof(s_frame));
    CHECK(frame_len == 20, "guard", "after the refused call the fragment must still be at index 0");
    CHECK(frame_len == 20 && s_frame[3] == 0, "guard",
          "the refused call must not advance the slicer");
}

int main(void)
{
    test_golden_vectors_assemble();
    test_golden_vectors_reject();
    test_assembler_idle_after_rejection();
    test_missing_last_times_out();
    test_expire_drops_a_timed_out_assembly();
    test_accepts_short_and_oversized_nonfinal_fragments();
    test_malformed_frames_rejected();
    test_slicer_layout_and_roundtrip();
    test_slicer_guards();
    return harness_report("codec");
}
