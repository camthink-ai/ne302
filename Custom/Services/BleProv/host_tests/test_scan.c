/*
 * communication.scan of ble_prov_config.c: pages of one snapshot, the cursor,
 * and what happens to the client's own Wi-Fi link.
 */
#include <stdio.h>
#include <string.h>

#include "config_test_util.h"
#include "ct_prov_vectors.h"
#include "fake_backend.h"
#include "fake_internal.h"
#include "harness.h"

/// @brief A fresh fake device without the scan snapshot of the earlier tests.
static void fresh_device(void)
{
    fake_reset();
    ble_prov_config_scan_reset();
}

static void add_scan(const char *ssid, int32_t rssi, uint32_t channel)
{
    // The device layer hands over at most MAX_SCAN_RESULTS networks per sweep
    CHECK(fake.scan_count < MAX_SCAN_RESULTS, "scan fixture", "the sweep has more than %d results", MAX_SCAN_RESULTS);
    if (fake.scan_count >= MAX_SCAN_RESULTS) {
        return;
    }
    network_scan_result_t *result = &fake.scan_results[fake.scan_count++];

    fake_copy_text(result->ssid, sizeof(result->ssid), ssid);
    result->rssi = rssi;
    result->channel = channel;
}

/// @brief Add n networks whose strength does not follow their index.
static void add_scan_spread(size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char ssid[32];

        snprintf(ssid, sizeof(ssid), "net-%02zu", i);
        add_scan(ssid, -(int32_t)(30 + ((i * 7) % 60)), 1 + (uint32_t)(i % 11));
    }
}

static void expect_page(const config_call_t *call, size_t items, bool more, const char *cursor, const char *ctx)
{
    expect_ok(call, ctx);
    CHECK(strcmp(call_string(call, "section"), "wifi") == 0, ctx, "section is '%s'", call_string(call, "section"));
    CHECK(cJSON_GetArraySize(item_of(call->data, "items")) == (int)items, ctx, "%d items, want %zu",
          cJSON_GetArraySize(item_of(call->data, "items")), items);
    cJSON *more_item = item_of(call->data, "more");

    CHECK(cJSON_IsBool(more_item) && (cJSON_IsTrue(more_item) == more), ctx, "more should be %d", more);
    CHECK(strcmp(call_string(call, "cursor"), cursor) == 0, ctx, "cursor is '%s', want '%s'", call_string(call, "cursor"),
          cursor);
}

static void returns_one_page_strongest_first(void)
{
    const char *ctx = "scan page 1";

    add_scan_spread(30);
    config_call_t call = scan_call("wifi", "");

    expect_page(&call, 24, true, "24", ctx);
    CHECK(fake_call_count("start_network_scan_deferred_sta") == 1, ctx, "one sweep for the first page");

    const cJSON *item = NULL;
    int32_t previous = 0;
    size_t position = 0;

    cJSON_ArrayForEach(item, item_of(call.data, "items")) {
        cJSON *signal = item_of(item, "signal");

        CHECK(signal != NULL && cJSON_IsNumber(signal) && signal->valueint <= previous, ctx,
              "item %zu is not weaker than the last", position);
        CHECK(strcmp(item_of(item, "network_id")->valuestring, item_of(item, "display_name")->valuestring) == 0, ctx,
              "item %zu names the network", position);
        previous = signal->valueint;
        position++;
    }
    call_free(&call);
}

static void continues_the_snapshot_with_the_cursor(void)
{
    const char *ctx = "scan page 2";

    add_scan_spread(30);
    config_call_t first = scan_call("wifi", "");
    const cJSON *item = NULL;
    int32_t last_of_page_1 = 0;

    cJSON_ArrayForEach(item, item_of(first.data, "items")) {
        last_of_page_1 = item_of(item, "signal")->valueint;
    }
    call_free(&first);

    config_call_t second = scan_call("wifi", "24");

    expect_page(&second, 6, false, "", ctx);
    CHECK(fake_call_count("start_network_scan_deferred_sta") == 1, ctx, "the cursor continues the same snapshot");
    cJSON *first_item = item_of(second.data, "items")->child;

    CHECK(first_item != NULL && item_of(first_item, "signal")->valueint <= last_of_page_1, ctx,
          "page 2 continues the order");
    call_free(&second);
}

static void merges_access_points_of_one_ssid(void)
{
    const char *ctx = "scan merges BSS";

    add_scan("Office", -70, 6);
    add_scan("Lab", -50, 36);
    add_scan("Office", -40, 1);
    config_call_t call = scan_call("wifi", "");

    expect_page(&call, 2, false, "", ctx);
    cJSON *first = item_of(call.data, "items")->child;

    CHECK(first != NULL && strcmp(item_of(first, "network_id")->valuestring, "Office") == 0, ctx,
          "the merged network comes first");
    CHECK(first != NULL && item_of(first, "signal")->valueint == -40 && item_of(first, "channel")->valueint == 1, ctx,
          "the strongest access point stands for the network");
    CHECK(first != NULL && first->next != NULL && strcmp(item_of(first->next, "network_id")->valuestring, "Lab") == 0,
          ctx, "the other network follows");
    call_free(&call);
}

static void skips_hidden_networks(void)
{
    const char *ctx = "scan hidden";

    add_scan("", -20, 1);
    add_scan("Lab", -50, 36);
    config_call_t call = scan_call("wifi", "");

    expect_page(&call, 1, false, "", ctx);
    call_free(&call);
}

static void pages_a_full_sweep(void)
{
    const char *ctx = "scan full sweep";

    // MAX_SCAN_RESULTS is the most a sweep hands over: three pages, the last one short
    add_scan_spread(MAX_SCAN_RESULTS);
    config_call_t page1 = scan_call("wifi", "");
    config_call_t page2 = scan_call("wifi", "24");
    config_call_t page3 = scan_call("wifi", "48");

    expect_page(&page1, 24, true, "24", ctx);
    expect_page(&page2, 24, true, "48", ctx);
    expect_page(&page3, 16, false, "", ctx);
    call_free(&page1);
    call_free(&page2);
    call_free(&page3);
}

static void refuses_requests_it_cannot_serve(void)
{
    static const struct {
        const char *section;
        const char *cursor;
    } rows[] = {
        {"cellular", ""},
        {"bluetooth", ""},
        {"wifi", "abc"},
        {"wifi", "999"},
        {"wifi", "-1"},
        {"wifi", "30"},    // the first index past the snapshot
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        char ctx[48];

        snprintf(ctx, sizeof(ctx), "scan %s '%s'", rows[i].section, rows[i].cursor);
        config_call_t call = scan_call(rows[i].section, rows[i].cursor);

        expect_error(&call, CTPROV_ERR_INVALID_ARGUMENT, ctx);
        call_free(&call);
    }
    CHECK(fake_call_count("start_network_scan_deferred_sta") == 0, "scan refused", "a refused request starts no sweep");

    // the first index past a real snapshot
    add_scan_spread(30);
    config_call_t page = scan_call("wifi", "");

    expect_ok(&page, "scan before the refused cursor");
    call_free(&page);
    config_call_t call = scan_call("wifi", "30");

    expect_error(&call, CTPROV_ERR_INVALID_ARGUMENT, "scan cursor '30' of 30 networks");
    call_free(&call);
    CHECK(fake_call_count("start_network_scan_deferred_sta") == 1, "scan refused", "the refused page started no sweep");
}

static void cursor_dies_with_the_connection(void)
{
    const char *ctx = "scan cursor per connection";

    add_scan_spread(30);
    config_call_t call = scan_call("wifi", "");

    expect_page(&call, 24, true, "24", ctx);
    call_free(&call);

    ble_prov_config_scan_reset();
    call = scan_call("wifi", "24");
    expect_error(&call, CTPROV_ERR_INVALID_ARGUMENT, ctx);
    call_free(&call);

    call = scan_call("wifi", "");
    expect_page(&call, 24, true, "24", ctx);
    call_free(&call);
    CHECK(fake_call_count("start_network_scan_deferred_sta") == 2, ctx, "a fresh scan replaces the snapshot");
}

static void reports_failures(void)
{
    const char *ctx = "scan failures";

    fake.scan_result = AICAM_ERROR_TIMEOUT;
    config_call_t call = scan_call("wifi", "");

    expect_error(&call, CTPROV_ERR_INTERNAL_ERROR, ctx);
    call_free(&call);

    ble_prov_config_set_applying(true);
    call = scan_call("wifi", "");
    expect_error(&call, CTPROV_ERR_BUSY, ctx);
    call_free(&call);
    ble_prov_config_set_applying(false);
}

static void rejoins_the_client_link(void)
{
    const char *ctx = "scan rejoin";

    // ble_prov_config_scan() must NOT block on synchronous STA rejoin:
    // clients have a scan timeout and usually submit config.set right after.
    fake.sta_connected = false;
    fake_copy_text(fake.sta_ssid, sizeof(fake.sta_ssid), "Office");
    config_call_t call = scan_call("wifi", "");

    expect_ok(&call, ctx);
    call_free(&call);
    CHECK(fake_call_count("apply_wifi") == 0, ctx, "scan returns immediately without blocking on STA rejoin");

    // When the session closes without saving new Wi-Fi, ble_prov_config_scan_rejoin()
    // restores the client link asynchronously on the apply thread.
    fake.sta_connected = true;
    ble_prov_config_scan_rejoin();
    CHECK(fake_call_count("apply_wifi") == 0, ctx, "a connected client link is left alone");

    fake.sta_connected = false;
    ble_prov_config_scan_rejoin();
    CHECK(fake_call_count("apply_wifi") == 1 && call_index("apply_wifi ssid=Office bssid=-") != UINT32_MAX, ctx,
          "the stored network is rejoined");

    // and the join retries without the device's own access point
    fake.fail_code = AICAM_ERROR_TIMEOUT;
    fake_copy_text(fake.fail_token, sizeof(fake.fail_token), "apply_wifi");
    fake.sta_connected = false;
    ble_prov_config_scan_rejoin();
    CHECK(fake_call_count("apply_wifi") == 3 && fake_call_count("stop_interface ap") == 1 &&
              fake_call_count("start_interface ap") == 1,
          ctx, "the failed join is retried without the AP");
}

static void restores_paused_sta_when_non_wifi_config_is_applied(void)
{
    const char *ctx = "scan then non-wifi apply";

    // Connected STA gets paused by a fresh deferred-STA scan
    fake.sta_connected = true;
    fake_copy_text(fake.sta_ssid, sizeof(fake.sta_ssid), "Office");
    config_call_t scan = scan_call("wifi", "");
    expect_ok(&scan, ctx);
    call_free(&scan);
    CHECK(!fake.sta_connected, ctx, "deferred scan left STA paused");
    CHECK(fake_call_count("apply_wifi") == 0, ctx, "no synchronous STA rejoin during scan");

    // A second scan while STA is already paused must not forget the earlier pause
    scan = scan_call("wifi", "");
    expect_ok(&scan, ctx);
    call_free(&scan);

    // Submitting config.set without wifi (e.g. MQTT only) must restore STA before reloading MQTT
    config_call_t set = set_call("{\"mqtt\":{\"enable\":true,\"host\":\"broker.local\",\"port\":1883}}", ctx);
    expect_ok(&set, ctx);
    call_free(&set);
    ble_prov_config_apply();
    uint32_t wifi_idx = call_index("apply_wifi ssid=Office bssid=-");
    uint32_t mqtt_idx = call_index("mqtt_reload");
    CHECK(wifi_idx != UINT32_MAX && mqtt_idx != UINT32_MAX && wifi_idx < mqtt_idx, ctx,
          "paused STA is rejoined before MQTT reload");
    CHECK(fake.sta_connected, ctx, "STA is connected again after non-wifi apply");

    // If wifi IS configured after a scan, only the new wifi is joined (no wasted old-STA rejoin)
    fresh_device();
    fake.sta_connected = true;
    fake_copy_text(fake.sta_ssid, sizeof(fake.sta_ssid), "Office");
    scan = scan_call("wifi", "");
    expect_ok(&scan, ctx);
    call_free(&scan);
    CHECK(ble_prov_config_scan_paused_sta(), ctx, "paused-STA flag set after scan while connected");
    set = set_call("{\"wifi\":{\"ssid\":\"Lab\",\"password\":\"secret123\"}}", ctx);
    expect_ok(&set, ctx);
    call_free(&set);
    CHECK(!ble_prov_config_scan_paused_sta(), ctx, "config.set transfers paused-STA ownership to plan");
    ble_prov_config_apply();
    CHECK(fake_call_count("apply_wifi") == 1 && call_index("apply_wifi ssid=Lab bssid=-") != UINT32_MAX, ctx,
          "wifi config joins new SSID directly without rejoining old STA");

    // A concurrent scan BUSY must return BUSY and leave STA & paused-STA untouched
    fresh_device();
    fake.sta_connected = true;
    fake_copy_text(fake.sta_ssid, sizeof(fake.sta_ssid), "Office");
    fake.scan_result = AICAM_ERROR_BUSY;
    scan = scan_call("wifi", "");
    expect_error(&scan, CTPROV_ERR_BUSY, ctx);
    call_free(&scan);
    CHECK(fake.sta_connected && !ble_prov_config_scan_paused_sta(), ctx,
          "BUSY scan does not touch STA or arm rejoin");

    // A mid-scan failure (TIMEOUT) after pausing STA still arms paused-STA recovery
    fresh_device();
    fake.sta_connected = true;
    fake_copy_text(fake.sta_ssid, sizeof(fake.sta_ssid), "Office");
    fake.scan_result = AICAM_ERROR_TIMEOUT;
    scan = scan_call("wifi", "");
    expect_error(&scan, CTPROV_ERR_INTERNAL_ERROR, ctx);
    call_free(&scan);
    CHECK(!fake.sta_connected && ble_prov_config_scan_paused_sta(), ctx,
          "failed scan after pausing STA still tracks paused-STA");
    // Session reset clears paused-STA so it cannot leak across sessions
    ble_prov_config_scan_reset();
    CHECK(!ble_prov_config_scan_paused_sta(), ctx, "scan_reset clears paused-STA flag");

#if NETIF_4G_CAT1_IS_ENABLE
    // Switching comm away from Wi-Fi after a scan must NOT waste time rejoining old Wi-Fi STA
    fresh_device();
    fake.sta_connected = true;
    fake_copy_text(fake.sta_ssid, sizeof(fake.sta_ssid), "Office");
    scan = scan_call("wifi", "");
    expect_ok(&scan, ctx);
    call_free(&scan);
    set = set_call("{\"comm\":{\"type\":\"cellular\"}}", ctx);
    expect_ok(&set, ctx);
    call_free(&set);
    ble_prov_config_apply();
    CHECK(fake_call_count("apply_wifi") == 0 && call_index("switch_type 3") != UINT32_MAX, ctx,
          "switching comm away from Wi-Fi skips old STA rejoin");
#endif
}

static void caps_page_byte_budget_for_escaped_ssids(void)
{
    const char *ctx = "scan byte budget";

    // 24 SSIDs packed with control chars (each expands to \u00XX -> 6 bytes in JSON)
    for (uint32_t i = 0; i < 24; i++) {
        char ssid[32];
        memset(ssid, 0x01, 28);
        ssid[28] = (char)('A' + i);
        ssid[29] = '\0';
        fake_copy_text(fake.scan_results[i].ssid, sizeof(fake.scan_results[i].ssid), ssid);
        fake.scan_results[i].rssi = -40 - (int32_t)i;
        fake.scan_results[i].channel = 1;
    }
    fake.scan_count = 24;

    uint32_t seen = 0;
    char cursor[16] = "";
    for (int pages = 0; pages < 10; pages++) {
        config_call_t call = scan_call("wifi", cursor);
        expect_ok(&call, ctx);
        char *printed = harness_json_print(call.data, ctx);
        CHECK(printed != NULL && strlen(printed) < 3800, ctx, "page %d fits under MTU=23 limit (%zu bytes)", pages,
              printed != NULL ? strlen(printed) : 0);
        cJSON_free(printed);
        seen += (uint32_t)cJSON_GetArraySize(item_of(call.data, "items"));
        bool more = cJSON_IsTrue(item_of(call.data, "more"));
        fake_copy_text(cursor, sizeof(cursor), call_string(&call, "cursor"));
        call_free(&call);
        if (!more) {
            break;
        }
    }
    CHECK(seen == 24, ctx, "all 24 escaped SSIDs delivered across pages (got %u)", seen);
}

static void agrees_with_the_golden_shape(void)
{
    const char *ctx = "env-resp-scan-page1";
    cJSON *vector = harness_json_parse(k_env_resp_scan_page1.json_text, ctx);

    add_scan_spread(2);
    config_call_t call = scan_call("wifi", "");

    CHECK(same_keys(call.data, item_of(vector, "data")), ctx, "page keys");
    CHECK(same_keys(item_of(call.data, "items")->child, item_of(item_of(vector, "data"), "items")->child), ctx,
          "item keys");
    call_free(&call);
    cJSON_Delete(vector);
}

void test_scan(void)
{
    fresh_device();
    returns_one_page_strongest_first();
    fresh_device();
    continues_the_snapshot_with_the_cursor();
    fresh_device();
    merges_access_points_of_one_ssid();
    fresh_device();
    skips_hidden_networks();
    fresh_device();
    pages_a_full_sweep();
    fresh_device();
    refuses_requests_it_cannot_serve();
    fresh_device();
    cursor_dies_with_the_connection();
    fresh_device();
    reports_failures();
    fresh_device();
    rejoins_the_client_link();
    fresh_device();
    restores_paused_sta_when_non_wifi_config_is_applied();
    fresh_device();
    caps_page_byte_budget_for_escaped_ssids();
    fresh_device();
    agrees_with_the_golden_shape();
}
