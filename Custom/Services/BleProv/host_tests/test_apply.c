/*
 * What ble_prov_config_apply() does with the stored sections.
 */
#include <string.h>

#include "config_test_util.h"
#include "fake_backend.h"
#include "fake_internal.h"
#include "harness.h"

/// @brief The calls recorded from index start must be exactly the listed ones.
static void expect_calls_from(uint32_t start, const char *const *expected, size_t count, const char *ctx)
{
    for (size_t i = 0; i < count; i++) {
        CHECK(strcmp(fake_call(start + i), expected[i]) == 0, ctx, "call %zu is '%s', want '%s'", i,
              fake_call(start + i), expected[i]);
    }
    CHECK(calls_total() == start + count, ctx, "%u calls in total, want %u", calls_total(), start + (uint32_t)count);
}

#if BLE_PROV_TEST_ALL_INTERFACES
static void brings_up_the_stored_sections_in_order(void)
{
    const char *ctx = "apply order";
    const char *expected[] = {
        "apply_wifi ssid=Office bssid=AA:BB:CC:DD:EE:FF",
        "apply_cellular",
        "set_netif_cfg hw mode=0",
        "apply_poe",
        "mqtt_reload",
        "switch_type 1",
    };
    config_call_t call = set_call(PAYLOAD_ALL_SECTIONS, ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    uint32_t before = calls_total();

    ble_prov_config_apply();
    // the network sections first (the unit has every module), then the selector (config schema section 7)
    expect_calls_from(before, expected, sizeof(expected) / sizeof(expected[0]), ctx);
}
#endif

#if NETIF_4G_CAT1_IS_ENABLE
static void applies_cellular_only_when_the_module_is_present(void)
{
    const char *ctx = "apply cellular";
    const char *json = "{\"cellular\":{\"apn\":\"cmiot.iot\"}}";

    config_call_t call = set_call(json, ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    uint32_t before = calls_total();

    ble_prov_config_apply();
    CHECK(calls_total() == before + 1 && strcmp(fake_call(before), "apply_cellular") == 0, ctx,
          "the module is present: '%s'", fake_call(before));

    // The module was there when the settings were stored and is gone by the
    // time they are applied
    fake_reset();
    call = set_call(json, ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    fake.available_types &= ~(1u << COMM_TYPE_CELLULAR);
    before = calls_total();
    ble_prov_config_apply();
    CHECK(calls_total() == before, ctx, "no cellular module any more: the settings wait");
}
#endif


static void retries_the_wifi_join_without_the_access_point(void)
{
    const char *ctx = "apply wifi retry";
    const char *expected[] = {
        "apply_wifi ssid=Office bssid=-",
        "stop_interface ap",
        "apply_wifi ssid=Office bssid=-",
        "start_interface ap",
    };

    fake.fail_code = AICAM_ERROR_TIMEOUT;
    fake_copy_text(fake.fail_token, sizeof(fake.fail_token), "apply_wifi");
    config_call_t call = set_call("{\"wifi\":{\"ssid\":\"Office\"}}", ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    uint32_t before = calls_total();

    ble_prov_config_apply();
    expect_calls_from(before, expected, sizeof(expected) / sizeof(expected[0]), ctx);
    CHECK(fake.sta_connected, ctx, "the second join succeeded");
    CHECK(fake.ap_connected, ctx, "the access point was restored after retry");
}

static void retries_wifi_join_without_resurrecting_stopped_ap(void)
{
    const char *ctx = "apply wifi retry ap-down";
    const char *expected[] = {
        "apply_wifi ssid=Office bssid=-",
        "apply_wifi ssid=Office bssid=-",
    };

    fake.ap_connected = false;
    fake.fail_code = AICAM_ERROR_TIMEOUT;
    fake_copy_text(fake.fail_token, sizeof(fake.fail_token), "apply_wifi");
    config_call_t call = set_call("{\"wifi\":{\"ssid\":\"Office\"}}", ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    uint32_t before = calls_total();

    ble_prov_config_apply();
    expect_calls_from(before, expected, sizeof(expected) / sizeof(expected[0]), ctx);
    CHECK(fake.sta_connected, ctx, "the second join succeeded without touching AP");
    CHECK(!fake.ap_connected, ctx, "stopped AP was not resurrected");
}

#if BLE_PROV_TEST_ALL_INTERFACES
static void applies_only_what_the_last_request_stored(void)
{
    const char *ctx = "apply scope";
    config_call_t call = set_call(PAYLOAD_ALL_SECTIONS, ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    call = set_call("{\"wifi\":{\"ssid\":\"Other\"}}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);

    ble_prov_config_apply();
    const char *expected[] = {"apply_wifi ssid=Other bssid=-"};

    expect_calls_from(calls_total() - 1, expected, 1, ctx);
}
#endif

static void apply_spends_the_plan(void)
{
    // The plan holds the passwords of the request: once it was applied there
    // is nothing left to bring up, and nothing left to read
    const char *ctx = "apply spends the plan";
    config_call_t call = set_call("{\"wifi\":{\"ssid\":\"Office\",\"password\":\"secret12\"}}", ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    ble_prov_config_apply();

    uint32_t before = calls_total();

    ble_prov_config_apply();
    CHECK(calls_total() == before, ctx, "a second apply brings nothing up");
}

#if NETIF_ETH_WAN_IS_ENABLE
static void applies_ethernet_only_while_the_module_is_present(void)
{
    const char *ctx = "apply ethernet";
    const char *json = "{\"ethernet\":" PAYLOAD_ETH_STATIC "}";
    config_call_t call = set_call(json, ctx);

    expect_ok(&call, ctx);
    call_free(&call);

    // The module was there when the address was stored and is gone by the
    // time it is applied
    fake.available_types &= ~(1u << COMM_TYPE_POE);
    uint32_t before = calls_total();

    ble_prov_config_apply();
    CHECK(calls_total() == before, ctx, "no PoE module: the address waits for the module, got '%s'", fake_call(before));
}

static void applies_ethernet_from_unified_poe_config(void)
{
    const char *ctx = "apply ethernet unified";
    config_call_t call = set_call("{\"ethernet\":" PAYLOAD_ETH_STATIC "}", ctx);

    expect_ok(&call, ctx);
    call_free(&call);
    uint32_t before = calls_total();

    ble_prov_config_apply();
    CHECK(calls_total() == before + 1 && strcmp(fake_call(before), "apply_poe") == 0, ctx,
          "communication_poe_apply_config is called, got '%s'", fake_call(before));
    CHECK(fake.eth_cfg.ip_mode == NETIF_IP_MODE_STATIC && fake.eth_cfg.ip_addr[0] == 192 &&
              fake.eth_cfg.ip_addr[3] == 232 && fake.eth_cfg.gw[3] == 1,
          ctx, "address and gateway reach the netif");

    call = set_call("{\"ethernet\":" PAYLOAD_ETH_DHCP "}", ctx);
    expect_ok(&call, ctx);
    call_free(&call);
    before = calls_total();
    ble_prov_config_apply();
    CHECK(calls_total() == before + 1 && strcmp(fake_call(before), "apply_poe") == 0, ctx,
          "DHCP is applied through communication_poe_apply_config");
    CHECK(fake.eth_cfg.ip_mode == NETIF_IP_MODE_DHCP, ctx, "netif switched back to DHCP");
}
#endif

void test_apply(void)
{
    fake_reset();
#if BLE_PROV_TEST_ALL_INTERFACES
    brings_up_the_stored_sections_in_order();
#endif
    fake_reset();
#if NETIF_4G_CAT1_IS_ENABLE
    applies_cellular_only_when_the_module_is_present();
#endif
    fake_reset();
    retries_the_wifi_join_without_the_access_point();
    fake_reset();
    retries_wifi_join_without_resurrecting_stopped_ap();
    fake_reset();
    apply_spends_the_plan();
    fake_reset();
#if BLE_PROV_TEST_ALL_INTERFACES
    applies_only_what_the_last_request_stored();
#endif
    fake_reset();
#if NETIF_ETH_WAN_IS_ENABLE
    applies_ethernet_only_while_the_module_is_present();
    fake_reset();
    applies_ethernet_from_unified_poe_config();
#endif
}
