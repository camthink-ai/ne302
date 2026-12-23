/*
 * Entry point of the config layer suite: every suite starts from a freshly
 * reset fake device, and nothing may stay allocated afterwards.
 */
#include "config_test_util.h"
#include "fake_backend.h"
#include "harness.h"

int main(void)
{
    test_caps();
    test_info();
    test_set();
    test_apply();
    test_scan();
    test_get();
    CHECK(fake_allocs_live() == 0, "leaks", "%u block(s) never returned to buffer_free()",
          fake_allocs_live());
    return harness_report("config");
}
