#ifndef STUB_WEBHOOK_H
#define STUB_WEBHOOK_H
#include "aicam_types.h"
aicam_bool_t webhook_service_is_enabled(void);
aicam_result_t webhook_service_push_capture(uint8_t *jpeg, uint32_t size,
                                            const void *meta, const void *ai);
aicam_result_t webhook_service_wait_pending(uint32_t timeout_ms);
#endif
