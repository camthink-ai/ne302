/*
 * config.get of ble_prov_config.c: it reads back what config.set stored and
 * never gives out a secret.
 */
#include <string.h>

#include "config_test_util.h"
#include "ct_prov_vectors.h"
#include "fake_backend.h"
#include "harness.h"

#if BLE_PROV_TEST_ALL_INTERFACES
static void reads_back_what_was_set(void)
{
    const char *ctx = "config.get";
    config_call_t set = set_call(PAYLOAD_ALL_SECTIONS, ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    expect_ok(&get, ctx);
    expect_data(&get,
                "{\"wifi\":{\"ssid\":\"Office\",\"bssid\":\"AA:BB:CC:DD:EE:FF\"},"
                "\"cellular\":{\"apn\":\"cmiot.iot\",\"username\":\"device\",\"auth\":\"chap\",\"roaming\":true},"
                "\"halow\":{\"ssid\":\"CT-HaLow\",\"country\":\"CN\"},"
                "\"ethernet\":{\"ip_mode\":\"static\",\"ip\":\"192.168.60.232\",\"gateway\":\"192.168.60.1\","
                "\"netmask\":\"255.255.255.0\"},"
                "\"comm\":{\"type\":\"wifi\"},"
                "\"mqtt\":{\"enable\":true,\"host\":\"mqtt.example.com\",\"port\":8883,\"client_id\":\"NE301-1\","
                "\"username\":\"device\",\"tls\":false,\"topic\":\"ct/NE301/data\",\"qos\":1},"
                "\"webhook\":{\"enable\":true,\"url\":\"https://ops.example.com/hooks/camera\"}}",
                ctx);
    call_free(&set);
    call_free(&get);
}
#endif

static bool holds_key(const cJSON *item, const char *key)
{
    const cJSON *child = NULL;

    if (item->string != NULL && strcmp(item->string, key) == 0) {
        return true;
    }
    cJSON_ArrayForEach(child, item) {
        if (holds_key(child, key)) {
            return true;
        }
    }
    return false;
}

static void leaves_secrets_out(void)
{
    const char *ctx = "config.get secrets";
    static const char *const secrets[] = {"password", "pin", "secret"};
#if BLE_PROV_TEST_ALL_INTERFACES
    const char *payload = PAYLOAD_ALL_SECTIONS;
#else
    const char *payload =
        "{\"wifi\":" PAYLOAD_WIFI_ALL ",\"mqtt\":" PAYLOAD_MQTT_ALL ",\"webhook\":" PAYLOAD_WEBHOOK_ALL "}";
#endif
    config_call_t set = set_call(payload, ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    call_free(&set);
    for (size_t i = 0; i < sizeof(secrets) / sizeof(secrets[0]); i++) {
        CHECK(!holds_key(get.data, secrets[i]), ctx, "the answer holds a '%s' key", secrets[i]);
    }
    char *text = harness_json_print(get.data, ctx);

    CHECK(text != NULL && strstr(text, "secret12") == NULL && strstr(text, "pw123456") == NULL &&
              strstr(text, "whsec_x") == NULL,
          ctx, "no stored secret value appears in the answer");
    cJSON_free(text);
    call_free(&get);
}

static void describes_an_unconfigured_device(void)
{
    const char *ctx = "config.get unconfigured";
    config_call_t get = get_call();

    expect_ok(&get, ctx);
#if NETIF_ETH_WAN_IS_ENABLE
    expect_data(&get,
                "{\"ethernet\":{\"ip_mode\":\"dhcp\"},"
                "\"mqtt\":{\"enable\":false,\"host\":\"\",\"port\":1883,\"tls\":false,\"qos\":0},"
                "\"webhook\":{\"enable\":false}}",
                ctx);
#else
    expect_data(&get,
                "{\"mqtt\":{\"enable\":false,\"host\":\"\",\"port\":1883,\"tls\":false,\"qos\":0},"
                "\"webhook\":{\"enable\":false}}",
                ctx);
#endif
    call_free(&get);
}

static void mqtt_enable_follows_the_upload_protocol(void)
{
    const char *ctx = "config.get mqtt.enable";
    const char *mqtt_on = "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":1883}}";
    const char *mqtt_off = "{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1883}}";
    const char *webhook_on = "{\"webhook\":{\"enable\":true,\"url\":\"https://ops.example.com/hooks/camera\"}}";

    config_call_t set = set_call(mqtt_on, ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    CHECK(cJSON_IsTrue(item_of(item_of(get.data, "mqtt"), "enable")), ctx, "mqtt enabled");
    call_free(&set);
    call_free(&get);

    set = set_call(webhook_on, ctx);
    get = get_call();
    expect_ok(&set, ctx);
    CHECK(!cJSON_IsTrue(item_of(item_of(get.data, "mqtt"), "enable")) &&
              cJSON_IsTrue(item_of(item_of(get.data, "webhook"), "enable")),
          ctx, "the captures go to the webhook");
    call_free(&set);
    call_free(&get);

    set = set_call(mqtt_off, ctx);
    get = get_call();
    expect_ok(&set, ctx);
    CHECK(!cJSON_IsTrue(item_of(item_of(get.data, "mqtt"), "enable")), ctx, "mqtt stays off");
    call_free(&set);
    call_free(&get);
}

static void omits_the_automatic_client_id(void)
{
    const char *ctx = "config.get mqtt.client_id";

    config_call_t set = set_call("{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1883}}", ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    CHECK(item_of(item_of(get.data, "mqtt"), "client_id") == NULL, ctx, "no client_id was given");
    call_free(&set);
    call_free(&get);

    set = set_call("{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1883,\"client_id\":\"cam-01\"}}", ctx);
    get = get_call();
    expect_ok(&set, ctx);
    CHECK(strcmp(item_of(item_of(get.data, "mqtt"), "client_id")->valuestring, "cam-01") == 0, ctx, "client_id read back");
    call_free(&set);
    call_free(&get);
}

static void wifi_is_the_most_recently_used_network(void)
{
    const char *ctx = "config.get wifi";
    static const char *const order[] = {
        "{\"wifi\":{\"ssid\":\"A\"}}", "{\"wifi\":{\"ssid\":\"B\"}}", "{\"wifi\":{\"ssid\":\"A\"}}",
    };
    static const char *const expected[] = {"A", "B", "A"};

    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        config_call_t set = set_call(order[i], ctx);
        config_call_t get = get_call();

        expect_ok(&set, ctx);
        CHECK(strcmp(item_of(item_of(get.data, "wifi"), "ssid")->valuestring, expected[i]) == 0, ctx, "network %s",
              expected[i]);
        call_free(&set);
        call_free(&get);
    }
}

static void survives_read_failures(void)
{
    const char *ctx = "config.get read failures";

    fake.network_read_result = AICAM_ERROR_NOT_INITIALIZED;
    config_call_t get = get_call();

    expect_ok(&get, ctx);
    CHECK(item_of(get.data, "wifi") == NULL && item_of(get.data, "cellular") == NULL && item_of(get.data, "comm") == NULL,
          ctx, "no network section can be read");
    call_free(&get);

    fake_reset();
    fake.alloc_fail_at = 1;    // the first block of the read-back does not come
    get = get_call();
    expect_error(&get, CTPROV_ERR_INTERNAL_ERROR, ctx);
    call_free(&get);
}

#if NETIF_ETH_WAN_IS_ENABLE
static void factory_reset_cleans_legacy_ethernet_record(void)
{
    const char *ctx = "factory reset";
    uint8_t dummy[16] = {1, 2, 3, 4};

    // Legacy bleprov_eth record is purged by ble_prov_config_reset_persisted();
    // active Ethernet settings live in json_config_mgr (fake.poe).
    storage_nvs_write(NVS_USER, "bleprov_eth", dummy, sizeof(dummy));
    ble_prov_config_reset_persisted();
    CHECK(storage_nvs_read(NVS_USER, "bleprov_eth", dummy, sizeof(dummy)) < 0, ctx,
          "legacy bleprov_eth key was removed");

    config_call_t set = set_call("{\"wifi\":{\"ssid\":\"Office\"},\"ethernet\":" PAYLOAD_ETH_STATIC "}", ctx);
    expect_ok(&set, ctx);
    call_free(&set);
    CHECK(fake.poe.ip_mode == POE_IP_MODE_STATIC && fake.poe.ip_addr[0] == 192 && fake.poe.ip_addr[3] == 232,
          ctx, "ethernet stored in json_config_mgr poe config");

    // Simulate json_config_reset_to_default() restoring PoE defaults
    memset(&fake.poe, 0, sizeof(fake.poe));
    config_call_t get = get_call();
    expect_ok(&get, ctx);
    CHECK(strcmp(item_of(item_of(get.data, "ethernet"), "ip_mode")->valuestring, "dhcp") == 0, ctx,
          "ethernet reads back as dhcp after json_config reset");
    call_free(&get);
}
#endif

static void filters_absent_networks_and_emits_non_apn_cellular(void)
{
    const char *ctx = "config.get filtering";
#if BLE_PROV_TEST_ALL_INTERFACES
    config_call_t set = set_call("{\"cellular\":{\"roaming\":true,\"auth\":\"pap\"}}", ctx);
    expect_ok(&set, ctx);
    call_free(&set);

    config_call_t get = get_call();
    expect_ok(&get, ctx);
    CHECK(item_of(get.data, "cellular") != NULL &&
              cJSON_IsTrue(item_of(item_of(get.data, "cellular"), "roaming")) &&
              strcmp(item_of(item_of(get.data, "cellular"), "auth")->valuestring, "pap") == 0,
          ctx, "cellular section is emitted when roaming/auth is set without apn");
    call_free(&get);

    // Hide all networks except Wi-Fi: cellular, halow, ethernet, comm must disappear
    fake.available_types = (1u << COMM_TYPE_WIFI);
    fake.preferred_type = COMM_TYPE_WIFI;
    get = get_call();
    expect_ok(&get, ctx);
    CHECK(item_of(get.data, "cellular") == NULL && item_of(get.data, "halow") == NULL &&
              item_of(get.data, "ethernet") == NULL && item_of(get.data, "comm") == NULL,
          ctx, "unavailable network sections and comm are omitted");
    call_free(&get);
#else
    (void)ctx;
#endif
}

static void agrees_with_the_golden_shape(void)
{
    const char *ctx = "env-resp-config-get";
    cJSON *vector = harness_json_parse(k_env_resp_config_get.json_text, ctx);
    config_call_t get = get_call();
    const cJSON *item = NULL;
    cJSON *documented_wifi = item_of(item_of(vector, "data"), "wifi");

    // a mapping "section name -> stored value". The documented example masks
    // the Wi-Fi password; this firmware leaves the passwords out instead.
    cJSON_ArrayForEach(item, item_of(vector, "data")) {
        CHECK(cJSON_IsObject(item), ctx, "%s is an object", item->string);
    }
    CHECK(cJSON_IsObject(get.data), ctx, "the answer is a mapping");
    CHECK(cJSON_IsString(item_of(documented_wifi, "password")) &&
              strchr(item_of(documented_wifi, "password")->valuestring, '*') != NULL,
          ctx, "the documented example masks the password");
    call_free(&get);
    cJSON_Delete(vector);
}

void test_get(void)
{
    fake_reset();
#if BLE_PROV_TEST_ALL_INTERFACES
    reads_back_what_was_set();
#endif
    fake_reset();
    leaves_secrets_out();
    fake_reset();
    describes_an_unconfigured_device();
    fake_reset();
    mqtt_enable_follows_the_upload_protocol();
    fake_reset();
    omits_the_automatic_client_id();
    fake_reset();
    wifi_is_the_most_recently_used_network();
    fake_reset();
    survives_read_failures();
    fake_reset();
#if NETIF_ETH_WAN_IS_ENABLE
    factory_reset_cleans_legacy_ethernet_record();
#endif
    fake_reset();
    filters_absent_networks_and_emits_non_apn_cellular();
    fake_reset();
    agrees_with_the_golden_shape();
}
