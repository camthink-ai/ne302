#ifndef STUB_SI_COORD_H
#define STUB_SI_COORD_H
#include "aicam_types.h"
typedef enum { SERVICE_STATE_UNINITIALIZED=0, SERVICE_STATE_INITIALIZED, SERVICE_STATE_RUNNING, SERVICE_STATE_ERROR } service_state_t;
#define SERVICE_READY_STA              0x0001
#define SERVICE_READY_NETIF_ALL_FAILED 0x0002
uint32_t service_get_ready_flags(void);
aicam_result_t service_wait_for_ready(uint32_t flags, aicam_bool_t wait_all, uint32_t timeout_ms);
#endif
