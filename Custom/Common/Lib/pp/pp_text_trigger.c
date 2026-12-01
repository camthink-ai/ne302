/**
******************************************************************************
* @file    pp_text_trigger.c
* @author  CamThink
*
* @brief   Post-process for PP-OCRv6_tiny_det DB text detection.
*          Model output: text probability map f32 [1, H, W, 1] (values 0..1,
*          already post-sigmoid).
*          Emits one OBJECT_DETECTION box = bounding rect of pixels above
*          box_threshold, conf = max probability. Used as a "text present"
*          trigger for snapshot capture.
******************************************************************************
* @attention
*
* Copyright (c) 2026 CamThink.
* All rights reserved.
*
******************************************************************************
*/

#include "pp.h"
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "cJSON.h"
#include "mem.h"
#include "debug.h"

#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))

typedef struct {
    float conf_threshold;   /* presence: max prob >= this */
    float box_threshold;    /* pixel included in box bbox if prob >= this */
    char class_name[16];
    uint32_t map_w;
    uint32_t map_h;
} pp_text_trigger_params_t;

static int32_t init(const char *json_str, void **pp_params, void *nn_inst)
{
    (void)nn_inst;
    pp_text_trigger_params_t *pp = (pp_text_trigger_params_t *)hal_mem_alloc_any(sizeof(pp_text_trigger_params_t));
    if (!pp) {
        return -1;
    }
    memset(pp, 0, sizeof(pp_text_trigger_params_t));

    pp->conf_threshold = 0.5f;
    pp->box_threshold = 0.3f;
    pp->map_w = 512;
    pp->map_h = 288;
    strncpy(pp->class_name, "text", sizeof(pp->class_name) - 1);

    if (json_str != NULL) {
        cJSON *root = cJSON_Parse(json_str);
        if (root != NULL) {
            cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "postprocess_params");
            if (obj == NULL) {
                obj = root;
            }
            if (cJSON_IsObject(obj)) {
                cJSON *j = cJSON_GetObjectItemCaseSensitive(obj, "confidence_threshold");
                if (cJSON_IsNumber(j)) pp->conf_threshold = (float)j->valuedouble;
                j = cJSON_GetObjectItemCaseSensitive(obj, "box_threshold");
                if (cJSON_IsNumber(j)) pp->box_threshold = (float)j->valuedouble;
                j = cJSON_GetObjectItemCaseSensitive(obj, "map_width");
                if (cJSON_IsNumber(j)) pp->map_w = (uint32_t)j->valuedouble;
                j = cJSON_GetObjectItemCaseSensitive(obj, "map_height");
                if (cJSON_IsNumber(j)) pp->map_h = (uint32_t)j->valuedouble;
                j = cJSON_GetObjectItemCaseSensitive(obj, "class_names");
                if (cJSON_IsArray(j) && cJSON_IsString(cJSON_GetArrayItem(j, 0))) {
                    strncpy(pp->class_name, cJSON_GetArrayItem(j, 0)->valuestring,
                            sizeof(pp->class_name) - 1);
                }
            }
            cJSON_Delete(root);
        }
    }
    *pp_params = (void *)pp;
    return 0;
}

static int32_t deinit(void *pp_params)
{
    pp_text_trigger_params_t *pp = (pp_text_trigger_params_t *)pp_params;
    if (pp) {
        hal_mem_free(pp);
    }
    return 0;
}

static int32_t run(void *pInput[], uint32_t nb_input, void *pResult, void *pp_params, void *nn_inst)
{
    (void)nn_inst;
    pp_text_trigger_params_t *pp = (pp_text_trigger_params_t *)pp_params;
    pp_result_t *result = (pp_result_t *)pResult;

    if (nb_input < 1 || !pInput[0]) {
        return -1;
    }

    /* NHWC [1, H, W, 1]; H/W come from the map dims we were configured with
     * (json output_spec); infer from a sane stride scan instead of trusting. */
    const float *map = (const float *)pInput[0];
    uint32_t W = pp->map_w ? pp->map_w : 640;
    uint32_t H = pp->map_h ? pp->map_h : 352;

    float maxp = 0.0f;
    uint32_t cnt = 0;
    uint32_t x0 = W, y0 = H, x1 = 0, y1 = 0;
    for (uint32_t y = 0; y < H; y++) {
        const float *row = map + (size_t)y * W;
        for (uint32_t x = 0; x < W; x++) {
            float p = row[x];
            if (p > maxp) maxp = p;
            if (p >= pp->box_threshold) {
                cnt++;
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    }

    memset(result, 0, sizeof(pp_result_t));
    result->type = PP_TYPE_OD;

    LOG_DRV_DEBUG("txt: maxP=%.3f th=%.2f box_px=%u\r\n", maxp, pp->conf_threshold, cnt);

    if (maxp < pp->conf_threshold || cnt == 0) {
        result->is_valid = 0;
        return 0;
    }

    static od_detect_t detect;
    detect.x = (float)x0 / (float)W;
    detect.y = (float)y0 / (float)H;
    detect.width = (float)(x1 - x0 + 1) / (float)W;
    detect.height = (float)(y1 - y0 + 1) / (float)H;
    detect.conf = MAX(0.0f, MIN(1.0f, maxp));
    detect.class_name = pp->class_name;

    result->is_valid = 1;
    result->od.detects = &detect;
    result->od.nb_detect = 1;
    return 0;
}

static int32_t set_confidence_threshold(void *params, float threshold)
{
    pp_text_trigger_params_t *pp = (pp_text_trigger_params_t *)params;
    pp->conf_threshold = MAX(0.001f, MIN(0.999f, threshold));
    return 0;
}

static int32_t get_confidence_threshold(void *params, float *threshold)
{
    pp_text_trigger_params_t *pp = (pp_text_trigger_params_t *)params;
    *threshold = pp->conf_threshold;
    return 0;
}

static int32_t set_nms_threshold(void *params, float threshold)
{
    pp_text_trigger_params_t *pp = (pp_text_trigger_params_t *)params;
    pp->box_threshold = MAX(0.001f, MIN(0.999f, threshold));
    return 0;
}

static int32_t get_nms_threshold(void *params, float *threshold)
{
    pp_text_trigger_params_t *pp = (pp_text_trigger_params_t *)params;
    *threshold = pp->box_threshold;
    return 0;
}

static const pp_vtable_t vt = {
    .init = init,
    .run = run,
    .deinit = deinit,
    .set_confidence_threshold = set_confidence_threshold,
    .get_confidence_threshold = get_confidence_threshold,
    .set_nms_threshold = set_nms_threshold,
    .get_nms_threshold = get_nms_threshold,
};

const pp_entry_t pp_entry_text_trigger = {
    .name = "pp_text_trigger",
    .vt = &vt
};
