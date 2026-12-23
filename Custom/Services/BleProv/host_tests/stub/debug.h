/*
 * Host-test stand-in for Custom/Core/Log/debug.h. The service logs keep their
 * printf format so that the host compiler still checks them; fake_backend.c
 * drops the output unless BLE_PROV_HOST_TEST_LOG is defined.
 */
#ifndef BLE_PROV_HOST_TESTS_STUB_DEBUG_H
#define BLE_PROV_HOST_TESTS_STUB_DEBUG_H

void host_test_log(const char *level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#define LOG_SVC_ERROR(fmt, ...) host_test_log("error", fmt, ##__VA_ARGS__)
#define LOG_SVC_WARN(fmt, ...) host_test_log("warn", fmt, ##__VA_ARGS__)
#define LOG_SVC_INFO(fmt, ...) host_test_log("info", fmt, ##__VA_ARGS__)

#endif
