/**
******************************************************************************
* @file    pp_od_dcnn_uf.c
* @author  CamThink
*
* @brief   Post-process for DocCornerNet (SimCC margins + presence logit).
*          Model outputs three float32 buffers (order = wrapper export order):
*            [0] simcc_x layer: 4 Y-margin distributions over 224 bins  [1,4,224]
*            [1] simcc_y layer: 4 X-margin distributions over 224 bins  [1,4,224]
*            [2] score logit: pre-sigmoid document presence         [1,1]
*          Decode (soft-argmax, tau=1.0) mirrors SimCCDecode:
*            coord = sum(softmax(margins) * bin_centers)
*          Emits one OBJECT_DETECTION box = axis-aligned bbox of the 4 corners.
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

#define DCNN_NUM_BINS   224
#define DCNN_NUM_COORDS 4

/* Per-instance parameters */
typedef struct {
    float conf_threshold;        /* applied on sigmoid(logit) */
    float score_logit_threshold; /* derived logit form */
    char class_name[16];
} pp_od_dcnn_uf_params_t;

static float sigmoidf(float x)
{
    if (x >= 0.0f) {
        return 1.0f / (1.0f + expf(-x));
    }
    float z = expf(x);
    return z / (1.0f + z);
}

static float logit_from_threshold(float p)
{
    if (p <= 0.001f) return -6.9f;
    if (p >= 0.999f) return 6.9f;
    return logf(p / (1.0f - p));
}

/*
Example JSON configuration:
"postprocess_params": {
  "confidence_threshold": 0.90,
  "class_names": ["document"]
}
*/
static int32_t init(const char *json_str, void **pp_params, void *nn_inst)
{
    (void)nn_inst;
    pp_od_dcnn_uf_params_t *pp = (pp_od_dcnn_uf_params_t *)hal_mem_alloc_any(sizeof(pp_od_dcnn_uf_params_t));
    if (!pp) {
        return -1;
    }
    memset(pp, 0, sizeof(pp_od_dcnn_uf_params_t));

    pp->conf_threshold = 0.90f;
    strncpy(pp->class_name, "document", sizeof(pp->class_name) - 1);

    if (json_str != NULL) {
        cJSON *root = cJSON_Parse(json_str);
        if (root != NULL) {
            cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "postprocess_params");
            if (obj == NULL) {
                obj = root;
            }
            if (cJSON_IsObject(obj)) {
                cJSON *conf_th = cJSON_GetObjectItemCaseSensitive(obj, "confidence_threshold");
                if (cJSON_IsNumber(conf_th)) {
                    pp->conf_threshold = (float)conf_th->valuedouble;
                }
                cJSON *names = cJSON_GetObjectItemCaseSensitive(obj, "class_names");
                if (cJSON_IsArray(names) && cJSON_IsString(cJSON_GetArrayItem(names, 0))) {
                    strncpy(pp->class_name, cJSON_GetArrayItem(names, 0)->valuestring,
                            sizeof(pp->class_name) - 1);
                }
            }
            cJSON_Delete(root);
        }
    }
    pp->score_logit_threshold = logit_from_threshold(pp->conf_threshold);

    *pp_params = (void *)pp;
    return 0;
}

static int32_t deinit(void *pp_params)
{
    pp_od_dcnn_uf_params_t *pp = (pp_od_dcnn_uf_params_t *)pp_params;
    if (pp) {
        hal_mem_free(pp);
    }
    return 0;
}

/* Soft-argmax decode of one [4, 224] margin matrix -> 4 coords in [0,1] */
static void decode_margins(const float *m, float *out4)
{
    float centers[DCNN_NUM_BINS];
    for (int b = 0; b < DCNN_NUM_BINS; b++) {
        centers[b] = (float)b / (float)(DCNN_NUM_BINS - 1);
    }
    for (int c = 0; c < DCNN_NUM_COORDS; c++) {
        const float *row = m + (size_t)c * DCNN_NUM_BINS;
        float mx = row[0];
        for (int b = 1; b < DCNN_NUM_BINS; b++) {
            mx = MAX(mx, row[b]);
        }
        float acc = 0.0f, wsum = 0.0f;
        for (int b = 0; b < DCNN_NUM_BINS; b++) {
            float w = expf(row[b] - mx);
            acc += w * centers[b];
            wsum += w;
        }
        out4[c] = acc / wsum;
    }
}

static int32_t run(void *pInput[], uint32_t nb_input, void *pResult, void *pp_params, void *nn_inst)
{
    (void)nn_inst;
    pp_od_dcnn_uf_params_t *pp = (pp_od_dcnn_uf_params_t *)pp_params;
    pp_result_t *result = (pp_result_t *)pResult;

    if (nb_input < 3 || !pInput[0] || !pInput[1] || !pInput[2]) {
        return -1;
    }

    const float *m_x = (const float *)pInput[0];  /* simcc_x layer -> Y coords */
    const float *m_y = (const float *)pInput[1];  /* simcc_y layer -> X coords */
    const float *logit_p = (const float *)pInput[2];

    float logit = logit_p[0];
    float score = sigmoidf(logit);

    /* TEMP DEBUG (DocCornerNet bring-up): unconditional, before threshold */
    LOG_DRV_DEBUG("dcnn: logit=%.3f m0=[%.2f %.2f %.2f %.2f] m1=[%.2f %.2f %.2f %.2f]\r\n",
                  logit, m_x[0], m_x[1], m_x[2], m_x[3],
                  m_y[0], m_y[1], m_y[2], m_y[3]);

    memset(result, 0, sizeof(pp_result_t));
    result->type = PP_TYPE_OD;

    if (logit < pp->score_logit_threshold) {
        result->is_valid = 0;
        return 0;
    }

    float ys[DCNN_NUM_COORDS], xs[DCNN_NUM_COORDS];
    decode_margins(m_x, ys);
    decode_margins(m_y, xs);

    /* TEMP DEBUG (DocCornerNet bring-up) */
    LOG_DRV_DEBUG("dcnn: logit=%.2f th=%.2f xs=[%.2f %.2f %.2f %.2f] ys=[%.2f %.2f %.2f %.2f]\r\n",
                  logit, pp->score_logit_threshold,
                  xs[0], xs[1], xs[2], xs[3], ys[0], ys[1], ys[2], ys[3]);

    float x0 = 1.0f, y0 = 1.0f, x1 = 0.0f, y1 = 0.0f;
    for (int i = 0; i < DCNN_NUM_COORDS; i++) {
        x0 = MIN(x0, xs[i]);
        y0 = MIN(y0, ys[i]);
        x1 = MAX(x1, xs[i]);
        y1 = MAX(y1, ys[i]);
    }

    static od_detect_t detect;   /* single box, no dynamic alloc */
    detect.x = MAX(0.0f, MIN(1.0f, x0));
    detect.y = MAX(0.0f, MIN(1.0f, y0));
    detect.width = MAX(0.0f, MIN(1.0f - detect.x, x1 - x0));
    detect.height = MAX(0.0f, MIN(1.0f - detect.y, y1 - y0));
    detect.conf = MAX(0.0f, MIN(1.0f, score));
    detect.class_name = pp->class_name;

    result->is_valid = 1;
    result->od.detects = &detect;
    result->od.nb_detect = 1;
    return 0;
}

static int32_t set_confidence_threshold(void *params, float threshold)
{
    pp_od_dcnn_uf_params_t *pp = (pp_od_dcnn_uf_params_t *)params;
    pp->conf_threshold = MAX(0.001f, MIN(0.999f, threshold));
    pp->score_logit_threshold = logit_from_threshold(pp->conf_threshold);
    return 0;
}

static int32_t get_confidence_threshold(void *params, float *threshold)
{
    pp_od_dcnn_uf_params_t *pp = (pp_od_dcnn_uf_params_t *)params;
    *threshold = pp->conf_threshold;
    return 0;
}

static int32_t set_nms_threshold(void *params, float threshold)
{
    (void)params;
    (void)threshold;
    return 0;   /* single box, NMS not applicable */
}

static int32_t get_nms_threshold(void *params, float *threshold)
{
    (void)params;
    *threshold = 0.0f;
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

const pp_entry_t pp_entry_od_dcnn_uf = {
    .name = "pp_od_dcnn_uf",
    .vt = &vt
};
