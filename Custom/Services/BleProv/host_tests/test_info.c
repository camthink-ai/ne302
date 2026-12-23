/*
 * device.info.get of ble_prov_config.c: the required fields, the power
 * source, and how the CT-Prov device name is chosen.
 */
#include <stdio.h>
#include <string.h>

#include "config_test_util.h"
#include "ct_prov_vectors.h"
#include "fake_backend.h"
#include "fake_internal.h"
#include "harness.h"
#include "version.h"

static void has_the_required_fields(void)
{
    const char *ctx = "device.info";
    config_call_t call = info_call();
    char expected[240];

    expect_ok(&call, ctx);
    snprintf(expected, sizeof(expected),
             "{\"device_name\":\"NE302-2A3539\",\"serial_number\":\"SN-TEST-0001\",\"model\":\"NE302\","
             "\"firmware\":\"%s\",\"power\":[\"external\"],\"protocol_version\":1}",
             FW_VERSION_STRING);
    expect_data(&call, expected, ctx);

    cJSON *version = item_of(call.data, "protocol_version");

    CHECK(cJSON_IsNumber(version) && version->valuedouble == (double)(int)version->valuedouble, ctx,
          "protocol_version is an integer");
    call_free(&call);
}

static void reports_one_power_source(void)
{
    const char *ctx = "device.info.power";
    static const struct {
        const char *supply;
        uint32_t connected;
        const char *expected;
    } rows[] = {
        {"battery", 0, "[\"battery\"]"},
        {"battery", 1u << COMM_TYPE_POE, "[\"battery\"]"},
        {"external", 1u << COMM_TYPE_POE, "[\"poe\"]"},
        {"external", (1u << COMM_TYPE_WIFI) | (1u << COMM_TYPE_CELLULAR), "[\"external\"]"},
        {"", 0, "[\"external\"]"},
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fake_copy_text(fake.power_supply_type, sizeof(fake.power_supply_type), rows[i].supply);
        fake.connected_types = rows[i].connected;

        config_call_t call = info_call();
        char *power = harness_json_print(item_of(call.data, "power"), ctx);

        CHECK(power != NULL && strcmp(power, rows[i].expected) == 0, ctx, "supply '%s': got %s, want %s",
              rows[i].supply, (power != NULL) ? power : "(null)", rows[i].expected);
        cJSON_free(power);
        call_free(&call);
    }
}

static void name_follows_the_stored_name_when_it_fits(void)
{
    const char *ctx = "device name";
    char name[24];
    static const struct {
        const char *stored;
        const char *mac;
        const char *expected;
    } rows[] = {
        {"NE302-ABCDEF", "02:35:39:2A:35:39", "NE302-ABCDEF"},
        {"office cam", "02:35:39:2A:35:39", "NE302-2A3539"},
        {"NE302-abc123", "02:35:39:2A:35:39", "NE302-2A3539"},
        {"NE302-2A353", "02:35:39:2A:35:39", "NE302-2A3539"},
        {"", "02:35:39:2a:35:39", "NE302-2A3539"},
        {"", "00:11:22:33:44:55", "NE302-334455"},
        {"", "", "NE302-000000"},
        {"", "02:35:39", "NE302-000000"},
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fake_copy_text(fake.device_name, sizeof(fake.device_name), rows[i].stored);
        fake_copy_text(fake.mac_address, sizeof(fake.mac_address), rows[i].mac);
        ble_prov_config_device_name(name, sizeof(name));
        CHECK(strcmp(name, rows[i].expected) == 0, ctx, "stored '%s', mac '%s': got %s, want %s", rows[i].stored,
              rows[i].mac, name, rows[i].expected);
    }
}

static void name_of_a_renamed_device_keeps_the_model(void)
{
    // A stored name is only this device's CT-Prov name when its prefix is the
    // model of device.info and its suffix is the address suffix the
    // advertisement carries (protocol section 15).
    const char *ctx = "device name of a renamed device";
    static const struct {
        const char *stored;
        const char *expected;
    } rows[] = {
        {"NE302-ABCDEF", "NE302-ABCDEF"},
        {"NE301-ABCDEF", "NE302-2A3539"},
        {"CAM01-ABCDEF", "NE302-2A3539"},
        {"NE302-GHIJKL", "NE302-2A3539"},
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fake_copy_text(fake.device_name, sizeof(fake.device_name), rows[i].stored);
        config_call_t call = info_call();

        CHECK(strcmp(call_string(&call, "device_name"), rows[i].expected) == 0, ctx, "stored '%s': device.info reports %s, want %s",
              rows[i].stored, call_string(&call, "device_name"), rows[i].expected);
        CHECK(strcmp(call_string(&call, "model"), "NE302") == 0, ctx, "the model stays NE302");
        call_free(&call);
    }
}

static void answers_when_the_device_info_cannot_be_read(void)
{
    const char *ctx = "device.info unreadable";
    char name[24];

    fake.info_read_result = AICAM_ERROR_NOT_INITIALIZED;
    ble_prov_config_device_name(name, sizeof(name));
    CHECK(strcmp(name, "NE302-000000") == 0, ctx, "name falls back to %s", name);

    config_call_t call = info_call();
    char expected[240];

    snprintf(expected, sizeof(expected),
             "{\"device_name\":\"NE302-000000\",\"serial_number\":\"\",\"model\":\"NE302\",\"firmware\":\"%s\","
             "\"power\":[\"external\"],\"protocol_version\":1}",
             FW_VERSION_STRING);
    expect_data(&call, expected, ctx);
    call_free(&call);
}

static void agrees_with_the_golden_ne301_shape(void)
{
    const char *ctx = "env-resp-device-info-ne301";
    cJSON *vector = harness_json_parse(k_env_resp_device_info_ne301.json_text, ctx);
    cJSON *documented = item_of(vector, "data");
    config_call_t call = info_call();
    const cJSON *item = NULL;

    cJSON_ArrayForEach(item, documented) {
        CHECK(item_of(call.data, item->string) != NULL, ctx, "field %s is reported", item->string);
    }
    CHECK(cJSON_GetArraySize(call.data) == cJSON_GetArraySize(documented), ctx, "%d fields, the documentation has %d",
          cJSON_GetArraySize(call.data), cJSON_GetArraySize(documented));
    CHECK(strcmp(call_string(&call, "model"), BLE_PROV_MODEL_NAME) == 0, ctx, "model");
    call_free(&call);
    cJSON_Delete(vector);
}

void test_info(void)
{
    fake_reset();
    has_the_required_fields();
    reports_one_power_source();
    fake_reset();
    name_follows_the_stored_name_when_it_fits();
    fake_reset();
    name_of_a_renamed_device_keeps_the_model();
    fake_reset();
    answers_when_the_device_info_cannot_be_read();
    fake_reset();
    agrees_with_the_golden_ne301_shape();
}
