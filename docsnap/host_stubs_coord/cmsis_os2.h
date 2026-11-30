/* Host-test stub: cooperative single-thread CMSIS-RTOS2 emulation */
#ifndef STUB_CMSIS_OS2_H
#define STUB_CMSIS_OS2_H
#include <stdint.h>
#include <stddef.h>
typedef void *osThreadId_t;
typedef void *osEventFlagsId_t;
typedef void *osMutexId_t;
typedef void *osMessageQueueId_t;
typedef int osStatus_t;
typedef struct { const char *name; void *stack_mem; uint32_t stack_size; int32_t priority; } osThreadAttr_t;
typedef struct { const char *name; void *cb_mem; uint32_t cb_size; void *mq_mem; uint32_t mq_size; } osMessageQueueAttr_t;
#define osPriorityBelowNormal 40
#define osOK 0
#define osFlagsErrorTimeout 0xFFFFFFFEu
#define osWaitForever 0xFFFFFFFFu
extern uint32_t harness_pending;
extern uint32_t harness_delay_calls;
static inline osEventFlagsId_t osEventFlagsNew(const void *a){(void)a;return (void*)1;}
static inline uint32_t osEventFlagsSet(osEventFlagsId_t f,uint32_t fl){(void)f;harness_pending|=fl;return fl;}
static inline uint32_t osEventFlagsWait(osEventFlagsId_t f,uint32_t want,uint32_t opt,uint32_t to){
  (void)f;(void)opt;(void)to;
  if (harness_pending & want) { uint32_t g = harness_pending & want; return g; }
  return osFlagsErrorTimeout;
}
static inline osMutexId_t osMutexNew(const void *a){(void)a;return (void*)1;}
static inline int osMutexAcquire(osMutexId_t m,uint32_t to){(void)m;(void)to;return osOK;}
static inline int osMutexRelease(osMutexId_t m){(void)m;return osOK;}
static inline int osMutexDelete(osMutexId_t m){(void)m;return osOK;}
static inline uint32_t osEventFlagsClear(osEventFlagsId_t f, uint32_t fl){(void)f; harness_pending &= ~fl; return fl;}
static inline int osEventFlagsDelete(osEventFlagsId_t f){(void)f;return osOK;}
static inline osMessageQueueId_t osMessageQueueNew(uint32_t cap, size_t sz, const void *a){(void)cap;(void)sz;(void)a;return (void*)3;}
static inline int osMessageQueuePut(osMessageQueueId_t q,const void *p,uint8_t prio,uint32_t to){(void)q;(void)p;(void)prio;(void)to;return osOK;}
static inline int osMessageQueueGet(osMessageQueueId_t q,void *p,uint8_t *prio,uint32_t to){(void)q;(void)p;(void)prio;(void)to;return -1;}
static inline int osMessageQueueDelete(osMessageQueueId_t q){(void)q;return osOK;}
extern void harness_osThreadNew_hook(void(*fn)(void*), void *arg);
static inline osThreadId_t osThreadNew(void(*fn)(void*),void *arg,const osThreadAttr_t *a){ (void)a; harness_osThreadNew_hook(fn,arg); return (void*)4; }
static inline int osThreadTerminate(osThreadId_t t){(void)t;return osOK;}
static inline int osThreadJoin(osThreadId_t t){(void)t;return osOK;}
extern void harness_advance_time(uint32_t ms);   /* test-provided fake-clock driver */
static inline void osDelay(uint32_t ms){ (void)ms; harness_delay_calls++; harness_advance_time(ms); }
#endif
