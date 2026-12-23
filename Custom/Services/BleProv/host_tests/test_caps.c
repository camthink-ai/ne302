/*
 * communication.capabilities of ble_prov_config.c: the sections of this unit
 * and the promise the declaration makes to config.set.
 *
 * Which networks a unit has is what the communication service reports as
 * available (fake.available_types). The build only bounds it: a build
 * without the code for an interface never has that network.
 */
#include <stdio.h>
#include <string.h>

#include "config_test_util.h"
#include "ct_prov_vectors.h"
#include "fake_backend.h"
#include "harness.h"

/// @brief A valid payload carrying every field the section declares.
static const struct {
    const char *name;
    const char *json;
} k_full_payloads[] = {
    {"wifi", PAYLOAD_WIFI_ALL},
    {"cellular", PAYLOAD_CELLULAR_ALL},
    {"halow", PAYLOAD_HALOW_ALL},
    {"ethernet", PAYLOAD_ETH_STATIC},
    {"comm", PAYLOAD_COMM_WIFI},
    {"mqtt", PAYLOAD_MQTT_ALL},
    {"webhook", PAYLOAD_WEBHOOK_ALL},
};

/// @brief The network sections, in declaration order.
static const struct {
    const char *name;
    communication_type_t type;
    const char *fields;    ///< comma separated
} k_networks[] = {
    {"wifi", COMM_TYPE_WIFI, "ssid,password,bssid"},
    {"cellular", COMM_TYPE_CELLULAR, "apn,username,password,pin,auth,roaming"},
    {"halow", COMM_TYPE_HALOW, "ssid,password,country"},
    {"ethernet", COMM_TYPE_POE, "ip_mode,ip,gateway,netmask"},
};

#define NETWORK_COUNT (sizeof(k_networks) / sizeof(k_networks[0]))
#define NETWORK_BIT(type) (1u << (type))

/// @brief Which networks a unit has: none while the communication service
///        reports none, Wi-Fi on its own, and Wi-Fi with each of the other
///        modules.
static const uint32_t k_units[] = {
    0,
    NETWORK_BIT(COMM_TYPE_WIFI),
    NETWORK_BIT(COMM_TYPE_WIFI) | NETWORK_BIT(COMM_TYPE_CELLULAR),
    NETWORK_BIT(COMM_TYPE_WIFI) | NETWORK_BIT(COMM_TYPE_HALOW),
    NETWORK_BIT(COMM_TYPE_WIFI) | NETWORK_BIT(COMM_TYPE_POE),
    NETWORK_BIT(COMM_TYPE_WIFI) | NETWORK_BIT(COMM_TYPE_CELLULAR) | NETWORK_BIT(COMM_TYPE_HALOW) |
        NETWORK_BIT(COMM_TYPE_POE),
};

/// @brief Every section of the config schema.
static const char *const k_schema_sections[] = {"wifi", "cellular", "halow", "ethernet", "comm", "mqtt", "webhook"};

static const char *full_payload(const char *name)
{
    for (size_t i = 0; i < sizeof(k_full_payloads) / sizeof(k_full_payloads[0]); i++) {
        if (strcmp(k_full_payloads[i].name, name) == 0) {
            return k_full_payloads[i].json;
        }
    }
    return NULL;
}

static bool has_network(communication_type_t type)
{
    return (fake.available_types & NETWORK_BIT(type)) != 0;
}

/// @brief How many networks the unit has.
static unsigned network_count(void)
{
    unsigned count = 0;

    for (size_t i = 0; i < NETWORK_COUNT; i++) {
        count += has_network(k_networks[i].type) ? 1U : 0U;
    }
    return count;
}

/// @brief Whether the unit has more than one network to use.
static bool has_a_choice(void)
{
    return network_count() >= 2U;
}

/// @brief Give the fake unit the networks of a scenario. What the build has
///        no code for is left out.
static void unit_is(size_t scenario)
{
    fake_reset();
    fake.available_types &= k_units[scenario];
}

/// @brief Compare a comma separated field list with the declared one, in order.
static void expect_fields(const cJSON *section, const char *csv, const char *ctx)
{
    char list[160];
    const cJSON *item = (item_of(section, "fields") != NULL) ? item_of(section, "fields")->child : NULL;
    int position = 0;

    snprintf(list, sizeof(list), "%s", csv);
    for (char *field = strtok(list, ","); field != NULL; field = strtok(NULL, ",")) {
        CHECK(item != NULL && cJSON_IsString(item) && strcmp(item->valuestring, field) == 0, ctx,
              "field %d should be %s", position, field);
        if (item == NULL) {
            return;
        }
        position++;
        item = item->next;
    }
    CHECK(item == NULL, ctx, "no field is declared after %s", csv);
}

static void declares_each_network_the_unit_has(void)
{
    const char *ctx = "capabilities.networks";

    for (size_t scenario = 0; scenario < sizeof(k_units) / sizeof(k_units[0]); scenario++) {
        config_call_t call;
        unsigned expected = 0;

        unit_is(scenario);
        expected = network_count();
        call = caps_call();
        expect_ok(&call, ctx);
        for (size_t i = 0; i < NETWORK_COUNT; i++) {
            cJSON *section = caps_section(&call, k_networks[i].name);
            cJSON *scannable = (section != NULL) ? item_of(section, "scannable") : NULL;
            bool present = has_network(k_networks[i].type);

            // a network is declared when the unit has it, and only then
            CHECK((section != NULL) == present, ctx, "unit 0x%X: %s is %sdeclared", k_units[scenario], k_networks[i].name,
                  present ? "" : "not ");
            if (section == NULL) {
                continue;
            }
            CHECK(cJSON_IsTrue(item_of(section, "configurable")), ctx, "%s is configurable", k_networks[i].name);
            CHECK(strcmp(item_of(section, "kind")->valuestring, "network") == 0, ctx, "kind of %s", k_networks[i].name);
            CHECK(has_network(COMM_TYPE_WIFI) && (strcmp(k_networks[i].name, "wifi") == 0)
                      ? (scannable != NULL && cJSON_IsTrue(scannable))
                      : (scannable == NULL),
                  ctx, "scannable flag of %s", k_networks[i].name);
            expect_fields(section, k_networks[i].fields, ctx);
        }
        // Nothing else but the services and, with a second network, the selector
        CHECK((unsigned)cJSON_GetArraySize(item_of(call.data, "sections")) == expected + 2U + (has_a_choice() ? 1U : 0U),
              ctx, "unit 0x%X: %d sections declared, want %u", k_units[scenario],
              cJSON_GetArraySize(item_of(call.data, "sections")), expected + 2U + (has_a_choice() ? 1U : 0U));
        CHECK(caps_section(&call, "mqtt") != NULL && caps_section(&call, "webhook") != NULL, ctx,
              "unit 0x%X: the services are declared whatever the unit has", k_units[scenario]);
        call_free(&call);
    }
}

static void declares_comm_only_when_a_second_network_can_be_chosen(void)
{
    const char *ctx = "capabilities.comm";

    for (size_t scenario = 0; scenario < sizeof(k_units) / sizeof(k_units[0]); scenario++) {
        config_call_t call;
        cJSON *comm;

        unit_is(scenario);
        call = caps_call();
        comm = caps_section(&call, "comm");
        // With one network there is nothing to choose: the selector would
        // offer networks the unit does not have
        if (has_a_choice()) {
            CHECK(comm != NULL, ctx, "unit 0x%X: comm is declared with %u networks", k_units[scenario], network_count());
        } else {
            CHECK(comm == NULL, ctx, "unit 0x%X: comm is not declared with %u network(s)", k_units[scenario],
                  network_count());
        }
        if (comm != NULL) {
            CHECK(cJSON_IsTrue(item_of(comm, "configurable")), ctx, "comm is configurable");
            CHECK(strcmp(item_of(comm, "kind")->valuestring, "selector") == 0, ctx, "kind of comm");
            CHECK(item_of(comm, "scannable") == NULL, ctx, "comm is not scannable");
            expect_fields(comm, "type", ctx);
        }
        call_free(&call);
    }
}

static void reports_the_active_network(void)
{
    const char *ctx = "capabilities.current";
    static const struct {
        communication_type_t type;
        const char *network;    ///< NULL: no active network
    } rows[] = {
        {COMM_TYPE_WIFI, "wifi"},
        {COMM_TYPE_CELLULAR, "cellular"},
        {COMM_TYPE_HALOW, "halow"},
        {COMM_TYPE_POE, "ethernet"},
        {COMM_TYPE_NONE, NULL},
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fake.current_type = rows[i].type;

        config_call_t call = caps_call();
        cJSON *current = item_of(call.data, "current");
        cJSON *network = item_of(current, "network");

        CHECK(cJSON_GetArraySize(current) == 1, ctx, "current has one key for type %u", (unsigned)rows[i].type);
        if (rows[i].network == NULL) {
            CHECK(cJSON_IsNull(network), ctx, "no network for type %u", (unsigned)rows[i].type);
        } else {
            CHECK(cJSON_IsString(network) && strcmp(network->valuestring, rows[i].network) == 0, ctx, "network %s",
                  rows[i].network);
        }
        call_free(&call);
    }
}

static void agrees_with_the_golden_ne301_shape(void)
{
    // The vector holds the shape of the protocol documentation, that of a
    // unit with every module. This firmware declares everything it lists
    // except webhook.header, and declares a configurable Ethernet section
    // with static IP fields instead of a read-only one. A section belongs
    // to the answer only when the unit has what it configures.
    const char *ctx = "env-resp-capabilities-ne301";
    cJSON *vector = harness_json_parse(k_env_resp_capabilities_ne301.json_text, ctx);
    config_call_t call = caps_call();
    const cJSON *documented = NULL;

    cJSON_ArrayForEach(documented, item_of(item_of(vector, "data"), "sections")) {
        const char *name = item_of(documented, "name")->valuestring;
        cJSON *actual = caps_section(&call, name);
        const cJSON *field = NULL;
        bool expected = true;

        if (strcmp(name, "cellular") == 0) {
            expected = has_network(COMM_TYPE_CELLULAR);
        } else if (strcmp(name, "halow") == 0) {
            expected = has_network(COMM_TYPE_HALOW);
        } else if (strcmp(name, "ethernet") == 0) {
            expected = has_network(COMM_TYPE_POE);
        } else if (strcmp(name, "comm") == 0) {
            expected = has_a_choice();
        }
        CHECK((actual != NULL) == expected, ctx, "section %s is %sdeclared", name, expected ? "" : "not ");
        if (actual == NULL) {
            continue;
        }
        CHECK(strcmp(item_of(actual, "kind")->valuestring, item_of(documented, "kind")->valuestring) == 0, ctx,
              "kind of %s", name);
        cJSON_ArrayForEach(field, item_of(documented, "fields")) {
            bool header = (strcmp(name, "webhook") == 0) && (strcmp(field->valuestring, "header") == 0);

            CHECK(caps_has_field(actual, field->valuestring) != header, ctx, "field %s.%s is %sdeclared", name,
                  field->valuestring, header ? "" : "not ");
        }
    }

    cJSON *ethernet = caps_section(&call, "ethernet");

    CHECK((ethernet != NULL) == has_network(COMM_TYPE_POE), ctx, "ethernet is declared when the unit has it");
    if (ethernet != NULL) {
        CHECK(cJSON_IsTrue(item_of(ethernet, "configurable")), ctx, "ethernet is configurable");
        expect_fields(ethernet, "ip_mode,ip,gateway,netmask", ctx);
    }
    call_free(&call);
    cJSON_Delete(vector);
}

static void accepts_every_field_it_declares(void)
{
    const char *ctx = "declared fields";
    config_call_t caps = caps_call();
    cJSON *section = NULL;

    cJSON_ArrayForEach(section, item_of(caps.data, "sections")) {
        const char *name = item_of(section, "name")->valuestring;
        const char *payload = full_payload(name);

        CHECK(payload != NULL, ctx, "no full payload for %s", name);
        if (payload == NULL) {
            continue;
        }
        char json[400];

        snprintf(json, sizeof(json), "{\"%s\":%s}", name, payload);
        config_call_t set = set_call(json, name);

        expect_ok(&set, name);
        CHECK(cJSON_GetArraySize(item_of(set.data, "stored")) == 1, name, "stored holds %s", name);
        call_free(&set);
    }
    call_free(&caps);
}

static void declared_networks_are_valid_comm_types(void)
{
    const char *ctx = "comm.type";

    for (size_t scenario = 0; scenario < sizeof(k_units) / sizeof(k_units[0]); scenario++) {
        config_call_t caps;
        cJSON *section = NULL;

        unit_is(scenario);
        // with one network there is no comm section to switch with
        if (!has_a_choice()) {
            continue;
        }
        caps = caps_call();
        cJSON_ArrayForEach(section, item_of(caps.data, "sections")) {
            cJSON *kind = item_of(section, "kind");

            if (!cJSON_IsString(kind) || strcmp(kind->valuestring, "network") != 0) {
                continue;
            }
            char json[80];

            snprintf(json, sizeof(json), "{\"comm\":{\"type\":\"%s\"}}", item_of(section, "name")->valuestring);
            config_call_t set = set_call(json, ctx);

            expect_ok(&set, json);
            call_free(&set);
        }
        call_free(&caps);
    }
}

static void declares_no_network_when_the_service_cannot_say(void)
{
    const char *ctx = "capabilities.service";
    char json[400];
    config_call_t caps;

    // The communication service cannot say which networks the unit has
    fake.fail_code = AICAM_ERROR_NOT_INITIALIZED;
    snprintf(fake.fail_token, sizeof(fake.fail_token), "available_modules");
    caps = caps_call();

    expect_ok(&caps, ctx);
    for (size_t i = 0; i < NETWORK_COUNT; i++) {
        CHECK(caps_section(&caps, k_networks[i].name) == NULL, ctx, "%s is not declared", k_networks[i].name);
    }
    CHECK(caps_section(&caps, "comm") == NULL, ctx, "comm is not declared");
    CHECK(caps_section(&caps, "mqtt") != NULL && caps_section(&caps, "webhook") != NULL, ctx, "the services are declared");
    call_free(&caps);

    // and nothing that needs a network can be written (the fault is a
    // one-shot in the fake: the service still cannot say)
    snprintf(fake.fail_token, sizeof(fake.fail_token), "available_modules");
    snprintf(json, sizeof(json), "{\"wifi\":%s}", PAYLOAD_WIFI_ALL);
    config_call_t set = set_call(json, ctx);

    expect_error(&set, CTPROV_ERR_SECTION_NOT_SUPPORTED, ctx);
    call_free(&set);
    CHECK(calls_total() == 0, ctx, "the refused section reached the device services");
}

static void declares_exactly_the_writable_sections(void)
{
    const char *ctx = "declared sections";

    for (size_t scenario = 0; scenario < sizeof(k_units) / sizeof(k_units[0]); scenario++) {
        config_call_t caps;

        unit_is(scenario);
        caps = caps_call();
        for (size_t i = 0; i < sizeof(k_schema_sections) / sizeof(k_schema_sections[0]); i++) {
            const char *name = k_schema_sections[i];
            char json[400];

            snprintf(json, sizeof(json), "{\"%s\":%s}", name, full_payload(name));
            config_call_t set = set_call(json, name);

            // a section the capabilities leave out cannot be written, and vice versa
            if (caps_section(&caps, name) != NULL) {
                expect_ok(&set, name);
            } else {
                expect_error(&set, CTPROV_ERR_SECTION_NOT_SUPPORTED, name);
                CHECK(calls_total() == 0, ctx, "unit 0x%X: the refused section %s reached the device services",
                      k_units[scenario], name);
            }
            call_free(&set);
            unit_is(scenario);
        }
        call_free(&caps);
    }
}

static void comm_type_takes_the_networks_of_the_unit_only(void)
{
    const char *ctx = "comm.type";
    // spellings outside the list of config schema section 7
    static const char *const aliases[] = {"wlan", "hw", "4g", "lte", "poe", "eth", "WiFi", ""};

    for (size_t scenario = 0; scenario < sizeof(k_units) / sizeof(k_units[0]); scenario++) {
        for (size_t i = 0; i < NETWORK_COUNT; i++) {
            char json[64];

            unit_is(scenario);
            snprintf(json, sizeof(json), "{\"comm\":{\"type\":\"%s\"}}", k_networks[i].name);
            config_call_t set = set_call(json, ctx);

            if (!has_a_choice()) {
                // nothing to choose from: the section itself is not declared
                expect_error(&set, CTPROV_ERR_SECTION_NOT_SUPPORTED, json);
            } else if (has_network(k_networks[i].type)) {
                expect_ok(&set, json);
                CHECK(calls_total() == 1, json, "one preferred type stored");
            } else {
                // a network the unit does not have cannot be switched to
                expect_error(&set, CTPROV_ERR_INVALID_ARGUMENT, json);
                CHECK(calls_total() == 0, json, "nothing stored for a network the unit does not have");
            }
            call_free(&set);
        }
    }
    unit_is(0);
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        char json[64];

        snprintf(json, sizeof(json), "{\"comm\":{\"type\":\"%s\"}}", aliases[i]);
        config_call_t set = set_call(json, ctx);

        expect_error(&set, has_a_choice() ? CTPROV_ERR_INVALID_ARGUMENT : CTPROV_ERR_SECTION_NOT_SUPPORTED, json);
        call_free(&set);
    }
    CHECK(calls_total() == 0, ctx, "no alias reached the device services");
}

void test_caps(void)
{
    fake_reset();
    declares_each_network_the_unit_has();
    fake_reset();
    declares_comm_only_when_a_second_network_can_be_chosen();
    fake_reset();
    declares_no_network_when_the_service_cannot_say();
    fake_reset();
    reports_the_active_network();
    fake_reset();
    agrees_with_the_golden_ne301_shape();
    fake_reset();
    accepts_every_field_it_declares();
    fake_reset();
    declared_networks_are_valid_comm_types();
    declares_exactly_the_writable_sections();
    comm_type_takes_the_networks_of_the_unit_only();
    fake_reset();
}
