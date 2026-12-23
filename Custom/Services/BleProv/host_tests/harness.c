#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "harness.h"

static int g_checks;
static int g_failures;

void harness_check(bool ok, const char *ctx, const char *func, int line, const char *fmt, ...)
{
    va_list args;

    g_checks++;
    if (ok) {
        return;
    }
    g_failures++;
    va_start(args, fmt);
    printf("FAIL [%s] %s:%d: ", ctx, func, line);
    vprintf(fmt, args);
    va_end(args);
    putchar('\n');
}

int harness_report(const char *suite)
{
    printf("%s: %d checks, %d failures\n", suite, g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}

cJSON *harness_json_parse(const char *text, const char *ctx)
{
    cJSON *root = cJSON_Parse(text);

    if (root == NULL) {
        harness_check(false, ctx, "harness_json_parse", __LINE__, "not valid JSON: %s", text);
    }
    return root;
}

char *harness_json_print(const cJSON *item, const char *ctx)
{
    char *text = cJSON_PrintUnformatted(item);

    if (text == NULL) {
        harness_check(false, ctx, "harness_json_print", __LINE__, "tree could not be printed");
    }
    return text;
}

bool harness_json_equal(const char *actual, const char *expected, const char *ctx)
{
    cJSON *actual_root = cJSON_Parse(actual);
    cJSON *expected_root = cJSON_Parse(expected);
    bool equal = (actual_root != NULL) && (expected_root != NULL) && cJSON_Compare(actual_root, expected_root, true);

    if (!equal) {
        harness_check(false, ctx, "harness_json_equal", __LINE__, "got %s, want %s", actual, expected);
    }
    cJSON_Delete(actual_root);
    cJSON_Delete(expected_root);
    return equal;
}
