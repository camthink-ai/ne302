/*
 * Host-side unit tests for the NE301 CT-Prov/1 BLE
 * provisioning server, envelope dispatcher: ct_prov_dispatch.c (protocol
 * sections 6-12). The golden envelope vectors drive requests against a
 * recording backend; every rendered response is parsed and field-checked.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ct_prov_dispatch.h"
#include "ct_prov_vectors.h"
#include "harness.h"

#define OUT_CAP 2048

enum {
    CB_DEVICE_INFO = 0,   /* slot order of k_ops */
    CB_CAPABILITIES,
    CB_SCAN,
    CB_CONFIG_SET,
    CB_CONFIG_GET,
    CB_CLOSE,
    CB_COUNT
};

typedef struct {
    unsigned calls[CB_COUNT];
    char scan_section[32];
    char scan_cursor[32];
    bool scan_cursor_was_null;
    cJSON *config_set_sections;   /* duplicate of the request data object */
    ct_prov_err_t fail_code;
    const char *fail_message;
    const uint8_t *out_watch;     /* response buffer observed at close time */
    char close_first_byte;
} record_t;

static const struct {
    const char *request;
    const char *result;
} k_ops[6] = {
    {"device.info.get", "device.info.get.result"},
    {"communication.capabilities.get", "communication.capabilities.result"},
    {"communication.scan", "communication.scan.result"},
    {"config.set", "config.set.result"},
    {"config.get", "config.get.result"},
    {"session.close", "session.close.result"},
};

static ct_prov_session_t s_session;
static record_t s_record;
static ct_prov_backend_t s_backend;
static uint8_t s_out[OUT_CAP];

/* Pads the ok response past the INTERNAL_ERROR fallback length so the
 * output-capacity test can tell the two apart. */
static const char k_pad[] =
    "0123456789012345678901234567890123456789012345678901234567890123456789"
    "0123456789012345678901234567890123456789012345678901234567890123456789"
    "0123456789012345678901234567890123456789012345678901234567890123456789";

static int op_slot(const char *request_op)
{
    for (int i = 0; i < 6; i++) {
        if (strcmp(k_ops[i].request, request_op) == 0) {
            return i;
        }
    }
    return -1;
}

static void maybe_fail(ct_prov_result_t *result)
{
    if (s_record.fail_code != CTPROV_OK) {
        ct_prov_result_set(result, s_record.fail_code, s_record.fail_message);
    }
}

static void cb_device_info(void *user, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    s_record.calls[CB_DEVICE_INFO]++;
    maybe_fail(result);
    if (s_record.fail_code == CTPROV_OK) {
        cJSON_AddStringToObject(data, "pad", k_pad);
    }
}

static void cb_capabilities(void *user, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    (void)data;
    s_record.calls[CB_CAPABILITIES]++;
    maybe_fail(result);
}

static void cb_scan(void *user, const char *section, const char *cursor, cJSON *data,
                    ct_prov_result_t *result)
{
    (void)user;
    (void)data;
    s_record.calls[CB_SCAN]++;
    snprintf(s_record.scan_section, sizeof(s_record.scan_section), "%s",
             section != NULL ? section : "(null)");
    s_record.scan_cursor_was_null = (cursor == NULL);
    snprintf(s_record.scan_cursor, sizeof(s_record.scan_cursor), "%s", cursor != NULL ? cursor : "");
    maybe_fail(result);
}

static void cb_config_set(void *user, const cJSON *sections, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    (void)data;
    s_record.calls[CB_CONFIG_SET]++;
    cJSON_Delete(s_record.config_set_sections);
    s_record.config_set_sections = cJSON_Duplicate(sections, 1);
    maybe_fail(result);
}

static void cb_config_get(void *user, cJSON *data, ct_prov_result_t *result)
{
    (void)user;
    (void)data;
    s_record.calls[CB_CONFIG_GET]++;
    maybe_fail(result);
}

static void cb_close(void *user)
{
    (void)user;
    s_record.calls[CB_CLOSE]++;
    s_record.close_first_byte = s_record.out_watch != NULL ? (char)s_record.out_watch[0] : '\0';
}

/* Fresh session, recorder and backend for one dispatch. */
static void frame_reset(void)
{
    cJSON_Delete(s_record.config_set_sections);
    memset(&s_record, 0, sizeof(s_record));
    memset(&s_backend, 0, sizeof(s_backend));
    s_backend.user = &s_record;
    s_backend.device_info = cb_device_info;
    s_backend.capabilities = cb_capabilities;
    s_backend.scan = cb_scan;
    s_backend.config_set = cb_config_set;
    s_backend.config_get = cb_config_get;
    s_backend.session_close = cb_close;
    ct_prov_session_init(&s_session);
}

static cJSON *parse_response(const uint8_t *out, uint16_t len, const char *ctx)
{
    char *text = malloc((size_t)len + 1);
    cJSON *root;

    if (text == NULL) {
        CHECK(false, ctx, "out of memory");
        return NULL;
    }
    memcpy(text, out, len);
    text[len] = '\0';
    root = harness_json_parse(text, ctx);
    free(text);
    return root;
}

/* Dispatch one request on a fresh session and frame; returns the parsed
 * response, or NULL when nothing rendered or parsed. */
static cJSON *run_request_ex(const char *text, const char *ctx, ct_prov_err_t fail_code,
                             const char *fail_message, bool drop_scan_and_set)
{
    uint16_t len;
    uint8_t kind = 0;

    frame_reset();
    s_record.fail_code = fail_code;
    s_record.fail_message = fail_message;
    s_record.out_watch = s_out;
    if (drop_scan_and_set) {
        s_backend.scan = NULL;
        s_backend.config_set = NULL;
    }
    len = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)text,
                                   (uint16_t)strlen(text), s_out, OUT_CAP, &kind);
    CHECK(len > 0, ctx, "response must render");
    if (len > 0) {
        cJSON *parsed = parse_response(s_out, len, ctx);
        if (parsed != NULL) {
            bool is_event = (cJSON_GetObjectItemCaseSensitive(parsed, "event") != NULL);
            CHECK(kind == (is_event ? CTPROV_PACKET_EVENT : CTPROV_PACKET_RESPONSE), ctx,
                  "packet kind 0x%02X must match envelope type", kind);
        }
        return parsed;
    }
    return NULL;
}

static cJSON *run_request(const char *text, const char *ctx)
{
    return run_request_ex(text, ctx, CTPROV_OK, NULL, false);
}

static void check_envelope(const cJSON *resp, double want_id, const char *want_op, bool want_ok,
                           const char *want_code, const char *want_message, const char *ctx)
{
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(resp, "id");
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(resp, "op");
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(resp, "ok");

    CHECK(cJSON_IsNumber(id) && cJSON_GetNumberValue(id) == want_id, ctx, "response id");
    CHECK(cJSON_IsString(op) && strcmp(op->valuestring, want_op) == 0, ctx, "response op");
    CHECK(cJSON_IsBool(ok) && cJSON_IsTrue(ok) == want_ok, ctx, "response ok");
    if (want_code != NULL) {
        const cJSON *error = cJSON_GetObjectItemCaseSensitive(resp, "error");
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(error, "code");
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(error, "message");
        CHECK(cJSON_IsString(code) && strcmp(code->valuestring, want_code) == 0, ctx, "error code");
        if (want_message != NULL) {
            CHECK(cJSON_IsString(message) && strcmp(message->valuestring, want_message) == 0, ctx,
                  "error message");
        }
    }
}

static void check_error_event(const cJSON *resp, double want_seq, const char *ctx)
{
    const cJSON *seq = cJSON_GetObjectItemCaseSensitive(resp, "seq");
    const cJSON *event = cJSON_GetObjectItemCaseSensitive(resp, "event");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(resp, "data"), "code");
    const cJSON *message = cJSON_GetObjectItemCaseSensitive(
        cJSON_GetObjectItemCaseSensitive(resp, "data"), "message");

    CHECK(cJSON_IsNumber(seq) && cJSON_GetNumberValue(seq) == want_seq, ctx, "event seq");
    CHECK(cJSON_IsString(event) && strcmp(event->valuestring, "protocol.error") == 0, ctx,
          "event must be protocol.error");
    CHECK(cJSON_IsString(code) && strcmp(code->valuestring, "INVALID_MESSAGE") == 0, ctx,
          "event code must be INVALID_MESSAGE");
    CHECK(cJSON_IsString(message) && message->valuestring[0] != '\0', ctx,
          "event message must be a non-empty string");
}

static void check_only_callback_ran(int slot, const char *ctx)
{
    for (int i = 0; i < CB_COUNT; i++) {
        CHECK(s_record.calls[i] == (i == slot ? 1u : 0u), ctx, "callback %d ran %u times", i,
              s_record.calls[i]);
    }
}

static void test_request_vectors_dispatch(void)
{
    for (size_t i = 0; i < CT_PROV_ENVELOPE_VECTOR_COUNT; i++) {
        const ct_prov_envelope_vector_t *v = &k_ct_prov_envelope_vectors[i];
        const cJSON *id;
        const cJSON *op;
        cJSON *req;
        cJSON *resp;
        int slot;

        if (strncmp(v->id, "env-req-", 8) != 0) {
            continue;
        }
        req = harness_json_parse(v->json_text, v->id);
        if (req == NULL) {
            continue;
        }
        id = cJSON_GetObjectItemCaseSensitive(req, "id");
        op = cJSON_GetObjectItemCaseSensitive(req, "op");
        CHECK(cJSON_IsNumber(id) && cJSON_IsString(op) && op->valuestring != NULL, v->id,
              "golden request must carry id and op");
        slot = op_slot(cJSON_IsString(op) ? op->valuestring : "");
        CHECK(slot >= 0, v->id, "golden request op must be a known operation");
        resp = run_request(v->json_text, v->id);
        if (resp != NULL && cJSON_IsNumber(id) && slot >= 0) {
            check_envelope(resp, cJSON_GetNumberValue(id), k_ops[slot].result, true, NULL, NULL,
                           v->id);
            check_only_callback_ran(slot, v->id);
            if (slot == CB_SCAN) {
                const cJSON *data = cJSON_GetObjectItemCaseSensitive(req, "data");
                const cJSON *section = cJSON_GetObjectItemCaseSensitive(data, "section");
                const cJSON *cursor = cJSON_GetObjectItemCaseSensitive(data, "cursor");
                CHECK(cJSON_IsString(section) &&
                          strcmp(s_record.scan_section, section->valuestring) == 0,
                      v->id, "scan section must be passed through");
                if (cursor == NULL || cJSON_IsNull(cursor)) {
                    CHECK(s_record.scan_cursor_was_null, v->id,
                          "absent or null cursor must arrive as NULL");
                } else {
                    CHECK(!s_record.scan_cursor_was_null &&
                              strcmp(s_record.scan_cursor, cursor->valuestring) == 0,
                          v->id, "scan cursor must be passed through");
                }
            }
            if (slot == CB_CONFIG_SET) {
                const cJSON *wifi =
                    cJSON_GetObjectItemCaseSensitive(s_record.config_set_sections, "wifi");
                const cJSON *ssid =
                    wifi != NULL ? cJSON_GetObjectItemCaseSensitive(wifi, "ssid") : NULL;
                CHECK(cJSON_IsString(ssid), v->id,
                      "config_set must receive the request data object");
            }
            if (slot == CB_CLOSE) {
                const cJSON *data = cJSON_GetObjectItemCaseSensitive(resp, "data");
                CHECK(cJSON_IsObject(data) && data->child == NULL, v->id, "close data must be {}");
                CHECK(s_record.close_first_byte == '{', v->id,
                      "session_close must run after the response was rendered");
            }
        }
        cJSON_Delete(resp);
        cJSON_Delete(req);
        frame_reset();
    }
}

static void test_backend_argument_capture(void)
{
    cJSON *resp = run_request("{\"id\":5,\"op\":\"config.set\"}", "config-set-no-data");

    if (resp != NULL) {
        cJSON_Delete(resp);
    }
    CHECK(s_record.calls[CB_CONFIG_SET] == 1, "config-set-no-data", "config_set must run once");
    CHECK(cJSON_IsObject(s_record.config_set_sections) &&
              cJSON_GetObjectItemCaseSensitive(s_record.config_set_sections, "wifi") == NULL,
          "config-set-no-data", "absent data must arrive as an empty object");
    frame_reset();

    resp = run_request(
        "{\"id\":6,\"op\":\"communication.scan\",\"data\":{\"section\":\"wifi\",\"cursor\":null}}",
        "scan-null-cursor");
    if (resp != NULL) {
        cJSON_Delete(resp);
    }
    CHECK(s_record.calls[CB_SCAN] == 1 && s_record.scan_cursor_was_null, "scan-null-cursor",
          "an explicit null cursor must arrive as NULL");
    CHECK(strcmp(s_record.scan_section, "wifi") == 0, "scan-null-cursor", "section must be wifi");
    frame_reset();
}

static void test_invalid_vectors_render_error_events(void)
{
    double seq = 0;

    frame_reset();
    for (size_t i = 0; i < CT_PROV_ENVELOPE_VECTOR_COUNT; i++) {
        const ct_prov_envelope_vector_t *v = &k_ct_prov_envelope_vectors[i];

        if (v->valid) {
            continue;
        }
        uint8_t kind = 0;
        uint16_t len = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)v->json_text,
                                                (uint16_t)strlen(v->json_text), s_out, OUT_CAP, &kind);
        CHECK(len > 0, v->id, "protocol error event must render");
        CHECK(kind == CTPROV_PACKET_EVENT, v->id, "protocol error must report EVENT packet kind");
        cJSON *resp = len > 0 ? parse_response(s_out, len, v->id) : NULL;
        if (resp != NULL) {
            check_error_event(resp, seq, v->id);
            cJSON_Delete(resp);
        }
        seq++;
    }
    CHECK(seq == 4, "invalid-vectors", "all four invalid vectors must have run");
    check_only_callback_ran(-1, "invalid-vectors");
    frame_reset();
}

static void test_unknown_op_answers_unsupported(void)
{
    cJSON *resp = run_request(k_env_unknown_op_request.json_text, k_env_unknown_op_request.id);

    if (resp != NULL) {
        check_envelope(resp, 99, "device.reboot.result", false, "UNSUPPORTED_OPERATION",
                       "operation is not supported", k_env_unknown_op_request.id);
        cJSON_Delete(resp);
    }
    check_only_callback_ran(-1, k_env_unknown_op_request.id);
    frame_reset();
}

static ct_prov_err_t err_from_name(const char *name)
{
    for (ct_prov_err_t e = CTPROV_OK; e <= CTPROV_ERR_INTERNAL_ERROR; e++) {
        if (strcmp(ct_prov_err_name(e), name) == 0) {
            return e;
        }
    }
    return CTPROV_ERR_INTERNAL_ERROR;
}

/* Request op whose failure response carries each golden error vector's op. */
static const char *request_op_for_code(const char *code)
{
    if (strcmp(code, "BUSY") == 0) {
        return "communication.scan";
    }
    if (strcmp(code, "UNSUPPORTED_OPERATION") == 0) {
        return "config.get";
    }
    if (strcmp(code, "SECTION_NOT_SUPPORTED") == 0 || strcmp(code, "FIELD_NOT_SUPPORTED") == 0 ||
        strcmp(code, "INVALID_ARGUMENT") == 0 || strcmp(code, "STORAGE_FAILED") == 0) {
        return "config.set";
    }
    return "device.info.get";
}

/* The protocol documentation and the golden vectors name the device.info
 * answer "device.info.result". This server, like the other firmwares, answers
 * "device.info.get.result": the NeoLinker session client requires that form. */
static const char *result_op_of(const char *golden_op)
{
    return strcmp(golden_op, "device.info.result") == 0 ? "device.info.get.result" : golden_op;
}

static void test_error_vectors(void)
{
    for (size_t i = 0; i < CT_PROV_ENVELOPE_VECTOR_COUNT; i++) {
        const ct_prov_envelope_vector_t *v = &k_ct_prov_envelope_vectors[i];
        const cJSON *gid;
        const cJSON *gop;
        const cJSON *gcode;
        const cJSON *gmessage;
        const cJSON *error;
        cJSON *golden;
        char request[128];
        const char *op;

        if (strncmp(v->id, "env-err-", 8) != 0) {
            continue;
        }
        golden = harness_json_parse(v->json_text, v->id);
        CHECK(golden != NULL, v->id, "vector json must parse");
        if (golden == NULL) {
            continue;
        }
        error = cJSON_GetObjectItemCaseSensitive(golden, "error");
        gid = cJSON_GetObjectItemCaseSensitive(golden, "id");
        gop = cJSON_GetObjectItemCaseSensitive(golden, "op");
        gcode = cJSON_GetObjectItemCaseSensitive(error, "code");
        gmessage = cJSON_GetObjectItemCaseSensitive(error, "message");
        if (!cJSON_IsNumber(gid) || !cJSON_IsString(gop) || !cJSON_IsString(gcode) ||
            !cJSON_IsString(gmessage)) {
            CHECK(false, v->id, "vector must carry id, op and error fields");
            cJSON_Delete(golden);
            continue;
        }
        CHECK(strcmp(ct_prov_err_name(err_from_name(gcode->valuestring)), gcode->valuestring) == 0,
              v->id, "ct_prov_err_name must return the vector's error.code");
        op = request_op_for_code(gcode->valuestring);
        snprintf(request, sizeof(request), "{\"id\":%u,\"op\":\"%s\",\"data\":%s}",
                 (unsigned)cJSON_GetNumberValue(gid), op,
                 strcmp(op, "communication.scan") == 0 ? "{\"section\":\"wifi\"}" : "{}");
        for (int pass = 0; pass < 2; pass++) {
            cJSON *resp = run_request_ex(request, v->id, err_from_name(gcode->valuestring),
                                         pass == 0 ? gmessage->valuestring : "", false);
            if (resp != NULL) {
                check_envelope(resp, cJSON_GetNumberValue(gid), result_op_of(gop->valuestring), false,
                               gcode->valuestring,
                               pass == 0 ? gmessage->valuestring : "operation failed", v->id);
                cJSON_Delete(resp);
            }
        }
        cJSON_Delete(golden);
        frame_reset();
    }
}

static void test_id_boundaries_accepted(void)
{
    static const struct {
        const char *text;
        double id;
    } cases[] = {
        {"{\"id\":0,\"op\":\"device.info.get\",\"data\":{}}", 0},
        {"{\"id\":4294967295,\"op\":\"device.info.get\",\"data\":{}}", 4294967295},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cJSON *resp = run_request(cases[i].text, "id-boundaries");

        if (resp != NULL) {
            check_envelope(resp, cases[i].id, "device.info.get.result", true, NULL, NULL,
                           "id-boundaries");
            cJSON_Delete(resp);
        }
        frame_reset();
    }
}

static void test_bad_shapes_render_error_events(void)
{
    static const char *const cases[] = {
        "{\"op\":\"device.info.get\",\"data\":{}}",             /* id missing */
        "{\"id\":-1,\"op\":\"device.info.get\",\"data\":{}}",   /* id negative */
        "{\"id\":12.5,\"op\":\"device.info.get\",\"data\":{}}", /* id float */
        "{\"id\":\"7\",\"op\":\"device.info.get\",\"data\":{}}",/* id string */
        "{\"id\":1,\"data\":{}}",                               /* op missing */
        "{\"id\":1,\"op\":\"\",\"data\":{}}",                   /* op empty */
        "{\"id\":1,\"op\":7,\"data\":{}}",                      /* op non-string */
    };

    frame_reset();
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t kind = 0;
        uint16_t len = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)cases[i],
                                                (uint16_t)strlen(cases[i]), s_out, OUT_CAP, &kind);
        CHECK(len > 0, "bad-shapes", "case %zu must render an event", i);
        CHECK(kind == CTPROV_PACKET_EVENT, "bad-shapes", "case %zu must report EVENT packet kind", i);
        cJSON *resp = len > 0 ? parse_response(s_out, len, "bad-shapes") : NULL;
        if (resp != NULL) {
            check_error_event(resp, (double)i, "bad-shapes");
            cJSON_Delete(resp);
        }
    }
    check_only_callback_ran(-1, "bad-shapes");
    frame_reset();
}

/* The JSON parser recurses once per nesting level, on a small worker stack:
 * a deep packet has to be turned away before it reaches the parser. */

/// @brief A config.get request whose data nests the keys a, b, c ... up to
///        the given depth, the envelope counted: depth 8 is
///        {"id":..,"op":..,"data":{"a":{"b":{"c":{"d":{"e":{"f":{"g":1}}}}}}}}.
static void nested_request(char *out, size_t cap, int depth)
{
    size_t used = (size_t)snprintf(out, cap, "{\"id\":2,\"op\":\"config.get\",\"data\":");

    for (int i = 0; i < depth - 1; i++) {
        used += (size_t)snprintf(out + used, cap - used, "{\"%c\":", 'a' + i);
    }
    used += (size_t)snprintf(out + used, cap - used, "1");
    for (int i = 0; i < depth; i++) {
        out[used++] = '}';
    }
    out[used] = '\0';
}

static void test_deep_nesting_is_refused_before_parsing(void)
{
    static char deep[4096];
    char boundary[128];
    size_t used = 0;

    // a config.set whose wifi section nests 200 arrays deep
    used += (size_t)snprintf(deep + used, sizeof(deep) - used,
                             "{\"id\":1,\"op\":\"config.set\",\"data\":{\"wifi\":");
    for (size_t i = 0; i < 200; i++) {
        deep[used++] = '[';
    }
    for (size_t i = 0; i < 200; i++) {
        deep[used++] = ']';
    }
    used += (size_t)snprintf(deep + used, sizeof(deep) - used, "}}}");

    frame_reset();
    uint8_t kind = 0;
    uint16_t len = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)deep, (uint16_t)used, s_out,
                                            OUT_CAP, &kind);

    CHECK(len > 0, "deep nesting", "an answer must render");
    CHECK(kind == CTPROV_PACKET_EVENT, "deep nesting", "deep nesting error must report EVENT packet kind");
    cJSON *resp = len > 0 ? parse_response(s_out, len, "deep nesting") : NULL;

    if (resp != NULL) {
        check_error_event(resp, 0, "deep nesting");
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(resp, "data"), "message");

        CHECK(cJSON_IsString(message) && strstr(message->valuestring, "nesting") != NULL, "deep nesting",
              "refused for its nesting, not after a parse: '%s'",
              cJSON_IsString(message) ? message->valuestring : "");
        cJSON_Delete(resp);
    }
    check_only_callback_ran(-1, "deep nesting");
    frame_reset();

    // eight levels, the envelope counted, still go through; nine do not
    nested_request(boundary, sizeof(boundary), 8);
    cJSON *ok = run_request(boundary, "eight levels");

    if (ok != NULL) {
        check_envelope(ok, 2, "config.get.result", true, NULL, NULL, "eight levels");
        cJSON_Delete(ok);
    }
    check_only_callback_ran(CB_CONFIG_GET, "eight levels");
    frame_reset();

    nested_request(boundary, sizeof(boundary), 9);
    resp = run_request(boundary, "nine levels");
    if (resp != NULL) {
        check_error_event(resp, 0, "nine levels");
        cJSON_Delete(resp);
    }
    check_only_callback_ran(-1, "nine levels");
    frame_reset();
}

static void test_envelope_shape_edges(void)
{
    static const struct {
        const char *text;
        double id;
        const char *op;
        const char *code;
        const char *message;
    } cases[] = {
        /* data non-object: INVALID_MESSAGE response still carrying the id */
        {"{\"id\":9,\"op\":\"config.set\",\"data\":[1,2]}", 9, "config.set.result",
         "INVALID_MESSAGE", "data must be an object"},
        /* extra top-level keys are accepted */
        {"{\"id\":10,\"op\":\"device.info.get\",\"data\":{},\"extra\":\"x\"}", 10,
         "device.info.get.result", NULL, NULL},
        /* an op already in .result form is not suffixed twice */
        {"{\"id\":11,\"op\":\"custom.op.result\",\"data\":{}}", 11, "custom.op.result",
         "UNSUPPORTED_OPERATION", "operation is not supported"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cJSON *resp = run_request(cases[i].text, "shape-edges");

        if (resp != NULL) {
            if (i == 0) {
                CHECK(cJSON_GetObjectItemCaseSensitive(resp, "event") == NULL, "shape-edges",
                      "an attributable id must produce a response, not an event");
            }
            if (i == 1) {
                CHECK(s_record.calls[CB_DEVICE_INFO] == 1, "shape-edges",
                      "device_info must run once despite the extra key");
            }
            check_envelope(resp, cases[i].id, cases[i].op, cases[i].code == NULL, cases[i].code,
                           cases[i].message, "shape-edges");
            if (i == 0) {
                check_only_callback_ran(-1, "shape-edges");
            }
            cJSON_Delete(resp);
        }
        frame_reset();
    }
}

static void test_long_unknown_op_does_not_overflow(void)
{
    char op[301];
    char request[380];
    char want[64];
    cJSON *resp;

    memset(op, 'z', sizeof(op) - 1);
    op[sizeof(op) - 1] = '\0';
    snprintf(request, sizeof(request), "{\"id\":12,\"op\":\"%s\",\"data\":{}}", op);
    memset(want, 'z', 56);
    want[56] = '\0';
    strcat(want, ".result");
    resp = run_request(request, "long-op");
    if (resp != NULL) {
        check_envelope(resp, 12, want, false, "UNSUPPORTED_OPERATION", "operation is not supported",
                       "long-op");
        cJSON_Delete(resp);
    }
    frame_reset();
}

static void test_protocol_error_event_shape_and_seq(void)
{
    ct_prov_session_init(&s_session);

    for (int call = 0; call < 2; call++) {
        uint16_t len = ct_prov_dispatch_protocol_error(&s_session, CTPROV_ERR_INVALID_MESSAGE,
                                                       "fragment reassembly timeout", s_out,
                                                       OUT_CAP);
        CHECK(len > 0, k_env_event_protocol_error.id, "event must render (call %d)", call);
        cJSON *resp = len > 0 ? parse_response(s_out, len, k_env_event_protocol_error.id) : NULL;
        if (resp != NULL) {
            const cJSON *message = cJSON_GetObjectItemCaseSensitive(
                cJSON_GetObjectItemCaseSensitive(resp, "data"), "message");
            check_error_event(resp, call, k_env_event_protocol_error.id);
            CHECK(cJSON_IsString(message) &&
                      strcmp(message->valuestring, "fragment reassembly timeout") == 0,
                  k_env_event_protocol_error.id, "event message must be carried through");
            CHECK(resp->child != NULL && resp->child->next != NULL &&
                      resp->child->next->next != NULL && resp->child->next->next->next == NULL,
                  k_env_event_protocol_error.id,
                  "event must carry exactly the vector's seq/event/data keys");
        }
        cJSON_Delete(resp);
    }
}

static void test_null_callback_answers_unsupported(void)
{
    static const struct {
        const char *text;
        double id;
        const char *op;
    } cases[] = {
        {"{\"id\":30,\"op\":\"communication.scan\",\"data\":{\"section\":\"wifi\"}}", 30,
         "communication.scan.result"},
        {"{\"id\":31,\"op\":\"config.set\",\"data\":{}}", 31, "config.set.result"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        cJSON *resp = run_request_ex(cases[i].text, "null-callback", CTPROV_OK, NULL, true);

        if (resp != NULL) {
            check_envelope(resp, cases[i].id, cases[i].op, false, "UNSUPPORTED_OPERATION",
                           "operation is not supported", "null-callback");
            cJSON_Delete(resp);
        }
        CHECK(s_record.calls[CB_SCAN] == 0 && s_record.calls[CB_CONFIG_SET] == 0, "null-callback",
              "a NULL callback must never be called");
        frame_reset();
    }
}

static void test_output_capacity_contract(void)
{
    static const char *const req = "{\"id\":1,\"op\":\"device.info.get\",\"data\":{}}";

    frame_reset();
    uint16_t len = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)req,
                                            (uint16_t)strlen(req), s_out, OUT_CAP, NULL);
    CHECK(len > 0 && len < OUT_CAP - 1, "out-cap", "response must render");
    if (len == 0 || len >= OUT_CAP - 1) {
        frame_reset();
        return;
    }
    s_out[len] = '\0';
    CHECK((size_t)len == strlen((const char *)s_out), "out-cap",
          "returned length must equal the JSON length");

    memset(s_out, 0xA5, sizeof(s_out));
    uint16_t exact = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)req,
                                              (uint16_t)strlen(req), s_out, len, NULL);
    CHECK(exact == len, "out-cap", "a cap exactly equal to the length must work");
    CHECK(s_out[len] == 0xA5, "out-cap", "nothing may be written beyond out_cap");

    memset(s_out, 0xA5, sizeof(s_out));
    uint16_t tight = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)req,
                                              (uint16_t)strlen(req), s_out, (uint16_t)(len - 1), NULL);
    CHECK(tight > 0, "out-cap", "the INTERNAL_ERROR fallback must fit");
    cJSON *resp = tight > 0 ? parse_response(s_out, tight, "out-cap") : NULL;
    if (resp != NULL) {
        check_envelope(resp, 1, "device.info.get.result", false, "INTERNAL_ERROR",
                       "response does not fit", "out-cap");
        cJSON_Delete(resp);
    }
    CHECK(tight < OUT_CAP && s_out[tight] == 0xA5, "out-cap",
          "the fallback must not write beyond what it returns");

    uint16_t none = ct_prov_dispatch_request(&s_session, &s_backend, (const uint8_t *)req,
                                             (uint16_t)strlen(req), s_out, 8, NULL);
    CHECK(none == 0, "out-cap", "when even the fallback does not fit the return must be 0");
    frame_reset();
}

int main(void)
{
    test_request_vectors_dispatch();
    test_backend_argument_capture();
    test_invalid_vectors_render_error_events();
    test_unknown_op_answers_unsupported();
    test_error_vectors();
    test_id_boundaries_accepted();
    test_bad_shapes_render_error_events();
    test_deep_nesting_is_refused_before_parsing();
    test_envelope_shape_edges();
    test_long_unknown_op_does_not_overflow();
    test_protocol_error_event_shape_and_seq();
    test_null_callback_answers_unsupported();
    test_output_capacity_contract();
    return harness_report("dispatch");
}
