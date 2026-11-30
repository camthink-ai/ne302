#ifndef STUB_MQTT_SERVICE_H
#define STUB_MQTT_SERVICE_H
#include "aicam_types.h"
#include "nn.h"
#include <stdint.h>
typedef enum { MQTT_REPORT_CONTENT_FULL = 0, MQTT_REPORT_CONTENT_METADATA_ONLY = 1 } mqtt_report_content_t;
typedef enum { MQTT_EVENT_CONNECTED = 1, MQTT_EVENT_PUBLISHED = 2, MQTT_EVENT_ANY = 3 } ms_mqtt_event_id_t;
typedef struct {
    char     image_id[80];
    uint64_t timestamp;
    uint8_t  format;
    uint32_t width, height, size, quality;
    uint8_t  trigger_type;
} mqtt_image_metadata_t;
typedef struct { int is_valid; } mqtt_ai_result_t;
aicam_result_t mqtt_service_init_ai_result(mqtt_ai_result_t *mqtt_result,
                                           const nn_result_t *nn_result,
                                           const char *model_name,
                                           const char *model_version,
                                           uint32_t inference_time_ms);
aicam_bool_t mqtt_service_is_running(void);
aicam_bool_t mqtt_service_is_connected(void);
int  mqtt_service_publish_image_with_ai(const char *topic, const uint8_t *jpeg, uint32_t jpeg_size,
                                        const mqtt_image_metadata_t *metadata, const mqtt_ai_result_t *ai_result);
int  mqtt_service_publish_image_chunked(const char *topic, const uint8_t *jpeg, uint32_t jpeg_size,
                                        const mqtt_image_metadata_t *metadata, const mqtt_ai_result_t *ai_result,
                                        uint32_t chunk_size);
aicam_result_t mqtt_service_get_acked_msg_id(int *out_msg_id, uint32_t timeout_ms);
aicam_result_t mqtt_service_requeue_acked_msg_id(int mid);
aicam_result_t mqtt_service_wait_for_event(ms_mqtt_event_id_t event_id, aicam_bool_t wait_all, uint32_t timeout_ms);
mqtt_report_content_t mqtt_service_get_report_content(void);
#endif
