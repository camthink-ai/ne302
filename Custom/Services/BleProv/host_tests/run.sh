#!/usr/bin/env bash
# Host build + run for the CT-Prov/1 BLE provisioning server: the codec,
# dispatcher and config layer in Custom/Services/BleProv plus the GATT
# profile / advertising builders of Custom/Hal/Network/sl_rsi_ble.
#
# The production sources compile unmodified. Only the device headers in stub/
# are replaced: buffer sizes and enum values there are copied from the real
# headers, so keep the stubs in step when those headers change.
#
# ct_prov_vectors.h holds the golden vectors of the NeoLinker repo
# (packages/test_vectors) and is committed. Regenerate it after they change:
#   cd <neolink>/packages/test_vectors
#   dart run bin/export_c.dart <this directory>/ct_prov_vectors.h
#
# Usage:   ./run.sh               build and run every suite
#          COVERAGE=1 ./run.sh    also print line coverage of the production sources
#          CC=clang ./run.sh      use another host compiler
set -euo pipefail
cd "$(dirname "$0")"

CC="${CC:-gcc}"
ROOT="$(cd ../../../.. && pwd)"
BUILD="${BUILD:-build}"
CJSON_DIR="$ROOT/Custom/Common/Lib/cJSON"
CTPROV_SRC="$ROOT/Custom/Hal/Network/sl_rsi_ble/sl_rsi_ble_ctprov.c"

# BLE_PROV_HOST_TEST_LOG=1 copies the service logs of the config layer to stderr.
CFLAGS_LOG=""
if [ "${BLE_PROV_HOST_TEST_LOG:-0}" = "1" ]; then
    CFLAGS_LOG="-DBLE_PROV_HOST_TEST_LOG=1"
fi

CFLAGS="-std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-omit-frame-pointer $CFLAGS_LOG"
INC="-I. -I.. -Istub -I$CJSON_DIR -I$ROOT/Appli/Core/Inc -I$ROOT/Custom/Hal/Network/sl_rsi_ble -DSLI_SI91X_ENABLE_BLE"

LDFLAGS="-fsanitize=address,undefined"
if [ "${COVERAGE:-0}" = "1" ]; then
    CFLAGS="$CFLAGS --coverage"
    LDFLAGS="$LDFLAGS --coverage"
fi

# build_and_run <name> <extra cflags> <sources...>: compile every source into
# its own directory per executable, then link and run. Object files keep the
# coverage data inside the build directory and apart from the other suites.
build_and_run() {
    local name="$1"
    local extra="$2"
    local dir="$BUILD/$1"
    local objects=""
    shift 2
    mkdir -p "$dir"
    # coverage data of an earlier run would be refused by the new objects
    [ "${COVERAGE:-0}" = "1" ] && rm -f "$dir"/*.gcda
    for src in "$@"; do
        local src_flags=""
        if [ "$(basename "$src")" = "cJSON.c" ]; then
            src_flags="-Wno-deprecated-declarations"
        fi
        # shellcheck disable=SC2086
        "$CC" $CFLAGS $extra $src_flags "$src" $INC -c -o "$dir/$(basename "${src%.c}").o" || return
        objects="$objects $dir/$(basename "${src%.c}").o"
    done
    # shellcheck disable=SC2086
    "$CC" $LDFLAGS $objects -o "$dir/$name" || return
    "$dir/$name" | sed "s/^/[$name] /"
}

build_and_run test_codec "" \
    test_codec.c ../ct_prov_codec.c harness.c "$CJSON_DIR/cJSON.c"

build_and_run test_dispatch "" \
    test_dispatch.c ../ct_prov_dispatch.c harness.c "$CJSON_DIR/cJSON.c"

build_and_run test_adv_meta "" \
    test_adv_meta.c "$CTPROV_SRC" harness.c "$CJSON_DIR/cJSON.c"

CONFIG_SOURCES="test_config_main.c config_test_util.c test_caps.c test_info.c test_set.c test_apply.c \
test_scan.c test_get.c fake_backend.c fake_services.c ../ble_prov_config.c ../ct_prov_dispatch.c \
$CTPROV_SRC harness.c $CJSON_DIR/cJSON.c"

# Every network interface of the firmware enabled: the fake unit then has
# every network, Wi-Fi, cellular, HaLow and Ethernet
# shellcheck disable=SC2086
build_and_run test_config "" $CONFIG_SOURCES

# The same suite on a Wi-Fi-only build (the firmware gets that build by
# editing netif_manager.h; only its HaLow switch is a command-line define).
# The fake unit then has Wi-Fi alone: the other networks and comm stay
# undeclared and config.set must refuse them.
# shellcheck disable=SC2086
build_and_run test_config_wifi_only "-DNETIF_WIFI_HALOW_IS_ENABLE=0 -DNETIF_4G_CAT1_IS_ENABLE=0 \
-DNETIF_ETH_WAN_IS_ENABLE=0" $CONFIG_SOURCES

if [ "${COVERAGE:-0}" = "1" ]; then
    # report <suite> <module>: line coverage of one production source in its own suite
    report() {
        (cd "$BUILD/$1" && gcov "$2.gcno" 2>/dev/null | grep -m1 "Lines executed" | sed "s/^/  $2.c: /")
    }
    echo "line coverage of the production sources:"
    report test_codec ct_prov_codec
    report test_dispatch ct_prov_dispatch
    report test_adv_meta sl_rsi_ble_ctprov
    report test_config ble_prov_config
fi
