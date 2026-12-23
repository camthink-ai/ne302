/*
 * Host-side unit tests for the NE302 CT-Prov/1 BLE
 * provisioning server, GATT binding: sl_rsi_ble_ctprov.c (protocol
 * section 4). Advertising Data, Scan Response, META payload and the
 * profile layout are locked against the spec 4.2 byte tables and the Dart
 * discovery vectors (neolink packages/test_vectors advertising.dart).
 */
#include <string.h>

#include "harness.h"
#include "sl_rsi_ble_ctprov.h"

/* Dart vector adv-ne301: model_code 0x02, mac_suffix 84 C1 02, PROVISIONABLE. */
static void test_adv_data_matches_ne301_vector(void)
{
    static const uint8_t want[27] = {
        0x02, 0x01, 0x06,   /* Flags: General Discoverable, BR/EDR Not Supported */
        0x17, 0x21,         /* Service Data - 128-bit UUID, 23 bytes follow */
        0x00, 0x01, 0x7E, 0x0B, 0x4C, 0x2A, 0x6D, 0x8F,
        0x5B, 0x4B, 0x5B, 0x9D, 0x01, 0x00, 0x1E, 0x7B,   /* service UUID, little-endian */
        0x01,               /* format_version */
        0x02,               /* model_code NE301 */
        0x84, 0xC1, 0x02,   /* mac_suffix, display order */
        0x02,               /* flags: PROVISIONABLE */
    };
    const uint8_t suffix[3] = {0x84, 0xC1, 0x02};
    uint8_t adv[27];

    uint8_t len = sl_ble_ctprov_adv_data(adv, 0x02, suffix, SL_CTPROV_FLAG_PROVISIONABLE);
    CHECK(len == 27, "adv-ne301", "len %u want 27", len);
    CHECK(len == 27 && memcmp(adv, want, sizeof(want)) == 0, "adv-ne301",
          "bytes differ from the spec 4.2.2 layout / Dart vector adv-ne301");
    CHECK(len == 27 && adv[0] == 0x02 && adv[1] == 0x01 && adv[2] == 0x06, "adv-ne301",
          "the Flags AD structure must be 02 01 06");
    CHECK(len == 27 && adv[3] == 0x17 && adv[4] == 0x21, "adv-ne301",
          "the Service Data length/type must be 17 21");
    CHECK(len == 27 && adv[21] == 0x01, "adv-ne301", "format_version must be 1");

    /* NE302 advertising payload: model_code 0x05 (SL_CTPROV_MODEL_CODE_NE302). */
    len = sl_ble_ctprov_adv_data(adv, SL_CTPROV_MODEL_CODE_NE302, suffix, SL_CTPROV_FLAG_PROVISIONABLE);
    CHECK(len == 27 && adv[22] == 0x05, "adv-ne302", "model_code must be 0x05 for NE302");
}

static void test_adv_data_masks_flags_and_passes_fields_through(void)
{
    const uint8_t suffix[3] = {0xA1, 0xB2, 0xC3};
    uint8_t adv[27];

    /* Dart vector adv-reserved-bits: reserved flag bits are dropped. */
    uint8_t len = sl_ble_ctprov_adv_data(adv, 0x01, suffix, 0xFE);
    CHECK(len == 27 && adv[26] == 0x02, "adv-reserved-bits", "flags 0xFE must mask to 0x02");
    len = sl_ble_ctprov_adv_data(adv, 0x01, suffix, 0xFF);
    CHECK(len == 27 && adv[26] == 0x03, "adv-flags-mask", "flags 0xFF must mask to 0x03");
    /* Dart vector adv-busy: BUSY alone passes through. */
    len = sl_ble_ctprov_adv_data(adv, 0x01, suffix, SL_CTPROV_FLAG_BUSY);
    CHECK(len == 27 && adv[26] == 0x01, "adv-busy", "BUSY must pass through unmasked");
    /* Dart vector adv-not-provisionable: flags 0 stays 0. */
    len = sl_ble_ctprov_adv_data(adv, 0x01, suffix, 0x00);
    CHECK(len == 27 && adv[26] == 0x00, "adv-not-provisionable", "flags 0 must stay 0");
    /* Dart vector adv-unknown-model: model_code and mac_suffix pass through. */
    len = sl_ble_ctprov_adv_data(adv, 0x3C, suffix, 0x02);
    CHECK(len == 27 && adv[22] == 0x3C && adv[23] == 0xA1 && adv[24] == 0xB2 && adv[25] == 0xC3,
          "adv-unknown-model", "model_code and mac_suffix must pass through unchanged");
}

static void test_profile_init_layout(void)
{
    static const uint8_t service_uuid[SL_BLE_GATT_UUID128_LEN] = {
        0x00, 0x01, 0x7E, 0x0B, 0x4C, 0x2A, 0x6D, 0x8F, 0x5B, 0x4B, 0x5B, 0x9D, 0x01, 0x00, 0x1E, 0x7B
    };
    static const uint8_t want_props[SL_CTPROV_CHAR_COUNT] = {
        SL_BLE_GATT_PROP_WRITE, SL_BLE_GATT_PROP_INDICATE, SL_BLE_GATT_PROP_READ
    };
    static const bool want_encrypted[SL_CTPROV_CHAR_COUNT] = {true, true, false};
    sl_ble_gatt_char_t chars[SL_CTPROV_CHAR_COUNT];
    sl_ble_gatt_profile_t profile;

    sl_ble_ctprov_profile_init(&profile, chars);
    CHECK(profile.char_count == SL_CTPROV_CHAR_COUNT, "profile", "char_count must be 3");
    CHECK(profile.chars == chars, "profile", "the profile must keep the caller's char array");
    CHECK(memcmp(profile.uuid128, service_uuid, SL_BLE_GATT_UUID128_LEN) == 0, "profile",
          "service UUID must be 7B1E0001-9D5B-4B5B-8F6D-2A4C0B7E0100 little-endian");
    for (int i = 0; i < SL_CTPROV_CHAR_COUNT; i++) {
        bool uuid_ok = true;

        for (int b = 0; b < SL_BLE_GATT_UUID128_LEN; b++) {
            uint8_t want = (b == 12) ? (uint8_t)(i + 2) : service_uuid[b];

            if (chars[i].uuid128[b] != want) {
                uuid_ok = false;
            }
        }
        CHECK(uuid_ok, "profile", "char %d UUID must differ from the service only in 000%d", i,
              i + 2);
        CHECK(chars[i].property == want_props[i], "profile", "char %d property must be 0x%02X", i,
              want_props[i]);
        CHECK(chars[i].encrypted == want_encrypted[i], "profile", "char %d encrypted flag", i);
    }
}

static void test_name_valid_table(void)
{
    static const char *const accepted[] = {
        "NE302-2A3539",       /* this server's name */
        "NE301-2A3539",       /* sibling NE301 model */
        "NE-ABCDEF",          /* Dart vector name-min-9 */
        "NE12345678-ABCDEF",  /* Dart vector name-max-17 */
        "NE101-A1B2C3",       /* Dart vector name-baseline */
        "EK410-A1B2C3",       /* Dart vector name-ek410 */
    };
    static const char *const rejected[] = {
        "N1-A1B2C",           /* 8 bytes: too short */
        "NE123456789-A1B2C3", /* 18 bytes: too long */
        "ne301-2a3539",       /* lowercase */
        "NE301-2A35_9",       /* underscore */
        "NE301 2A3539",       /* space */
        "NE-301-2A3539",      /* two dashes */
        "N-1234567",          /* dash before position 2 */
        "NE301-2A353",        /* suffix only 5 characters */
        "NE301-2A35393",      /* suffix 7 characters */
        "",
    };

    for (size_t i = 0; i < sizeof(accepted) / sizeof(accepted[0]); i++) {
        CHECK(sl_ble_ctprov_name_is_valid(accepted[i]), "name", "'%s' must be accepted", accepted[i]);
    }
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
        CHECK(!sl_ble_ctprov_name_is_valid(rejected[i]), "name", "'%s' must be rejected", rejected[i]);
    }
    CHECK(!sl_ble_ctprov_name_is_valid(NULL), "name", "NULL must be rejected");
}

static void test_scan_response(void)
{
    static const uint8_t want[14] = {
        0x0D, 0x09, 'N', 'E', '3', '0', '2', '-', '2', 'A', '3', '5', '3', '9'
    };
    uint8_t out[31];

    uint8_t len = sl_ble_ctprov_scan_response(out, "NE302-2A3539");
    CHECK(len == 14, "scan-rsp", "len %u want 14", len);
    CHECK(len == 14 && memcmp(out, want, sizeof(want)) == 0, "scan-rsp",
          "bytes must be 0D 09 plus the 12-byte name (Dart _scanRsp form)");
    /* name-baseline twin: NE101-A1B2C3 is the spec 4.2.3 worked example. */
    len = sl_ble_ctprov_scan_response(out, "NE101-A1B2C3");
    CHECK(len == 14 && out[0] == 0x0D && out[1] == 0x09 &&
              memcmp(&out[2], "NE101-A1B2C3", 12) == 0,
          "scan-rsp", "the spec 4.2.3 example must round-trip");
    /* name-max-17: the longest name stays inside the 31-byte cap. */
    len = sl_ble_ctprov_scan_response(out, "NE12345678-ABCDEF");
    CHECK(len == 19, "scan-rsp", "17-byte name must give 19 bytes, got %u", len);
    CHECK(len == 19 && len <= SL_BLE_GATT_ADV_DATA_MAX, "scan-rsp",
          "the longest scan response must stay within 31 bytes");
    CHECK(sl_ble_ctprov_scan_response(out, "ne301-2a3539") == 0, "scan-rsp",
          "an invalid name must be refused");
    CHECK(sl_ble_ctprov_scan_response(out, NULL) == 0, "scan-rsp", "NULL must be refused");
}

static void test_meta(void)
{
    uint8_t meta[SL_CTPROV_META_MAX_LEN];

    uint8_t len = sl_ble_ctprov_meta(meta, "NE302-2A3539", SL_CTPROV_FLAG_PROVISIONABLE);
    CHECK(len == 15, "meta", "len %u want 15", len);
    CHECK(len == 15 && meta[0] == 0x01 && meta[1] == 0x02 && meta[2] == 12, "meta",
          "header must be version 1, flags, name length 12 (Dart meta-baseline form)");
    CHECK(len == 15 && memcmp(&meta[3], "NE302-2A3539", 12) == 0, "meta", "name bytes differ");
    /* meta-max-20: the 17-byte name lands exactly on the cap. */
    len = sl_ble_ctprov_meta(meta, "NE12345678-ABCDEF", 0x02);
    CHECK(len == SL_CTPROV_META_MAX_LEN, "meta",
          "17-byte name must give exactly SL_CTPROV_META_MAX_LEN, got %u", len);
    /* flags are masked exactly like the advertising flags. */
    len = sl_ble_ctprov_meta(meta, "NE302-2A3539", 0xFF);
    CHECK(len == 15 && meta[1] == 0x03, "meta", "flags 0xFF must mask to 0x03");
    CHECK(sl_ble_ctprov_meta(meta, "ne301-2a3539", 0x02) == 0, "meta",
          "an invalid name must be refused");
    CHECK(sl_ble_ctprov_meta(meta, NULL, 0x02) == 0, "meta", "NULL must be refused");
}

int main(void)
{
    test_adv_data_matches_ne301_vector();
    test_adv_data_masks_flags_and_passes_fields_through();
    test_profile_init_layout();
    test_name_valid_table();
    test_scan_response();
    test_meta();
    return harness_report("adv-meta");
}
