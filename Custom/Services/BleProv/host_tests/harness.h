/*
 * Shared pieces of the CT-Prov/1 BLE server host tests: one CHECK macro for
 * every suite and a few cJSON helpers. The counters live in harness.c so that
 * several test_*.c files can be linked into one executable.
 */
#ifndef BLE_PROV_HOST_TESTS_HARNESS_H
#define BLE_PROV_HOST_TESTS_HARNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "cJSON.h"

/// @brief Count one check; prints the failures with their test and line.
void harness_check(bool ok, const char *ctx, const char *func, int line, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));

/// @brief Print "N checks, M failures" and return the process exit code.
int harness_report(const char *suite);

#define CHECK(cond, ctx, fmt, ...) \
    harness_check((cond), (ctx), __func__, __LINE__, "" fmt, ##__VA_ARGS__)

/// @brief cJSON_Parse, counting a failure instead of returning NULL silently.
cJSON *harness_json_parse(const char *text, const char *ctx);

/// @brief Unformatted JSON text of a tree (cJSON_PrintUnformatted); never NULL
/// for a valid tree, but checked anyway.
char *harness_json_print(const cJSON *item, const char *ctx);

/// @brief Structural, key-order-insensitive comparison of two JSON texts.
bool harness_json_equal(const char *actual, const char *expected, const char *ctx);

#endif
