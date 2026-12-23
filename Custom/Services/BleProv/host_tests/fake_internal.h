/*
 * Pieces shared by fake_backend.c and fake_services.c.
 */
#ifndef BLE_PROV_HOST_TESTS_FAKE_INTERNAL_H
#define BLE_PROV_HOST_TESTS_FAKE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

/// @brief Append "<token> key=value ..." to the call record.
void fake_record(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/// @brief True (once) when the call just recorded under token is the injected failure.
bool fake_failing(const char *token);

/// @brief Copy a string into a fixed buffer; always NUL-terminated.
void fake_copy_text(char *dst, size_t cap, const char *src);

#endif
