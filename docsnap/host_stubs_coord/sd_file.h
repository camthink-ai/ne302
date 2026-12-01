#ifndef STUB_SD_FILE_H
#define STUB_SD_FILE_H
#include <stdint.h>
uint32_t sd_media_generation(void);
int sd_is_media_open(void);
int sd_is_detected(void);
typedef struct { uint64_t free_KBytes; uint64_t total_KBytes; } sd_disk_info_t;
aicam_result_t sd_get_disk_info(sd_disk_info_t *info);
aicam_result_t sd_wait_ready_for_open(uint32_t timeout_ms);
#endif
