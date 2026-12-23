/*
 * config.set of ble_prov_config.c: what a request stores, what it leaves
 * alone, and every reason it is refused.
 */
#include <stdio.h>
#include <string.h>

#include "config_test_util.h"
#include "ct_prov_vectors.h"
#include "fake_backend.h"
#include "fake_internal.h"
#include "harness.h"

#define CELLULAR_APN_ONLY "{\"apn\":\"cmiot.iot\"}"
#define MQTT_HEAD "{\"enable\":false,\"host\":\"h\",\"port\":1883"
#define MQTT_MIN MQTT_HEAD "}"
#define WIFI_SSID_ONLY "{\"ssid\":\"Office\"}"

/// @brief Requests that must be answered with INVALID_ARGUMENT.
static const char *const k_invalid[] = {
    "{\"wifi\":{}}",
    "{\"wifi\":{\"ssid\":\"\"}}",
    "{\"wifi\":{\"ssid\":5}}",
    "{\"wifi\":{\"ssid\":\"Office\",\"password\":\"short\"}}",
    "{\"wifi\":{\"ssid\":\"Office\",\"password\":12345678}}",
    "{\"wifi\":{\"ssid\":\"Office\",\"bssid\":\"AA-BB-CC-DD-EE-FF\"}}",
    "{\"wifi\":{\"ssid\":\"Office\",\"bssid\":\"AA:BB:CC:DD:EE\"}}",
    "{\"wifi\":{\"ssid\":\"Office\",\"bssid\":\"AA:BB:CC:DD:EE:GG\"}}",
    "{\"cellular\":{\"apn\":\"cmiot.iot\",\"pin\":\"123\"}}",
    "{\"cellular\":{\"apn\":\"cmiot.iot\",\"pin\":\"123456789\"}}",
    "{\"cellular\":{\"apn\":\"cmiot.iot\",\"pin\":\"12a4\"}}",
    "{\"cellular\":{\"apn\":\"cmiot.iot\",\"auth\":\"mschap\"}}",
    "{\"cellular\":{\"apn\":\"cmiot.iot\",\"roaming\":\"yes\"}}",
    "{\"halow\":{}}",
    "{\"halow\":{\"ssid\":\"CT-HaLow\",\"password\":\"short\"}}",
    "{\"halow\":{\"ssid\":\"CT-HaLow\",\"country\":\"FR\"}}",
    "{\"halow\":{\"ssid\":\"CT-HaLow\",\"country\":\"CHN\"}}",
    "{\"halow\":{\"ssid\":\"CT-HaLow\",\"country\":86}}",
    "{\"ethernet\":{}}",
    "{\"ethernet\":{\"ip_mode\":\"static\"}}",
    "{\"ethernet\":{\"ip_mode\":\"dhcp\",\"ip\":\"192.168.1.2\"}}",
    "{\"ethernet\":{\"ip_mode\":\"static\",\"ip\":\"999.1.1.1\",\"gateway\":\"192.168.1.1\","
    "\"netmask\":\"255.255.255.0\"}}",
    "{\"ethernet\":{\"ip_mode\":\"static\",\"ip\":\"192.168.1.256\",\"gateway\":\"192.168.1.1\","
    "\"netmask\":\"255.255.255.0\"}}",
    "{\"ethernet\":{\"ip_mode\":\"auto\"}}",
    "{\"comm\":{}}",
    "{\"comm\":{\"type\":\"bluetooth\"}}",
    "{\"comm\":{\"type\":\"\"}}",
    "{\"mqtt\":{\"host\":\"h\",\"port\":1}}",
    "{\"mqtt\":{\"enable\":true,\"port\":1}}",
    "{\"mqtt\":{\"enable\":true,\"host\":\"h\"}}",
    "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":0}}",
    "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":65536}}",
    "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":1e30}}",
    "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":\"1883\"}}",
    "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":1883.5}}",
    "{\"mqtt\":{\"enable\":\"yes\",\"host\":\"h\",\"port\":1883}}",
    "{\"mqtt\":" MQTT_HEAD ",\"qos\":3}}",
    "{\"mqtt\":" MQTT_HEAD ",\"qos\":-1}}",
    "{\"mqtt\":" MQTT_HEAD ",\"qos\":\"1\"}}",
    "{\"mqtt\":" MQTT_HEAD ",\"topic\":\"a/+/b\"}}",
    "{\"mqtt\":" MQTT_HEAD ",\"topic\":\"a/#\"}}",
    "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":8883,\"tls\":true}}",
    "{\"mqtt\":" MQTT_HEAD ",\"tls\":\"yes\"}}",
    "{\"webhook\":{\"url\":\"https://x\"}}",
    "{\"webhook\":{\"enable\":true}}",
    "{\"webhook\":{\"enable\":true,\"url\":\"ftp://x\"}}",
    "{\"webhook\":{\"enable\":true,\"url\":\"example.com/hook\"}}",
    "{\"webhook\":{\"enable\":1,\"url\":\"https://x\"}}",
};

/// @brief Requests that must be stored, with the section they store.
static const struct {
    const char *json;
    const char *stored;
} k_valid[] = {
    {"{\"wifi\":{\"ssid\":\"Office\",\"bssid\":\"aa:bb:cc:dd:ee:ff\"}}", "wifi"},
    {"{\"cellular\":" CELLULAR_APN_ONLY "}", "cellular"},
    {"{\"cellular\":{\"apn\":\"cmiot.iot\",\"pin\":\"1234\",\"auth\":\"pap\"}}", "cellular"},
    {"{\"cellular\":{\"apn\":\"cmiot.iot\",\"pin\":\"12345678\",\"auth\":\"pap_or_chap\"}}", "cellular"},
    {"{\"cellular\":{\"apn\":\"cmiot.iot\",\"auth\":\"none\",\"roaming\":false}}", "cellular"},
    {"{\"halow\":{\"ssid\":\"CT-HaLow\"}}", "halow"},
    {"{\"halow\":{\"ssid\":\"CT-HaLow\",\"password\":\"\"}}", "halow"},
    {"{\"halow\":{\"ssid\":\"CT-HaLow\",\"country\":\"cn\"}}", "halow"},
    {"{\"ethernet\":" PAYLOAD_ETH_DHCP "}", "ethernet"},
    {"{\"ethernet\":" PAYLOAD_ETH_STATIC "}", "ethernet"},
    {"{\"comm\":{\"type\":\"wifi\"}}", "comm"},
    {"{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1}}", "mqtt"},
    {"{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":65535}}", "mqtt"},
    {"{\"mqtt\":" MQTT_HEAD ",\"qos\":2}}", "mqtt"},
    {"{\"mqtt\":" MQTT_HEAD ",\"topic\":\"ct/NE301/data\"}}", "mqtt"},
    {"{\"webhook\":{\"enable\":false,\"url\":\"http://example.com/hook\"}}", "webhook"},
};

static char s_run[300];

/// @brief A run of n equal characters, for the length limits.
static const char *run_of(char c, size_t n)
{
    memset(s_run, c, n);
    s_run[n] = '\0';
    return s_run;
}

static void stores_a_single_section(void)
{
    const char *ctx = "config.set single section";
    config_call_t call = set_call("{\"wifi\":{\"ssid\":\"Office\",\"password\":\"secret12\"}}", ctx);

    expect_ok(&call, ctx);
    expect_data(&call, "{\"stored\":[\"wifi\"],\"apply\":\"reconnect\"}", ctx);
    CHECK(calls_total() == 1 && strcmp(fake_call(0), "store_wifi ssid=Office pw=8bytes bssid=-") == 0, ctx,
          "%u device calls, the first is '%s'", calls_total(), fake_call(0));
    CHECK(fake.known_network_count == 1 && strcmp(fake.known_networks[0].ssid, "Office") == 0, ctx, "known network");
    call_free(&call);
}

#if BLE_PROV_TEST_ALL_INTERFACES
static void stores_every_section_of_one_request(void)
{
    const char *ctx = "config.set all sections";
    config_call_t call = set_call(PAYLOAD_ALL_SECTIONS, ctx);

    expect_ok(&call, ctx);
    expect_data(&call,
                "{\"stored\":[\"wifi\",\"cellular\",\"halow\",\"ethernet\",\"comm\",\"mqtt\",\"webhook\"],"
                "\"apply\":\"reconnect\"}",
                ctx);
    CHECK(strcmp(fake_call(0), "store_wifi ssid=Office pw=8bytes bssid=AA:BB:CC:DD:EE:FF") == 0, ctx,
          "call 0 is '%s'", fake_call(0));
    CHECK(fake_call_count("store_cellular") == 1 && fake_call_count("set_network_config") == 1, ctx,
          "cellular and halow are stored");
    CHECK(fake_call_count("set_poe_config") == 1 && fake_call_count("set_preferred_type 1") == 1, ctx,
          "ethernet and comm are stored");
    CHECK(fake_call_count("set_mqtt_config") == 1 && fake_call_count("set_webhook_config") == 1, ctx,
          "mqtt and webhook are stored");
    CHECK(fake_call_count("set_capture_upload") == 1 && fake_call_count("upload_reload") == 1, ctx,
          "the upload protocol is stored");
    CHECK(fake.upload_protocol == UPLOAD_PROTO_MQTT, ctx, "both services enabled: MQTT receives the captures");
    call_free(&call);
}
#endif

static void service_sections_apply_immediately(void)
{
    static const struct {
        const char *json;
        const char *data;
    } rows[] = {
        {"{\"mqtt\":" PAYLOAD_MQTT_ALL "}", "{\"stored\":[\"mqtt\"],\"apply\":\"immediate\"}"},
        {"{\"webhook\":" PAYLOAD_WEBHOOK_ALL "}", "{\"stored\":[\"webhook\"],\"apply\":\"immediate\"}"},
        {"{\"mqtt\":" MQTT_MIN ",\"webhook\":" PAYLOAD_WEBHOOK_ALL "}",
         "{\"stored\":[\"mqtt\",\"webhook\"],\"apply\":\"immediate\"}"},
        {"{\"comm\":{\"type\":\"wifi\"}}", "{\"stored\":[\"comm\"],\"apply\":\"reconnect\"}"},
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fake_reset();

        // comm is a section of a unit with a second network to choose from
        if (!section_declared(section_of_json(rows[i].json))) {
            continue;
        }
        config_call_t call = set_call(rows[i].json, "apply hint");

        expect_ok(&call, "apply hint");
        expect_data(&call, rows[i].data, "apply hint");
        call_free(&call);
    }
}

static void leaves_unlisted_sections_untouched(void)
{
    const char *ctx = "config.set partial write";
    config_call_t call = set_call("{\"wifi\":{\"ssid\":\"A\"},\"mqtt\":" PAYLOAD_MQTT_ALL "}", ctx);

    expect_ok(&call, ctx);
    call_free(&call);

    call = set_call("{\"wifi\":{\"ssid\":\"B\"}}", ctx);
    expect_ok(&call, ctx);
    expect_data(&call, "{\"stored\":[\"wifi\"],\"apply\":\"reconnect\"}", ctx);
    call_free(&call);
    CHECK(strcmp(fake.mqtt.base_config.hostname, "mqtt.example.com") == 0, ctx, "mqtt host is still stored");
    CHECK(fake_call_count("set_mqtt_config") == 1, ctx, "mqtt was not written again");
    CHECK(fake.known_network_count == 2 && strcmp(fake.known_networks[1].ssid, "B") == 0, ctx,
          "B was filed next to A");

    call = set_call("{\"webhook\":" PAYLOAD_WEBHOOK_ALL "}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake_call_count("store_wifi") == 2, ctx, "wifi was not written again by the webhook request");
    CHECK(strcmp(fake.mqtt.base_config.hostname, "mqtt.example.com") == 0, ctx, "mqtt survived the webhook write");
}

static void replaces_a_section_as_a_whole(void)
{
    const char *ctx = "config.set whole-object replacement";
    char payload[160];

    snprintf(payload, sizeof(payload), "{\"wifi\":%s}", PAYLOAD_WIFI_ALL);
    config_call_t call = set_call(payload, ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(strcmp(fake.known_networks[0].password, "secret12") == 0, ctx, "password stored");
    CHECK(strcmp(fake.known_networks[0].bssid, "AA:BB:CC:DD:EE:FF") == 0, ctx, "bssid stored");

    call = set_call("{\"wifi\":" WIFI_SSID_ONLY "}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.known_network_count == 1, ctx, "one known network");
    CHECK(fake.known_networks[0].password[0] == '\0', ctx, "the password left out of the request is cleared");
    CHECK(strcmp(fake.known_networks[0].bssid, "00:00:00:00:00:00") == 0, ctx,
          "the bssid left out of the request is cleared, got '%s'", fake.known_networks[0].bssid);
}

static void open_network_takes_an_empty_or_omitted_password(void)
{
    const char *ctx = "open network";
    static const struct {
        const char *json;
        const char *ssid;
    } rows[] = {
        {"{\"wifi\":{\"ssid\":\"Open\"}}", "Open"},
        {"{\"wifi\":{\"ssid\":\"Open2\",\"password\":\"\"}}", "Open2"},
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        config_call_t call = set_call(rows[i].json, ctx);

        expect_ok(&call, rows[i].json);
        call_free(&call);
        CHECK(fake.known_networks[i].password[0] == '\0' && strcmp(fake.known_networks[i].ssid, rows[i].ssid) == 0,
              rows[i].json, "stored without a password");
    }

#if NETIF_WIFI_HALOW_IS_ENABLE
    config_call_t call = set_call("{\"halow\":{\"ssid\":\"CT-HaLow\"}}", ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.halow_security == WIRELESS_OPEN, ctx, "halow without a password is open");

    call = set_call("{\"halow\":" PAYLOAD_HALOW_ALL "}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.halow_security == WIRELESS_SAE, ctx, "halow with a password is SAE");
    CHECK(strcmp(fake.halow_country_code, "CN") == 0, ctx, "country code is stored in upper case");
#endif
}

static void writes_nothing_when_any_section_is_invalid(void)
{
    const char *ctx = "config.set all-or-nothing";
    static const char *const requests[] = {
        "{\"wifi\":{\"ssid\":\"Office\"},\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":0}}",
        "{\"cellular\":" CELLULAR_APN_ONLY ",\"halow\":{\"ssid\":\"\"}}",
        "{\"mqtt\":" MQTT_MIN ",\"webhook\":{\"enable\":true,\"url\":\"ftp://x\"}}",
    };

    for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); i++) {
        if (!section_declared(section_of_json(requests[i]))) {
            continue;
        }
        config_call_t call = set_call(requests[i], ctx);

        expect_error(&call, CTPROV_ERR_INVALID_ARGUMENT, requests[i]);
        call_free(&call);
        CHECK(calls_total() == 0, ctx, "request %zu reached the device services", i);
    }
    CHECK(fake.known_network_count == 0 && fake.mqtt.base_config.hostname[0] == '\0', ctx, "nothing was stored");
}

static void refuses_what_it_does_not_declare(void)
{
    const char *ctx = "config.set undeclared";
    static const struct {
        const char *json;
        ct_prov_err_t code;
    } rows[] = {
        {"{\"bluetooth\":{\"ssid\":\"x\"}}", CTPROV_ERR_SECTION_NOT_SUPPORTED},
        {"{\"wifi\":\"Office\"}", CTPROV_ERR_INVALID_ARGUMENT},
        {"{\"wifi\":{\"ssid\":\"A\"},\"wifi\":{\"ssid\":\"B\"}}", CTPROV_ERR_INVALID_ARGUMENT},
        {"{}", CTPROV_ERR_INVALID_ARGUMENT},
        {"{\"wifi\":{\"ssid\":\"Office\",\"hidden\":true}}", CTPROV_ERR_FIELD_NOT_SUPPORTED},
        {"{\"webhook\":{\"enable\":true,\"url\":\"https://x\",\"header\":\"X-Key: v\"}}",
         CTPROV_ERR_FIELD_NOT_SUPPORTED},
        {"{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1,\"ca_cert\":\"/ca.pem\"}}",
         CTPROV_ERR_FIELD_NOT_SUPPORTED},
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        config_call_t call = set_call(rows[i].json, rows[i].json);

        expect_error(&call, rows[i].code, rows[i].json);
        call_free(&call);
    }
    CHECK(calls_total() == 0, ctx, "no request reached the device services");
}

static void refuses_mistyped_and_out_of_range_fields(void)
{
    for (size_t i = 0; i < sizeof(k_invalid) / sizeof(k_invalid[0]); i++) {
        if (!section_declared(section_of_json(k_invalid[i]))) {
            continue;
        }
        config_call_t call = set_call(k_invalid[i], k_invalid[i]);

        expect_error(&call, CTPROV_ERR_INVALID_ARGUMENT, k_invalid[i]);
        call_free(&call);
    }
    CHECK(calls_total() == 0, "config.set invalid", "no request reached the device services");
}

/// @brief config.set of a JSON built with a run of n equal characters.
static void expect_length(const char *format, char fill, size_t n, ct_prov_err_t code, const char *ctx)
{
    char json[700];

    snprintf(json, sizeof(json), format, run_of(fill, n));
    config_call_t call = set_call(json, ctx);

    expect_error(&call, code, ctx);
    call_free(&call);
}

static void holds_the_length_limits(void)
{
    // one byte under the limit of the schema's field, then one over it
    expect_length("{\"wifi\":{\"ssid\":\"%s\"}}", 'x', 31, CTPROV_OK, "wifi.ssid of 31 bytes");
    expect_length("{\"wifi\":{\"ssid\":\"%s\"}}", 'x', 32, CTPROV_ERR_INVALID_ARGUMENT, "wifi.ssid of 32 bytes");
    expect_length("{\"wifi\":{\"ssid\":\"Office\",\"password\":\"%s\"}}", 'x', 63, CTPROV_OK, "wifi.password of 63 bytes");
    expect_length("{\"wifi\":{\"ssid\":\"Office\",\"password\":\"%s\"}}", 'x', 64, CTPROV_ERR_INVALID_ARGUMENT,
                  "wifi.password of 64 bytes");
    // The schema allows 64 bytes for the APN; the communication service keeps it in char apn[32]
    if (section_declared("cellular")) {
        // The schema allows 64 bytes for the APN; the communication service keeps it in char apn[32]
        expect_length("{\"cellular\":{\"apn\":\"%s\"}}", 'x', 31, CTPROV_OK, "cellular.apn of 31 bytes");
        expect_length("{\"cellular\":{\"apn\":\"%s\"}}", 'x', 32, CTPROV_ERR_INVALID_ARGUMENT,
                      "cellular.apn of 32 bytes");
    }
    if (section_declared("halow")) {
        // The schema allows 32 bytes for the SSID; the network service keeps it in char halow_ssid[32]
        expect_length("{\"halow\":{\"ssid\":\"%s\"}}", 'x', 31, CTPROV_OK, "halow.ssid of 31 bytes");
        expect_length("{\"halow\":{\"ssid\":\"%s\"}}", 'x', 32, CTPROV_ERR_INVALID_ARGUMENT,
                      "halow.ssid of 32 bytes");
    }

    // MQTT and webhook texts end one byte under the schema limit: they are
    // copied into the fixed buffers of the service configuration.
    expect_length("{\"mqtt\":{\"enable\":false,\"host\":\"%s\",\"port\":1883}}", 'x', 127, CTPROV_OK,
                  "mqtt.host of 127 bytes");
    expect_length("{\"mqtt\":{\"enable\":false,\"host\":\"%s\",\"port\":1883}}", 'x', 128, CTPROV_ERR_INVALID_ARGUMENT,
                  "mqtt.host of 128 bytes");
    expect_length("{\"mqtt\":" MQTT_HEAD ",\"topic\":\"%s\"}}", 'x', 127, CTPROV_OK, "mqtt.topic of 127 bytes");
    expect_length("{\"mqtt\":" MQTT_HEAD ",\"topic\":\"%s\"}}", 'x', 128, CTPROV_ERR_INVALID_ARGUMENT,
                  "mqtt.topic of 128 bytes");
    expect_length("{\"webhook\":{\"enable\":true,\"url\":\"https://%s\"}}", 'x', 247, CTPROV_OK,
                  "webhook.url of 255 bytes");
    expect_length("{\"webhook\":{\"enable\":true,\"url\":\"https://%s\"}}", 'x', 248, CTPROV_ERR_INVALID_ARGUMENT,
                  "webhook.url of 256 bytes");
}

static void accepts_the_documented_boundaries(void)
{
    for (size_t i = 0; i < sizeof(k_valid) / sizeof(k_valid[0]); i++) {
        if (!section_declared(section_of_json(k_valid[i].json))) {
            continue;
        }
        fake_reset();

        config_call_t call = set_call(k_valid[i].json, k_valid[i].json);

        expect_ok(&call, k_valid[i].json);
        cJSON *stored = item_of(call.data, "stored");

        CHECK(stored != NULL && cJSON_GetArraySize(stored) == 1 && stored->child != NULL &&
                  strcmp(stored->child->valuestring, k_valid[i].stored) == 0,
              k_valid[i].json, "stored holds %s", k_valid[i].stored);
        call_free(&call);
    }
}

static void accepts_tls_once_the_device_holds_a_certificate(void)
{
    const char *ctx = "mqtt.tls";
    const char *json = "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":8883,\"tls\":true}}";

    config_call_t call = set_call(json, ctx);

    expect_error(&call, CTPROV_ERR_INVALID_ARGUMENT, ctx);
    call_free(&call);

    fake_copy_text(fake.mqtt.base_config.ca_cert_path, sizeof(fake.mqtt.base_config.ca_cert_path), "/ca.pem");
    call = set_call(json, ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.mqtt.base_config.ca_cert_path[0] != '\0', ctx, "the certificate stays stored with tls on");

    // Omitting tls must preserve an existing CA certificate uploaded via WebUI
    call = set_call("{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":8883}}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.mqtt.base_config.ca_cert_path[0] != '\0', ctx, "omitting tls preserves the existing CA certificate");

    // Explicitly setting tls=false clears the CA certificate
    call = set_call("{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":1883,\"tls\":false}}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.mqtt.base_config.ca_cert_path[0] == '\0', ctx, "explicit tls=false clears the CA certificate");
}

static void preserves_unrelated_fields_and_allows_clearing_webhook_secret(void)
{
    const char *ctx = "preserve & clear";
    config_call_t call;

    // Webhook: set secret -> omit secret preserves it -> explicit "" clears it and resets auth_type
    call = set_call("{\"webhook\":{\"enable\":true,\"url\":\"https://x\",\"secret\":\"whsec_1\"}}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(strcmp(fake.webhook.secret, "whsec_1") == 0 && strcmp(fake.webhook.auth_type, "bearer") == 0, ctx,
          "webhook secret and bearer auth stored");

    call = set_call("{\"webhook\":{\"enable\":true,\"url\":\"https://y\"}}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(strcmp(fake.webhook.secret, "whsec_1") == 0 && strcmp(fake.webhook.auth_type, "bearer") == 0, ctx,
          "omitting webhook.secret preserves existing secret");

    call = set_call("{\"webhook\":{\"enable\":true,\"url\":\"https://y\",\"secret\":\"\"}}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.webhook.secret[0] == '\0' && strcmp(fake.webhook.auth_type, "none") == 0, ctx,
          "explicit empty webhook.secret clears secret and resets auth_type to none");

#if NETIF_4G_CAT1_IS_ENABLE
    // Cellular: operator and plmn outside CT-Prov must survive config.set
    fake.cellular.operator = 2;
    fake_copy_text(fake.cellular.plmn, sizeof(fake.cellular.plmn), "46001");
    call = set_call("{\"cellular\":{\"apn\":\"cmiot.iot\"}}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake.cellular.operator == 2 && strcmp(fake.cellular.plmn, "46001") == 0, ctx,
          "cellular operator and plmn preserved across config.set");
#endif
}

static void reports_storage_failures(void)
{
    const char *ctx = "STORAGE_FAILED";

    fake.fail_code = AICAM_ERROR_INVALID_PARAM;
    fake_copy_text(fake.fail_token, sizeof(fake.fail_token), "store_wifi");
    config_call_t call = set_call("{\"wifi\":" WIFI_SSID_ONLY "}", ctx);

    expect_error(&call, CTPROV_ERR_STORAGE_FAILED, ctx);
    expect_data(&call, "{}", ctx);
    call_free(&call);

    // the injected fault was a single one: the same request now succeeds
    call = set_call("{\"wifi\":" WIFI_SSID_ONLY "}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);

#if NETIF_ETH_WAN_IS_ENABLE
    fake.fail_code = AICAM_ERROR_INVALID_PARAM;
    fake_copy_text(fake.fail_token, sizeof(fake.fail_token), "set_poe_config");
    call = set_call("{\"ethernet\":" PAYLOAD_ETH_STATIC "}", ctx);
    expect_error(&call, CTPROV_ERR_STORAGE_FAILED, ctx);
    call_free(&call);
#endif
}

static void answers_busy_while_an_apply_is_running(void)
{
    const char *ctx = "BUSY";

    ble_prov_config_set_applying(true);
    config_call_t call = set_call("{\"wifi\":" WIFI_SSID_ONLY "}", ctx);

    expect_error(&call, CTPROV_ERR_BUSY, ctx);
    call_free(&call);

    call = scan_call("wifi", "");
    expect_error(&call, CTPROV_ERR_BUSY, ctx);
    call_free(&call);

    ble_prov_config_set_applying(false);
    call = set_call("{\"wifi\":" WIFI_SSID_ONLY "}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(calls_total() == 1, ctx, "the refused requests were not stored later");
}

static void repeated_requests_store_the_same_thing(void)
{
    const char *ctx = "config.set idempotent";
    // comm comes along when the unit has a second network to choose from
    const bool with_comm = section_declared("comm");
    const char *json = with_comm ? "{\"wifi\":" WIFI_SSID_ONLY ",\"comm\":{\"type\":\"wifi\"}}"
                                 : "{\"wifi\":" WIFI_SSID_ONLY "}";
    config_call_t first = set_call(json, ctx);
    char *first_text = harness_json_print(first.data, ctx);
    config_call_t second = set_call(json, ctx);
    char *second_text = harness_json_print(second.data, ctx);

    expect_ok(&first, ctx);
    expect_ok(&second, ctx);
    CHECK(first_text != NULL && second_text != NULL && strcmp(first_text, second_text) == 0, ctx,
          "both answers are equal");
    CHECK(fake_call_count("store_wifi") == 2 && fake_call_count("set_preferred_type 1") == (with_comm ? 2U : 0U), ctx,
          "both requests were stored");
    CHECK(fake.known_network_count == 1, ctx, "one known network afterwards");
    cJSON_free(first_text);
    cJSON_free(second_text);
    call_free(&first);
    call_free(&second);
}

static void agrees_with_the_golden_shape(void)
{
    const char *ctx = "env-resp-config-set";
    cJSON *vector = harness_json_parse(k_env_resp_config_set.json_text, ctx);
    char *documented = harness_json_print(item_of(vector, "data"), ctx);
    config_call_t call = set_call(
        "{\"wifi\":{\"ssid\":\"Office-2.4G\",\"password\":\"example-password\"},"
        "\"mqtt\":{\"enable\":true,\"host\":\"mqtt.example.com\",\"port\":8883,\"username\":\"device\","
        "\"password\":\"example-secret\",\"tls\":false}}",
        ctx);
    char *actual = harness_json_print(call.data, ctx);

    expect_ok(&call, ctx);
    CHECK(documented != NULL && actual != NULL && harness_json_equal(actual, documented, ctx), ctx,
          "answer equals the documented example");
    cJSON_free(documented);
    cJSON_free(actual);
    call_free(&call);
    cJSON_Delete(vector);
}

void test_set(void)
{
    fake_reset();
    stores_a_single_section();
    fake_reset();
#if BLE_PROV_TEST_ALL_INTERFACES
    stores_every_section_of_one_request();
#endif
    service_sections_apply_immediately();
    fake_reset();
    leaves_unlisted_sections_untouched();
    fake_reset();
    replaces_a_section_as_a_whole();
    fake_reset();
    open_network_takes_an_empty_or_omitted_password();
    fake_reset();
    writes_nothing_when_any_section_is_invalid();
    refuses_what_it_does_not_declare();
    refuses_mistyped_and_out_of_range_fields();
    fake_reset();
    holds_the_length_limits();
    accepts_the_documented_boundaries();
    fake_reset();
    accepts_tls_once_the_device_holds_a_certificate();
    fake_reset();
    preserves_unrelated_fields_and_allows_clearing_webhook_secret();
    fake_reset();
    reports_storage_failures();
    fake_reset();
    answers_busy_while_an_apply_is_running();
    fake_reset();
    repeated_requests_store_the_same_thing();
    fake_reset();
    agrees_with_the_golden_shape();
}
