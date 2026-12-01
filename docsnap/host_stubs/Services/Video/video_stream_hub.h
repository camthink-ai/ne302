/* Host-test stub: video stream hub.
 * docsnap only uses subscribe/unsubscribe as a pipeline keep-alive; the
 * frame payload is discarded by its callback, so the stub hands out a fake
 * subscriber id and does nothing else. */
#ifndef STUB_VIDEO_STREAM_HUB_H
#define STUB_VIDEO_STREAM_HUB_H
#include "aicam_types.h"
#include <stdint.h>

typedef struct { int _opaque; } video_hub_frame_t;
typedef aicam_result_t (*video_hub_frame_callback_t)(const video_hub_frame_t *frame,
                                                     void *user_data);
typedef void (*video_hub_sps_pps_callback_t)(void);
typedef int32_t video_hub_subscriber_id_t;
#define VIDEO_HUB_INVALID_SUBSCRIBER_ID (-1)
typedef enum { VIDEO_HUB_SUBSCRIBER_CUSTOM } video_hub_subscriber_type_t;

static inline video_hub_subscriber_id_t video_hub_subscribe(
    video_hub_subscriber_type_t type, video_hub_frame_callback_t frame_cb,
    video_hub_sps_pps_callback_t sps_pps_cb, void *user_data)
{ (void)type; (void)frame_cb; (void)sps_pps_cb; (void)user_data; return 42; }

static inline aicam_result_t video_hub_unsubscribe(video_hub_subscriber_id_t id)
{ (void)id; return AICAM_OK; }

#endif
