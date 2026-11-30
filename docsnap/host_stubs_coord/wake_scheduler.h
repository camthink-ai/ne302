#ifndef STUB_WAKE_SCHED_H
#define STUB_WAKE_SCHED_H
#include "aicam_types.h"
#include <stdint.h>
#define WAKE_DUTY_MAX           (16u)
#define WAKE_TOLERANCE_SEC      (60u)
typedef enum { WAKE_DUTY_CAPTURE = 0, WAKE_DUTY_UPLOAD_FLUSH = 1 } wake_duty_t;
typedef struct { uint32_t duty; } wake_event_t;
int wake_scheduler_due_events(uint64_t now_unix_sec, uint64_t from_unix_sec,
                              uint64_t to_unix_sec, wake_event_t *out_events,
                              int max_events);
aicam_result_t wake_scheduler_invalidate(void);
aicam_result_t wake_scheduler_next_event(uint64_t now_unix_sec, uint32_t duty, wake_event_t *out);
#endif
