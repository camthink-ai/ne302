#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_test_util.h"
#include "fake_backend.h"
#include "harness.h"

static config_call_t call_start(void)
{
    config_call_t call;

    memset(&call.result, 0, sizeof(call.result));
    call.data = cJSON_CreateObject();
    return call;
}

config_call_t caps_call(void)
{
    config_call_t call = call_start();

    ble_prov_config_capabilities(call.data, &call.result);
    return call;
}

config_call_t info_call(void)
{
    config_call_t call = call_start();

    ble_prov_config_device_info(call.data, &call.result);
    return call;
}

config_call_t get_call(void)
{
    config_call_t call = call_start();

    ble_prov_config_get(call.data, &call.result);
    return call;
}

config_call_t scan_call(const char *section, const char *cursor)
{
    config_call_t call = call_start();

    ble_prov_config_scan(section, cursor, call.data, &call.result);
    return call;
}

config_call_t set_call(const char *sections_json, const char *ctx)
{
    config_call_t call = call_start();
    cJSON *sections = harness_json_parse(sections_json, ctx);

    if (sections != NULL) {
        ble_prov_config_set(sections, call.data, &call.result);
    }
    cJSON_Delete(sections);
    return call;
}

void call_free(config_call_t *call)
{
    cJSON_Delete(call->data);
    call->data = NULL;
}

cJSON *item_of(const cJSON *parent, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(parent, key);
}

const char *call_string(const config_call_t *call, const char *key)
{
    cJSON *item = item_of(call->data, key);

    return cJSON_IsString(item) ? item->valuestring : "";
}

cJSON *caps_section(const config_call_t *call, const char *name)
{
    cJSON *section = NULL;

    cJSON_ArrayForEach(section, item_of(call->data, "sections")) {
        cJSON *item = item_of(section, "name");

        if (cJSON_IsString(item) && strcmp(item->valuestring, name) == 0) {
            return section;
        }
    }
    return NULL;
}

bool caps_has_field(const cJSON *section, const char *field)
{
    const cJSON *item = NULL;

    cJSON_ArrayForEach(item, item_of(section, "fields")) {
        if (cJSON_IsString(item) && strcmp(item->valuestring, field) == 0) {
            return true;
        }
    }
    return false;
}

bool same_keys(const cJSON *a, const cJSON *b)
{
    const cJSON *item = NULL;

    if (cJSON_GetArraySize(a) != cJSON_GetArraySize(b)) {
        return false;
    }
    cJSON_ArrayForEach(item, a) {
        if (cJSON_GetObjectItemCaseSensitive(b, item->string) == NULL) {
            return false;
        }
    }
    return true;
}

bool section_declared(const char *name)
{
    config_call_t caps = caps_call();
    bool declared = (caps_section(&caps, name) != NULL);

    call_free(&caps);
    return declared;
}

const char *section_of_json(const char *json)
{
    static char name[40];
    cJSON *sections = cJSON_Parse(json);

    name[0] = '\0';
    if (sections != NULL && sections->child != NULL && sections->child->string != NULL) {
        snprintf(name, sizeof(name), "%s", sections->child->string);
    }
    cJSON_Delete(sections);
    return name;
}

uint32_t calls_total(void)
{
    uint32_t count = 0;

    while (fake_call(count)[0] != '\0') {
        count++;
    }
    return count;
}

uint32_t call_index(const char *text)
{
    for (uint32_t i = 0; fake_call(i)[0] != '\0'; i++) {
        if (strcmp(fake_call(i), text) == 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

void expect_ok(const config_call_t *call, const char *ctx)
{
    CHECK(call->result.code == CTPROV_OK, ctx, "expected success, got %s: %s",
          ct_prov_err_name(call->result.code), call->result.message);
}

void expect_error(const config_call_t *call, ct_prov_err_t code, const char *ctx)
{
    CHECK(call->result.code == code, ctx, "expected %s, got %s: %s", ct_prov_err_name(code),
          ct_prov_err_name(call->result.code), call->result.message);
}

void expect_data(const config_call_t *call, const char *json, const char *ctx)
{
    char *text = harness_json_print(call->data, ctx);

    if (text != NULL) {
        harness_json_equal(text, json, ctx);
        cJSON_free(text);
    }
}
