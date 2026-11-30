#ifndef STUB_STORAGE_COORD_H
#define STUB_STORAGE_COORD_H
#include <stdint.h>
#include <stddef.h>
#define NVS_USER 1
typedef struct { uint64_t free_KBytes; uint64_t total_KBytes; } storage_disk_info_t;
int   storage_nvs_read(int type, const char *key, void *data, size_t len);
int   storage_nvs_write(int type, const char *key, const void *data, size_t len);
aicam_result_t storage_get_disk_info(storage_disk_info_t *info);
uint64_t storage_free_bytes(void);
void  storage_track(const char *op, const char *path);
int   storage_target(void);
int   storage_is_lfs_mounted(void);
aicam_result_t storage_get_disk_info(storage_disk_info_t *info);
#endif
