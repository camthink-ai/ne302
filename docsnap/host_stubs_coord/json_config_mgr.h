#ifndef STUB_JCM_COORD_H
#define STUB_JCM_COORD_H
#include "aicam_types.h"
#include <stdint.h>
typedef struct { uint8_t data_receive_qos; uint8_t data_report_qos; } mqtt_service_config_t;
aicam_result_t json_config_get_mqtt_service_config(mqtt_service_config_t *cfg);
typedef enum { CAPTURE_MODE_INSTANT=0, CAPTURE_MODE_BATCH=1, CAPTURE_MODE_SCHEDULED=2,
  CAPTURE_MODE_LOCAL_ONLY=3 } capture_mode_t;
typedef enum { CAPTURE_STORE_AUTO=0, CAPTURE_STORE_FLASH=1, CAPTURE_STORE_SD=2, CAPTURE_STORE_NONE=3 } capture_storage_t;
typedef enum { STORAGE_POLICY_WRAP=0, STORAGE_POLICY_STOP=1 } storage_policy_t;
typedef enum { UPLOAD_PROTO_MQTT=0, UPLOAD_PROTO_WEBHOOK=1 } upload_proto_t;
#define CAPTURE_SCHEDULE_MAX_NODES 8
#define CAPUP_KEEP_SENT_MAX_HOURS  (72000u)
#define CAPUP_FLASH_RECORDS_MIN    (16u)
#define CAPUP_FLASH_RECORDS_MAX    (256u)
#define CAPUP_FLASH_RECORDS_DEFAULT (32u)
typedef enum { MQTT_IMAGE_FORMAT_JPEG = 0, MQTT_IMAGE_FORMAT_PNG,
  MQTT_IMAGE_FORMAT_BMP, MQTT_IMAGE_FORMAT_RAW } mqtt_image_format_t;
typedef struct {
  char device_name[64]; char mac_address[18]; char serial_number[32];
  char hardware_version[32]; char software_version[32]; char camera_module[64];
  char extension_modules[128]; char storage_card_info[128];
  float storage_usage_percent; char power_supply_type[32];
  float battery_percent; char communication_type[64];
} device_info_config_t;
typedef struct {
    uint32_t version;
    capture_mode_t mode;
    capture_storage_t storage;
    storage_policy_t policy;
    upload_proto_t upload_protocol;
    aicam_bool_t retry_enable;
    uint8_t retry_max_attempts;
    uint16_t batch_count;
    uint8_t schedule_node_count;
    uint16_t schedule_minutes[CAPTURE_SCHEDULE_MAX_NODES];
    uint32_t keep_sent_hours;
    uint32_t max_pending_records;
    uint32_t flash_max_records;
    uint32_t upload_comm_type;
} capture_upload_config_t;
void json_config_capture_upload_defaults(capture_upload_config_t *cfg);
aicam_result_t json_config_get_capture_upload_config(capture_upload_config_t *config);
#endif
