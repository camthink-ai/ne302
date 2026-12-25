#include <assert.h>
#include <stdint.h>
#include "cmw_camera.h"
#include "camera.h"
#include "common_utils.h"
#include "debug.h"
#include "mem.h"
#include "stm32n6xx_hal.h"
#include "rcc_ic_auto.h"
#include "isp_param_conf.h"
#include "isp_api.h"
#include "isp_core.h"
#include "isp_services.h"
#include "json_config_mgr.h"    /* IMAGE_ISP_MODE_* for camera_fill_isp_iq_for_mode */
#include "board_hw.h"           /* board_is_ir() for the IR-CUT filter */
#include "cmw_os04c10.h"        /* CMW_OS04C10 exposure-cap override (motion-blur) */
#include "os04c10_reg.h"        /* OS04C10_EXPOSURE_MAX */
#include "main.h"               /* IR_CUT_A_* pin defines */

/* AE restart state handed to the ISP middleware (QS fast wake): the AE loop
 * writes its latest convergent exposure/gain here on every update, and AEC
 * init resumes from it on camera restart (same session, or after wake when
 * re-seeded from NVS "ae_state"). */
static ISP_RestartStateTypeDef s_ae_restart_state = {0};

void camera_ae_get_last(uint32_t *exposure_us, uint32_t *gain_mdb)
{
    if (exposure_us) *exposure_us = s_ae_restart_state.sensorExposure;
    if (gain_mdb)    *gain_mdb    = s_ae_restart_state.sensorGain;
}

int camera_ae_set_last(uint32_t exposure_us, uint32_t gain_mdb)
{
    /* AEC init writes the restart exposure directly, before the first AE pass.
     * Keep the learned seed but honor a cap tightened since the last wake. */
    const uint32_t cap_us = camera_exposure_cap_get();
    if (exposure_us < 100U) exposure_us = 100U;               /* garbage guard */
    if (exposure_us > cap_us) exposure_us = cap_us;
    if (gain_mdb < GAIN_MIN) gain_mdb = GAIN_MIN;
    if (gain_mdb > 23800U) gain_mdb = 23800U;                 /* application cap (23.8 dB) */
    s_ae_restart_state.sensorExposure = exposure_us;
    s_ae_restart_state.sensorGain = gain_mdb;
    s_ae_restart_state.sensorConfigured = 1;
    return AICAM_OK;
}

aicam_bool_t camera_ae_last_valid(void)
{
    return s_ae_restart_state.sensorConfigured ? AICAM_TRUE : AICAM_FALSE;
}

int camera_exposure_cap_set(uint32_t cap_us)
{
    /* Motion-blur knob: cap_us=0 restores the driver default (33266).
     * Range guard: 1000us floor rejects garbage, ceiling = driver max.
     * Applied twice on purpose: the driver-side override survives camera
     * re-init (GetSensorInfo), and the live ISP-handle mirror takes effect
     * on the very next AE pass (the algo dereferences sensorInfo each
     * iteration) — no stream restart needed. */
    if (cap_us != 0U && (cap_us < 1000U || cap_us > OS04C10_EXPOSURE_MAX)) {
        return AICAM_ERROR_INVALID_PARAM;
    }
    CMW_OS04C10_SetExposureCapOverride(cap_us);
    ISP_HandleTypeDef *hIsp = CMW_CAMERA_GetISPHandle();
    if (hIsp != NULL) {
        hIsp->sensorInfo.exposure_max =
            (cap_us != 0U) ? cap_us : OS04C10_EXPOSURE_MAX;
    }
    return AICAM_OK;
}

uint32_t camera_exposure_cap_get(void)
{
    uint32_t cap = CMW_OS04C10_GetExposureCapOverride();
    return (cap != 0U) ? cap : OS04C10_EXPOSURE_MAX;
}

/* Exposure ceiling the AE can actually reach. camera_exposure_cap_get() is the
 * sensor-level limit, but with anti-flicker active the AE rounds an exposure
 * that sits more than 5% below the next multiple of the mains period down to
 * the previous multiple (isp_ae_antiflicker). At 50Hz the 33266us limit is
 * therefore never written: the AE tops out at 30000us. Any "exposure is at its
 * ceiling" test must compare against this value, not the sensor limit. */
uint32_t camera_exposure_ceiling_get(void)
{
    ISP_HandleTypeDef *hIsp = CMW_CAMERA_GetISPHandle();
    ISP_IQParamTypeDef *iq;
    uint32_t cap = camera_exposure_cap_get();
    uint32_t period, next;

    if (!hIsp) return cap;
    iq = ISP_SVC_IQParam_Get(hIsp);
    if (!iq || iq->AECAlgo.antiFlickerFreq == ANTIFLICKER_NONE) return cap;

    /* same arithmetic as isp_ae_antiflicker() */
    period = 1000U * 1000U / (2U * (uint32_t)iq->AECAlgo.antiFlickerFreq);
    if (cap <= period) return cap;
    next = (1U + cap / period) * period;
    if ((cap * 100U) < (next * 95U)) {
        return (cap / period) * period;
    }
    return cap;
}

int camera_stats_get_luma(uint8_t *luma, uint32_t *frame_id)
{
    ISP_HandleTypeDef *hIsp = CMW_CAMERA_GetISPHandle();
    ISP_SVC_StatStateTypeDef snap_a, snap_b;

    if (!hIsp || !luma) return AICAM_ERROR_NOT_INITIALIZED;
    if (ISP_SVC_Stats_GetLatest(hIsp, &snap_a) != ISP_OK) return AICAM_ERROR;
    if (ISP_SVC_Stats_GetLatest(hIsp, &snap_b) != ISP_OK) return AICAM_ERROR;
    /* Same source discipline as the AE loop (isp_algo.c): external stats only
     * when the appli registered GetExternalStatistics, otherwise internal
     * down stats. Boards that register no such helper never update
     * extFrameId (isp_services.c sets it inside the NULL guard), and
     * WeightedAverageL would always return 0 — that keeps a QS verify gate
     * below its fill floor until timeout in every wake. */
    if (snap_a.extStats.nbAreas > 0 && snap_a.extStats.stats != NULL) {
        if (snap_a.extFrameId != snap_b.extFrameId) return AICAM_ERROR_BUSY;
        *luma = ISP_SVC_Stats_WeightedAverageL(&snap_a.extStats);
        if (frame_id) *frame_id = snap_a.extFrameId;
    } else {
        if (snap_a.downFrameIdEnd != snap_b.downFrameIdEnd) return AICAM_ERROR_BUSY;
        *luma = snap_a.down.averageL;
        if (frame_id) *frame_id = snap_a.downFrameIdEnd;
    }
    return AICAM_OK;
}

int camera_ae_get_target(uint8_t *target)
{
    ISP_HandleTypeDef *hIsp = CMW_CAMERA_GetISPHandle();
    ISP_IQParamTypeDef *iq;

    if (!hIsp || !target) return AICAM_ERROR_NOT_INITIALIZED;
    iq = ISP_SVC_IQParam_Get(hIsp);
    if (!iq) return AICAM_ERROR_NOT_INITIALIZED;
    *target = (uint8_t)iq->AECAlgo.exposureTarget;
    return AICAM_OK;
}

// Constant definitions
#define CAMERA_TASK_DELAY_MS            0
/* IR-CUT filter state owned by this component (IR boards): 0 = day (color),
 * 1 = night (IR), 0xFF = unavailable (standard board / not initialized).
 * Polarity is an implementation detail: HIGH = day, LOW = night.
 *
 * NE302 hardware: IR-CUT control is on PF12 (IR_CUT_A_Pin) with an
 * independent power rail controlled by PA6 (PWR_IRCUT_ON_Pin, HIGH = ON).
 *
 * The filter driver is edge-driven and the lens position is unknown after
 * power-up. camera_init drives PF12 HIGH (day) and enables PA6 (PWR_IRCUT_NAME),
 * then cameraProcess waits for the rail to stabilize and issues one
 * deterministic falling edge (LOW = night) before CAM_Init. NIGHT wakes then
 * need zero further mechanical moves (same-level switch commands are no-ops),
 * DAY wakes get one edge from the day/night logic. CAM_CMD_IRCUT_SET only
 * writes on an actual level change. */
static uint8_t s_ircut_state = 0xFF;          /* commanded state (0/1) or 0xFF */

/* Level write for a commanded state (NEW filter: HIGH = day, LOW = night). */
static void camera_ircut_write(uint8_t night)
{
    HAL_GPIO_WritePin(IR_CUT_A_GPIO_Port, IR_CUT_A_Pin,
                      night ? GPIO_PIN_RESET : GPIO_PIN_SET);
}
#define CAMERA_ISP_SEM_TIMEOUT_MS       50
#define CAMERA_BUFFER_TIMEOUT_MS        50
#define CAMERA_MEMORY_ALIGNMENT         32
#define CAMERA_DEINIT_DELAY_MS          10
#define CAMERA_MAX_READY_BUFFERS        8
#define CAMERA_DEFAULT_STARTUP_SKIP_FRAMES  10   // Default frames to skip on startup for stabilization

static int pipe_buffer_acquire(pipe_buffer_t *pipe_buffer, pipe_params_t *pipe_param, camera_dq_t *dq, mem_type_t mem_type);
static int pipe_buffer_release(pipe_buffer_t *pipe_buffer, pipe_params_t *pipe_param, camera_dq_t *dq);

static camera_t g_camera = {0};

const osThreadAttr_t cameraTask_attributes = {
    .name = "cameraTask",
    .priority = (osPriority_t) osPriorityRealtime,
    .stack_size = 4 * 1024
};

static int sensor_width;
static int sensor_height;

typedef enum {
    CAMERA_BUFF_INIT    =  0,
    CAMERA_BUFF_READY,
    CAMERA_BUFF_FREE,
} BUFF_STATE_E;

static const char *sensor_names[] = {
    "CMW_UNKNOWN",
    "CMW_VD66GY",
    "CMW_IMX335",
    "CMW_VD55G1",
    "CMW_OS04C10",
};



void buffer_reset(pipe_buffer_t *bufs, int nb, camera_dq_t *dq)
{
    for (int i = 0; i < nb; ++i) {
        for (int j = 0; j < CAMERA_BUF_MAX_OWNERS; ++j) bufs[i].owner_list[j] = NULL;
        bufs[i].owner_count = 0;
        bufs[i].return_count = 0;
        bufs[i].is_locked = 0;
        bufs[i].frame_id = 0;
        bufs[i].state = BUFFER_IDLE;
    }
}

pipe_buffer_t* buffer_acquire(pipe_buffer_t *bufs, int nb, camera_dq_t *dq)
{
    pipe_buffer_t* latest = NULL;
    uint32_t min_frame_id = 0xFFFFFFFFU;

    for (int i = 0; i < nb; ++i) {
        if (bufs[i].state == BUFFER_IDLE) {
            bufs[i].state = BUFFER_PROCESSING;
            return &bufs[i];
        }
    }

    if (g_camera.mtx_isr == 0) {
        for (int i = 0; i < nb; ++i) {
            if (bufs[i].state == BUFFER_READY) {
                if (bufs[i].frame_id < min_frame_id) {
                    latest = &bufs[i];
                    min_frame_id = bufs[i].frame_id;
                }
            }
        }

        if (latest != NULL) latest->state = BUFFER_PROCESSING;
    }
    
    return latest;
}

pipe_buffer_t* find_processing_buffer(pipe_buffer_t *bufs, int nb)
{
    for (int i = 0; i < nb; ++i) {
        if (bufs[i].state == BUFFER_PROCESSING) {
            return &bufs[i];
        }
    }
    return NULL;
}

void buffer_set_ready_isr(pipe_buffer_t *bufs, camera_dq_t *dq, pipe_buffer_t* buf, uint32_t frame_id)
{
    buf->frame_id = frame_id;
    buf->owner_count = 0;
    buf->return_count = 0;
    buf->is_locked = 0;
    buf->is_mutated = 0;
    buf->state = BUFFER_READY;
}

void buffer_release_isr(pipe_buffer_t *buf, camera_dq_t *dq)
{
    // printf("release buffer(%p) frame_id=%ld\r\n", buf, buf->frame_id);
    for (int i = 0; i < CAMERA_BUF_MAX_OWNERS; ++i) buf->owner_list[i] = NULL;
    buf->owner_count = 0;
    buf->return_count = 0;
    buf->is_locked = 0;
    buf->is_mutated = 0;
    buf->state = BUFFER_IDLE;
}

pipe_buffer_t* buffer_get_latest_ready(pipe_buffer_t *bufs, int nb, camera_dq_t *dq, bool clean_only)
{
    osThreadId_t requester = osThreadGetId();
    pipe_buffer_t* latest = NULL;
    uint32_t max_frame_id = 0;


    for (int i = 0; i < nb; ++i) {
        if (bufs[i].state >= BUFFER_READY && !bufs[i].is_locked &&
            (!clean_only || !bufs[i].is_mutated)) {
            if (latest == NULL || bufs[i].frame_id > max_frame_id) {
                latest = &bufs[i];
                max_frame_id = bufs[i].frame_id;
            }
        }
    }
    if (latest) {
        if (latest->state == BUFFER_READY) {
            latest->state = BUFFER_IN_USE;
            latest->owner_list[latest->owner_count] = requester;
        } else if (latest->state == BUFFER_IN_USE && latest->owner_count < CAMERA_BUF_MAX_OWNERS) {
            for (int j = 0; j < latest->owner_count; ++j) {
                if (latest->owner_list[j] == requester) {   // already owned
                    latest = NULL;
                    break;
                }
            }
            /* Record the new owner or the duplicate check above can only
               ever see owner_list[0], letting one thread double-acquire and
               comparing against stale/uninitialized entries. */
            if (latest != NULL)
                latest->owner_list[latest->owner_count] = requester;
        } else {
            latest = NULL;
        }
        if (latest != NULL) latest->owner_count++;
    }


    // printf("latest buffer(%p) frame_id=%ld, owner_count=%d, requester=%p\r\n", latest, latest ? latest->frame_id : -1, latest ? latest->owner_count : -1, requester);
    return latest;
}


/* The complete ISP_IQParamTypeDef table of a profile for a sensor. Sensors
   without per-profile tuning (IMX335, VD66GY) have a single table that every
   profile maps to. */
static const ISP_IQParamTypeDef *camera_iq_profile_table(CMW_Sensor_Name_t sensor,
                                                         cam_iq_profile_t profile)
{
    switch (sensor) {
        case CMW_IMX335_Sensor:
            return &ISP_IQParamCacheInit_IMX335;
        case CMW_VD66GY_Sensor:
            return &ISP_IQParamCacheInit_VD66GY;
        default:
            break;
    }
    switch (profile) {
        case CAM_IQ_PROFILE_STD_INDOOR:
            return &ISP_IQProfile_OS04C10_STD_INDOOR;
        case CAM_IQ_PROFILE_IR_DAY_INDOOR:
            return &ISP_IQProfile_OS04C10_IR_DAY_INDOOR;
        case CAM_IQ_PROFILE_IR_DAY_OUTDOOR:
            return &ISP_IQProfile_OS04C10_IR_DAY_OUTDOOR;
        case CAM_IQ_PROFILE_IR_NIGHT:
            return &ISP_IQProfile_OS04C10_IR_NIGHT;
        case CAM_IQ_PROFILE_STD_OUTDOOR:
        default:
            return &ISP_IQProfile_OS04C10_STD_OUTDOOR;
    }
}

/* Stock table used until a service selects a profile: the outdoor day tuning
   of this board variant (the former per-sensor default table). */
static void camera_copy_default_isp_iq(CMW_Sensor_Name_t sensor_id, ISP_IQParamTypeDef *dst)
{
    cam_iq_profile_t profile = (board_is_ir() == AICAM_TRUE) ? CAM_IQ_PROFILE_IR_DAY_OUTDOOR
                                                             : CAM_IQ_PROFILE_STD_OUTDOOR;

    if (!dst) {
        return;
    }
    memcpy(dst, camera_iq_profile_table(sensor_id, profile), sizeof(ISP_IQParamTypeDef));
}

cam_iq_profile_t camera_iq_profile_for_mode(uint32_t isp_mode, uint32_t day_scene)
{
    if (board_is_ir() == AICAM_TRUE) {
        if (isp_mode == IMAGE_ISP_MODE_NIGHT) {
            return CAM_IQ_PROFILE_IR_NIGHT;
        }
        if (isp_mode == IMAGE_ISP_MODE_INDOOR) {
            return CAM_IQ_PROFILE_IR_DAY_INDOOR;
        }
        if (isp_mode == IMAGE_ISP_MODE_OUTDOOR) {
            return CAM_IQ_PROFILE_IR_DAY_OUTDOOR;
        }
        /* AUTO (and anything else): the configured daytime scene. */
        return (day_scene == IMAGE_ISP_MODE_INDOOR) ? CAM_IQ_PROFILE_IR_DAY_INDOOR
                                                    : CAM_IQ_PROFILE_IR_DAY_OUTDOOR;
    }

    /* Standard board: CUSTOM is resolved from NVS by the callers, everything
       that gets here is a built-in scene. */
    return (isp_mode == IMAGE_ISP_MODE_INDOOR) ? CAM_IQ_PROFILE_STD_INDOOR
                                               : CAM_IQ_PROFILE_STD_OUTDOOR;
}

void camera_fill_isp_iq_profile(cam_iq_profile_t profile, ISP_IQParamTypeDef *out_iq)
{
    CMW_Sensor_Name_t sensor = CMW_UNKNOWN_Sensor;

    if (!out_iq) {
        return;
    }
    (void)CMW_CAMERA_GetSensorName(&sensor);
    /* The profile is a complete ISP_IQParamTypeDef: copy it verbatim, no
       code-level patching of individual blocks. */
    memcpy(out_iq, camera_iq_profile_table(sensor, profile), sizeof(ISP_IQParamTypeDef));
}

void camera_fill_isp_iq_for_mode(uint32_t isp_mode, uint32_t day_scene, ISP_IQParamTypeDef *out_iq)
{
    camera_fill_isp_iq_profile(camera_iq_profile_for_mode(isp_mode, day_scene), out_iq);
}

/* Number of populated white-balance references: the free slots behind the last
   one carry a reference color temperature of 0. */
static uint32_t camera_awb_profile_count(const ISP_AWBAlgoTypeDef *awb)
{
    uint32_t n = 0U;
    while (n < ISP_AWB_COLORTEMP_REF && awb->referenceColorTemp[n] != 0U) {
        n++;
    }
    return n;
}

/* Compare the effective AWB curves reference by reference (no struct memcmp:
   that would also flag padding bytes). Labels are identification text and the
   trailing free slots are not part of the curve - IQTune exports of the same
   tuning differ in both. */
static aicam_bool_t camera_awb_curve_differ(const ISP_AWBAlgoTypeDef *a, const ISP_AWBAlgoTypeDef *b)
{
    uint32_t n = camera_awb_profile_count(a);
    uint32_t i;

    if (camera_awb_profile_count(b) > n) {
        n = camera_awb_profile_count(b);
    }
    for (i = 0U; i < n; i++) {
        if (a->referenceColorTemp[i] != b->referenceColorTemp[i] ||
            a->ispGainR[i] != b->ispGainR[i] ||
            a->ispGainG[i] != b->ispGainG[i] ||
            a->ispGainB[i] != b->ispGainB[i] ||
            memcmp(a->coeff[i], b->coeff[i], sizeof(a->coeff[i])) != 0 ||
            memcmp(a->referenceRGB[i], b->referenceRGB[i], sizeof(a->referenceRGB[i])) != 0) {
            return AICAM_TRUE;
        }
    }
    return AICAM_FALSE;
}

int camera_apply_isp_iq_runtime(ISP_HandleTypeDef *hIsp, ISP_IQParamTypeDef *iq)
{
    ISP_IQParamTypeDef *cached;

    if (!hIsp || !iq) {
        return AICAM_ERROR_INVALID_PARAM;
    }

    cached = ISP_SVC_IQParam_Get(hIsp);
    if (!cached) {
        return AICAM_ERROR_NOT_INITIALIZED;
    }

    /* Brings the WHOLE incoming profile in on a running pipeline. Only write
       blocks whose values actually differ from the current cache: every
       ISP_SVC_ISP_Set* function internally does Disable→Write→Enable, so
       writing an unchanged block causes a needless pipeline blink.

       Conditions mirror ISP_Start() in isp_core.c — optional blocks are
       only applied when their enable flag is set (and for gain/colorConv,
       only when AWB is off). */

    if (memcmp(&iq->demosaicing, &cached->demosaicing, sizeof(iq->demosaicing)) != 0) {
        ISP_SVC_ISP_SetDemosaicing(hIsp, &iq->demosaicing);
        cached->demosaicing = iq->demosaicing;
    }

    if (memcmp(&iq->statRemoval, &cached->statRemoval, sizeof(iq->statRemoval)) != 0) {
        ISP_SVC_ISP_SetStatRemoval(hIsp, &iq->statRemoval);
        cached->statRemoval = iq->statRemoval;
    }

    if (memcmp(&iq->contrast, &cached->contrast, sizeof(iq->contrast)) != 0) {
        ISP_SVC_ISP_SetContrast(hIsp, &iq->contrast);
        cached->contrast = iq->contrast;
    }

    /* Static bad-pixel block. count is a reported output, not a setting:
       compare the settings only. A profile may also DISABLE a block the
       previous one had enabled, so compare instead of testing the incoming
       enable flag. While the dynamic bad-pixel algorithm ran it owned the
       hardware strength: a profile that turns it off must put the table's
       static strength back (cached->badPixelAlgo is synced at the end). */
    if (iq->badPixelStatic.enable != cached->badPixelStatic.enable ||
        iq->badPixelStatic.strength != cached->badPixelStatic.strength ||
        (cached->badPixelAlgo.enable != 0U && iq->badPixelAlgo.enable == 0U)) {
        ISP_SVC_ISP_SetBadPixel(hIsp, &iq->badPixelStatic);
        cached->badPixelStatic.enable = iq->badPixelStatic.enable;
        cached->badPixelStatic.strength = iq->badPixelStatic.strength;
    }

    if (memcmp(&iq->blackLevelStatic, &cached->blackLevelStatic, sizeof(iq->blackLevelStatic)) != 0) {
        ISP_SVC_ISP_SetBlackLevel(hIsp, &iq->blackLevelStatic);
        cached->blackLevelStatic = iq->blackLevelStatic;
    }

    if (memcmp(&iq->statAreaStatic, &cached->statAreaStatic, sizeof(iq->statAreaStatic)) != 0) {
        ISP_SVC_ISP_SetStatArea(hIsp, &iq->statAreaStatic);
        cached->statAreaStatic = iq->statAreaStatic;
    }

    if (memcmp(&iq->gamma, &cached->gamma, sizeof(iq->gamma)) != 0) {
        ISP_SVC_ISP_SetGamma(hIsp, &iq->gamma);
        cached->gamma = iq->gamma;
    }

    /* AEC/AWB-managed blocks — only apply when algorithms are off.
       Mirror ISP_Start() conditions: gain/colorConv only when AWB disabled. */
    if (!iq->AWBAlgo.enable) {
        /* Coming from an AWB-driven profile the hardware holds the gains the
           algorithm computed, not the cached static block: rewrite them
           regardless of the cache diff. */
        aicam_bool_t awb_was_on = (cached->AWBAlgo.enable != 0U) ? AICAM_TRUE : AICAM_FALSE;
        if (iq->ispGainStatic.enable &&
            (awb_was_on || memcmp(&iq->ispGainStatic, &cached->ispGainStatic, sizeof(iq->ispGainStatic)) != 0)) {
            ISP_SVC_ISP_SetGain(hIsp, &iq->ispGainStatic);
            cached->ispGainStatic = iq->ispGainStatic;
        }
        if (iq->colorConvStatic.enable &&
            (awb_was_on || memcmp(&iq->colorConvStatic, &cached->colorConvStatic, sizeof(iq->colorConvStatic)) != 0)) {
            ISP_SVC_ISP_SetColorConv(hIsp, &iq->colorConvStatic);
            cached->colorConvStatic = iq->colorConvStatic;
        }
        /* Keep the curve in step with the profile (the manual white-balance
           reference modes read it from the cache); the algorithm stays
           stopped because enable comes in cleared. */
        cached->AWBAlgo = iq->AWBAlgo;
    } else if (!cached->AWBAlgo.enable) {
        /* AWB off -> on (IR night / grayscale -> color profile): copy the
           FULL AWB configuration from the incoming color profile before
           re-enabling the algorithm. Three things must be synced:
           1. cached->AWBAlgo = iq->AWBAlgo — the AWB curve data (reference
              color temps, per-point gains and CCM coefficients). The NIGHT
              profile stores grayscale coefficients in the AWB curve; if the
              cache keeps them, the re-enabled AWB reads NIGHT's curve and
              writes grayscale CCM even in color mode — the image stays
              black-and-white after a NIGHT-mode reboot (field-verified:
              only "set NIGHT + power cycle + switch to DAY" triggered it).
           2. cached->ispGainStatic / colorConvStatic — so a later switch
              back to an AWB-off profile sees the correct diff baseline.
           3. ISP_SetWBRefMode — re-enables the algorithm; the middleware
              state machine re-initializes on the next frame and now reads
              the COLOR curve from the synced cache. */
        cached->AWBAlgo = iq->AWBAlgo;   /* full curve sync, sets enable=1 */
        cached->ispGainStatic = iq->ispGainStatic;
        cached->colorConvStatic = iq->colorConvStatic;
        ISP_SetWBRefMode(hIsp, 1, 0);    /* trigger AWB re-init */
    } else if (camera_awb_curve_differ(&iq->AWBAlgo, &cached->AWBAlgo)) {
        /* AWB on -> on with a different curve (two color profiles): the
           algorithm copied its curve at ISP_AWB_Init(), so updating the
           cache alone is not seen. ISP_AWB_ENABLE_RECONFIGURE makes its next
           process call re-run ISP_AWB_Init() on the synced cache and apply
           the new gains/CCM. */
        cached->AWBAlgo = iq->AWBAlgo;
        cached->AWBAlgo.enable = ISP_AWB_ENABLE_RECONFIGURE;
        cached->ispGainStatic = iq->ispGainStatic;
        cached->colorConvStatic = iq->colorConvStatic;
    }

    if (memcmp(&iq->AECAlgo.exposureCompensation, &cached->AECAlgo.exposureCompensation,
               sizeof(iq->AECAlgo.exposureCompensation)) != 0) {
        ISP_SetExposureTarget(hIsp, iq->AECAlgo.exposureCompensation);
        cached->AECAlgo.exposureCompensation = iq->AECAlgo.exposureCompensation;
    }

    if (iq->AECAlgo.enable != cached->AECAlgo.enable) {
        ISP_SetAECState(hIsp, iq->AECAlgo.enable);
        cached->AECAlgo.enable = iq->AECAlgo.enable;
    }
    /* Anti-flicker frequency is read from the cache on every AE pass. */
    cached->AECAlgo.antiFlickerFreq = iq->AECAlgo.antiFlickerFreq;

    /* Sensor-level static gain/exposure: only while AEC is off (ISP_Start
       condition), non-zero values only. */
    if (!iq->AECAlgo.enable) {
        if (iq->sensorGainStatic.gain != 0U && iq->sensorGainStatic.gain != cached->sensorGainStatic.gain) {
            ISP_SVC_Sensor_SetGain(hIsp, &iq->sensorGainStatic);
        }
        if (iq->sensorExposureStatic.exposure != 0U &&
            iq->sensorExposureStatic.exposure != cached->sensorExposureStatic.exposure) {
            ISP_SVC_Sensor_SetExposure(hIsp, &iq->sensorExposureStatic);
        }
    }
    cached->sensorGainStatic = iq->sensorGainStatic;
    cached->sensorExposureStatic = iq->sensorExposureStatic;

    /* Software-only parameters: the bad-pixel algorithm, the AE statistics
       delay and the lux estimator read these straight from the cache on
       every pass — syncing the cache IS applying them. */
    cached->badPixelAlgo = iq->badPixelAlgo;
    cached->sensorDelay = iq->sensorDelay;
    cached->luxRef = iq->luxRef;

    return AICAM_OK;
}

static void CAM_setSensorInfo(CMW_Sensor_Name_t sensor, camera_t *camera)
{
    CMW_Sensor_Name_t sensor_id = sensor;
    switch (sensor_id) {
        case CMW_VD66GY_Sensor:
            camera->sensor_param.width = SENSOR_VD66GY_WIDTH;
            camera->sensor_param.height = SENSOR_VD66GY_HEIGHT;
            camera->sensor_param.mirror_flip = SENSOR_VD66GY_FLIP;
            camera->sensor_param.name = sensor_names[1];
            camera->sensor_param.fps = CAMERA_FPS;
            break;
        case CMW_IMX335_Sensor:
            camera->sensor_param.width = SENSOR_IMX335_WIDTH;
            camera->sensor_param.height = SENSOR_IMX335_HEIGHT;
            camera->sensor_param.mirror_flip = SENSOR_IMX335_FLIP;
            camera->sensor_param.name = sensor_names[2];
            camera->sensor_param.fps = CAMERA_FPS;
            break;
        case CMW_VD55G1_Sensor:
            camera->sensor_param.width = SENSOR_VD55G1_WIDTH;
            camera->sensor_param.height = SENSOR_VD55G1_HEIGHT;
            camera->sensor_param.mirror_flip = SENSOR_VD55G1_FLIP;
            camera->sensor_param.name = sensor_names[3];
            camera->sensor_param.fps = CAMERA_FPS;
            break;
        case CMW_OS04C10_Sensor:
            camera->sensor_param.width = SENSOR_OS04C10_WIDTH;
            camera->sensor_param.height = SENSOR_OS04C10_HEIGHT;
            camera->sensor_param.mirror_flip = SENSOR_OS04C10_FLIP;
            camera->sensor_param.name = sensor_names[4];
            camera->sensor_param.fps = CAMERA_FPS;
            break;
        default:
            break;
            
    }
    LOG_DRV_DEBUG("Detected %s \r\n", camera->sensor_param.name);
    LOG_DRV_DEBUG("Sensor Image: %dx%d, MirrorFlip: %d ",
    camera->sensor_param.width, camera->sensor_param.height, camera->sensor_param.mirror_flip);

    // Initialize ISP IQ parameters based on detected sensor (stock / indoor profile)
    camera_copy_default_isp_iq(sensor_id, &camera->isp_iq_param);
}

/* Keep display output aspect ratio using crop area */
static void CAM_InitCropConfig(CMW_Manual_roi_area_t *roi, camera_t *camera)
{
    const float ratiox = (float)camera->sensor_param.width / camera->pipe1_param.width;
    const float ratioy = (float)camera->sensor_param.height / camera->pipe1_param.height;
    const float ratio = MIN(ratiox, ratioy);

    roi->width = (uint32_t) MIN(camera->pipe1_param.width * ratio, camera->sensor_param.width);
    roi->height = (uint32_t) MIN(camera->pipe1_param.height * ratio, camera->sensor_param.height);
    roi->offset_x = (camera->sensor_param.width - roi->width + 1) / 2;
    roi->offset_y = (camera->sensor_param.height - roi->height + 1) / 2;
}

HAL_StatusTypeDef MX_DCMIPP_ClockConfig(DCMIPP_HandleTypeDef *hdcmipp)
{
    RCC_PeriphCLKInitTypeDef PeriphClkInitStruct = {0};
    HAL_StatusTypeDef ret;

    PeriphClkInitStruct.PeriphClockSelection = RCC_PERIPHCLK_DCMIPP|RCC_PERIPHCLK_CSI;
    PeriphClkInitStruct.DcmippClockSelection = RCC_DCMIPPCLKSOURCE_IC17;
    RCC_IC_FillDCMIPP_PLL3_IC17_IC18(&PeriphClkInitStruct);
    ret = HAL_RCCEx_PeriphCLKConfig(&PeriphClkInitStruct);
    if (ret)
        return ret;

    __HAL_RCC_DCMIPP_CLK_ENABLE();
    __HAL_RCC_CSI_CLK_ENABLE();
    __HAL_RCC_CSI_FORCE_RESET();
    __HAL_RCC_CSI_RELEASE_RESET();

    return HAL_OK;
}

static int DCMIPP_Pipe1Init(camera_t *camera)
{
    CMW_DCMIPP_Conf_t dcmipp_conf;
    uint32_t hw_pitch;
    int ret;

    dcmipp_conf.output_width = camera->pipe1_param.width;
    dcmipp_conf.output_height = camera->pipe1_param.height;
    dcmipp_conf.output_format = camera->pipe1_param.format;
    dcmipp_conf.output_bpp = camera->pipe1_param.bpp;
    dcmipp_conf.mode = CMW_Aspect_ratio_manual_roi;
    dcmipp_conf.enable_swap = 0;
    dcmipp_conf.enable_gamma_conversion = -1;
    CAM_InitCropConfig(&dcmipp_conf.manual_conf, camera);
    ret = CMW_CAMERA_SetPipeConfig(DCMIPP_PIPE1, &dcmipp_conf, &hw_pitch);
    if(ret != HAL_OK || hw_pitch != dcmipp_conf.output_width * dcmipp_conf.output_bpp){
        return CMW_ERROR_WRONG_PARAM;
    }
    return CMW_ERROR_NONE;
}

static int DCMIPP_Pipe2Init(camera_t *camera)
{
    CMW_DCMIPP_Conf_t dcmipp_conf;
    uint32_t hw_pitch;
    int ret;

    dcmipp_conf.output_width = camera->pipe2_param.width;
    dcmipp_conf.output_height = camera->pipe2_param.height;
    dcmipp_conf.output_format = camera->pipe2_param.format;
    dcmipp_conf.output_bpp = camera->pipe2_param.bpp;
    dcmipp_conf.mode = CMW_Aspect_ratio_manual_roi;
    /* Byte swap is only meaningful for the packed-RGB888 pipe2 format
     * (yields B-G-R bytes the downstream chain is calibrated against). The
     * product pipe2 format is RGB565 - swap OFF (swap was cleared of any
     * role in the write-contention corruption either way). */
    dcmipp_conf.enable_swap =
        (camera->pipe2_param.format == DCMIPP_PIXEL_PACKER_FORMAT_RGB888_YUV444_1) ? 1 : 0;
    /* -1: leave per-pipe gamma to ISP_SVC_ISP_SetGamma (both pipes).
    Passing 0 would DisableGammaConversion here and desync Pipe2 after
    model reload, because camera_start no longer re-runs ISP_Start. */
    dcmipp_conf.enable_gamma_conversion = -1;
    CAM_InitCropConfig(&dcmipp_conf.manual_conf, camera);
    ret = CMW_CAMERA_SetPipeConfig(DCMIPP_PIPE2, &dcmipp_conf, &hw_pitch);
    if(ret != HAL_OK || hw_pitch != dcmipp_conf.output_width * dcmipp_conf.output_bpp){
        return CMW_ERROR_WRONG_PARAM;
    }
    return CMW_ERROR_NONE;
}

static int DCMIPP_IpPlugInit(DCMIPP_HandleTypeDef *hdcmipp)
{
    DCMIPP_IPPlugConfTypeDef ipplug_conf = { 0 };
    int ret;

    /* STM32N6 RM0486 / AN6211 IP-Plug mapping (5 KB = 640 x 8-byte words):
     *   CLIENT2 = PIPE1 (main RGB/Y pipe)
     *   CLIENT5 = PIPE2 (ancillary/aux RGB pipe)
     * Previously CLIENT5 only received 80 words (640 B) and WLRURatio=0 (1:16
     * vs CLIENT2), which fit a 256px RGB565 line (512 B) but overflowed on a
     * 480px RGB565 line (960 B) around x=338 under concurrent 4MP PIPE1 load.
     * Give CLIENT5 192 words (1536 B, covers 480px RGB565/RGB888, 128B-aligned)
     * and 3:1 arbitration (12:4) while keeping 448 words (3584 B) for PIPE1. */
    ipplug_conf.MemoryPageSize = DCMIPP_MEMORY_PAGE_SIZE_256BYTES;

    ipplug_conf.Client = DCMIPP_CLIENT2; /* PIPE1 (main RGB/Y pipe) */
    ipplug_conf.Traffic = DCMIPP_TRAFFIC_BURST_SIZE_128BYTES;
    ipplug_conf.MaxOutstandingTransactions = DCMIPP_OUTSTANDING_TRANSACTION_NONE;
    ipplug_conf.DPREGStart = 0;
    ipplug_conf.DPREGEnd = 447; /* 448 words = 3584 bytes (28 x 128B) */
    ipplug_conf.WLRURatio = 11; /* 12 parts of BW */
    ret = HAL_DCMIPP_SetIPPlugConfig(hdcmipp, &ipplug_conf);
    if(ret != HAL_OK){
        return CMW_ERROR_WRONG_PARAM;
    }

    ipplug_conf.Client = DCMIPP_CLIENT5; /* PIPE2 (ancillary/aux RGB pipe) */
    ipplug_conf.Traffic = DCMIPP_TRAFFIC_BURST_SIZE_128BYTES;
    ipplug_conf.MaxOutstandingTransactions = DCMIPP_OUTSTANDING_TRANSACTION_NONE;
    ipplug_conf.DPREGStart = 448;
    ipplug_conf.DPREGEnd = 639; /* 192 words = 1536 bytes (12 x 128B) */
    ipplug_conf.WLRURatio = 3;  /* 4 parts of BW */
    ret = HAL_DCMIPP_SetIPPlugConfig(hdcmipp, &ipplug_conf);
    if(ret != HAL_OK){
        return CMW_ERROR_WRONG_PARAM;
    }
    return CMW_ERROR_NONE;
}

static int DCMIPP_ReduceSpurious(DCMIPP_HandleTypeDef *hdcmipp)
{
    int ret;

    ret = HAL_DCMIPP_PIPE_EnableLineEvent(hdcmipp, DCMIPP_PIPE1, DCMIPP_MULTILINE_128_LINES);
    if(ret != HAL_OK){
        return CMW_ERROR_WRONG_PARAM;
    }
    ret = HAL_DCMIPP_PIPE_DisableLineEvent(hdcmipp, DCMIPP_PIPE1);
    if(ret != HAL_OK){
        return CMW_ERROR_WRONG_PARAM;
    }
    return CMW_ERROR_NONE;
}

int CAM_Init(camera_t *camera)
{
    CMW_CameraInit_t cam_conf = {0};
    CMW_Sensor_Name_t sensor;
    ISP_SensorInfoTypeDef info = {0};
    int ret;

    /* Let camera middleware auto-configure sensor; provide basic runtime preferences */
    cam_conf.width = 0;
    cam_conf.height = 0;
    cam_conf.fps = CAMERA_FPS;
    cam_conf.mirror_flip = CMW_MIRRORFLIP_NONE;

    ret = CMW_CAMERA_Init(&cam_conf, NULL);
    if(ret != CMW_ERROR_NONE){
        return ret;
    }

    /* Query actual sensor resolution from middleware */
    ret = CMW_CAMERA_GetSensorInfo(&info);
    if (ret != CMW_ERROR_NONE){
        return ret;
    }
    sensor_width = (int)info.width;
    sensor_height = (int)info.height;

    ret = CMW_CAMERA_GetSensorName(&sensor);
    if(ret != CMW_ERROR_NONE){
        return ret;
    }
    CAM_setSensorInfo(sensor, camera);

    DCMIPP_IpPlugInit(CMW_CAMERA_GetDCMIPPHandle());
    DCMIPP_Pipe1Init(camera);
    DCMIPP_Pipe2Init(camera);
    DCMIPP_ReduceSpurious(CMW_CAMERA_GetDCMIPPHandle());
    return CMW_ERROR_NONE;
}

static void main_pipe_frame_event()
{
    int ret;
    pipe_buffer_t *buffer,*buffer1;

    if (g_camera.pipe1_ondemand) {
        DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
        if (hdcmipp != NULL) {
            /* HAL_DCMIPP_IRQHandler disables PIPE1_VSYNC when snapshot ends;
             * re-enable it immediately so ISP AE/AWB continues uninterrupted. */
            __HAL_DCMIPP_ENABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_VSYNC);
        }
        if (g_camera.pipe1_snap_active) {
            g_camera.pipe1_snap_active = false;
            g_camera.pipe1_snap_done = true;
            osSemaphoreRelease(g_camera.sem_pipe1);
        }
        return;
    }

    bool frame_is_valid = (g_camera.skip_frame_counter == 0);
    
    // check pipe state and buffer validity
    if(g_camera.pipe1_buffer == NULL || g_camera.state.pipe1_state != PIPE_START){
        return;
    }

    if(g_camera.skip_frame_counter > 0){
        g_camera.skip_frame_counter--;
    }
    
    buffer1 = find_processing_buffer(g_camera.pipe1_buffer, g_camera.pipe1_param.buffer_nb);
    if(buffer1 != NULL){
        if(frame_is_valid){
            buffer_set_ready_isr(g_camera.pipe1_buffer, &g_camera.pipe1_dq, buffer1, g_camera.current_frame_id);
        }
        else{
            buffer_release_isr(buffer1, &g_camera.pipe1_dq);
        }
    }

    buffer = buffer_acquire(g_camera.pipe1_buffer, g_camera.pipe1_param.buffer_nb, &g_camera.pipe1_dq);
    if(buffer != NULL && buffer->data != NULL){
        ret = HAL_DCMIPP_PIPE_SetMemoryAddress(CMW_CAMERA_GetDCMIPPHandle(), DCMIPP_PIPE1,
                                                DCMIPP_MEMORY_ADDRESS_0, (uint32_t) buffer->data);
        if(ret == HAL_OK){
            if(frame_is_valid){
                osSemaphoreRelease(g_camera.sem_pipe1);
            }
        }else{
            buffer_release_isr(buffer, &g_camera.pipe1_dq);
        }
    }else if(buffer1 != NULL && buffer1->data != NULL && buffer1->state == BUFFER_READY){
        /*
         * buffer1 was marked BUFFER_READY above but the DCMIPP is about to
         * DMA into it; demote it so it cannot be handed out mid-write. Only
         * when buffer == NULL: otherwise buffer_acquire already promoted a
         * different buffer, and a second PROCESSING buffer would break
         * find_processing_buffer.
         * STATE GUARD: a consumer may have grabbed buffer1 (IN_USE) between
         * the set_ready above and here - DMAing into a held buffer is exactly
         * the tearing the dual-snapshot forensics caught (97% of the frame
         * replaced while the pipeline thread was dumping). If it was taken,
         * DROP this frame instead of tearing a consumer's buffer.
         */
        if (buffer == NULL)
            buffer1->state = BUFFER_PROCESSING;
        ret = HAL_DCMIPP_PIPE_SetMemoryAddress(CMW_CAMERA_GetDCMIPPHandle(), DCMIPP_PIPE1,
                                                DCMIPP_MEMORY_ADDRESS_0, (uint32_t) buffer1->data);
        if(ret == HAL_OK){
            if(frame_is_valid){
                osSemaphoreRelease(g_camera.sem_pipe1);
            }
        }
    }
}

static void ancillary_pipe_frame_event()
{
    pipe_buffer_t *buffer,*buffer1;
    int ret;
    bool frame_is_valid = (g_camera.skip_frame_counter == 0);


    /* The shared startup skip counter is normally burned by PIPE1's frame
     * events. With PIPE1 fully stopped (EXPERIMENT C), pipe2 must burn it
     * itself or skip never reaches 0 and every pipe2 frame is discarded as
     * an invalid startup frame - no buffer is ever published and the preview
     * starves. Guarded on pipe1 being stopped so normal dual-pipe mode keeps
     * the exact original skip pacing. */
    if (g_camera.state.pipe1_state != PIPE_START && g_camera.skip_frame_counter > 0){
        g_camera.skip_frame_counter--;
    }

    // check pipe state and buffer validity
    if(g_camera.pipe2_buffer == NULL || g_camera.state.pipe2_state != PIPE_START){
        return;
    }

    // Use the same frame_id as PIPE1 to keep synchronization
    buffer1 = find_processing_buffer(g_camera.pipe2_buffer, g_camera.pipe2_param.buffer_nb);
    if(buffer1 != NULL){
        if(frame_is_valid){
            buffer_set_ready_isr(g_camera.pipe2_buffer, &g_camera.pipe2_dq, buffer1, g_camera.current_frame_id);
        }
        else{
            buffer_release_isr(buffer1, &g_camera.pipe2_dq);
        }
    }

    buffer = buffer_acquire(g_camera.pipe2_buffer, g_camera.pipe2_param.buffer_nb, &g_camera.pipe2_dq);
    if(buffer != NULL && buffer->data != NULL){
        ret = HAL_DCMIPP_PIPE_SetMemoryAddress(CMW_CAMERA_GetDCMIPPHandle(), DCMIPP_PIPE2,
                                                DCMIPP_MEMORY_ADDRESS_0, (uint32_t) buffer->data);
        if(ret == HAL_OK){
            if(frame_is_valid){
                osSemaphoreRelease(g_camera.sem_pipe2);
            }
        }else{
            buffer_release_isr(buffer, &g_camera.pipe2_dq);
        }
    }else if(buffer1 != NULL && buffer1->data != NULL && buffer1->state == BUFFER_READY){
        /* Same demote as main_pipe_frame_event above, incl. the IN_USE
         * guard: never DMA into a buffer a consumer already holds. */
        if (buffer == NULL)
            buffer1->state = BUFFER_PROCESSING;
        ret = HAL_DCMIPP_PIPE_SetMemoryAddress(CMW_CAMERA_GetDCMIPPHandle(), DCMIPP_PIPE2,
                                                DCMIPP_MEMORY_ADDRESS_0, (uint32_t) buffer1->data);
        if(ret == HAL_OK){
            if(frame_is_valid){
                osSemaphoreRelease(g_camera.sem_pipe2);
            }
        }
    }
}

static void app_main_pipe_vsync_event()
{
    osSemaphoreRelease(g_camera.sem_isp);
}

int CMW_CAMERA_PIPE_FrameEventCallback(uint32_t pipe)
{
    if (pipe == DCMIPP_PIPE1)
        main_pipe_frame_event();
    else if (pipe == DCMIPP_PIPE2){
        ancillary_pipe_frame_event();
    }

    return HAL_OK;
}

int CMW_CAMERA_PIPE_VsyncEventCallback(uint32_t pipe)
{
  if (pipe == DCMIPP_PIPE1) {
    g_camera.pipe1_vsync_count++;
    g_camera.current_frame_id++;
    if (g_camera.pipe1_ondemand && g_camera.skip_frame_counter > 0) {
      g_camera.skip_frame_counter--;
    }
    app_main_pipe_vsync_event();
  } else if (pipe == DCMIPP_PIPE2) {
    g_camera.pipe2_vsync_count++;
  }
    
  return HAL_OK;
}

/* DCMIPP pipe error recording (ISR-safe: only writes globals, no printf in IRQ -
 * printf in interrupt can HardFault, see spi.c HAL_SPI_ErrorCallback). */
static struct {
    uint32_t pipe;
    uint32_t pipe1_ovr;
    uint32_t pipe2_ovr;
    uint32_t axi_err;
    uint32_t frame_id;
    uint32_t count;
} s_camera_pipe_err = {0};

void CMW_CAMERA_PIPE_ErrorCallback(uint32_t pipe)
{
    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
    s_camera_pipe_err.pipe = pipe;
    s_camera_pipe_err.pipe1_ovr = (hdcmipp != NULL) ? (__HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_OVR) ? 1U : 0U) : 0U;
    s_camera_pipe_err.pipe2_ovr = (hdcmipp != NULL) ? (__HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_PIPE2_OVR) ? 1U : 0U) : 0U;
    s_camera_pipe_err.axi_err    = (hdcmipp != NULL) ? (__HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_AXI_TRANSFER_ERROR) ? 1U : 0U) : 0U;
    s_camera_pipe_err.frame_id   = (uint32_t)g_camera.current_frame_id;
    s_camera_pipe_err.count++;
}

static int pipe_start_common(camera_t *camera, uint32_t pipe_id, pipe_buffer_t **pipe_buffer, 
                            pipe_params_t *pipe_param, camera_dq_t *dq, PIPE_STATE_E *pipe_state)
{
    LOG_DRV_DEBUG("camera pipe%lu start", pipe_id);
    int32_t ret = CMW_ERROR_NONE;
    pipe_buffer_t *buffer;
    
    if(!camera->is_init)
        return AICAM_ERROR_NOT_FOUND;
        
    if(*pipe_state == PIPE_STOP){
        /* Zero-initialize so partial failure in pipe_buffer_acquire never
         * causes pipe_buffer_release to free uninitialized garbage pointers. */
        *pipe_buffer = hal_mem_calloc_fast(pipe_param->buffer_nb, sizeof(pipe_buffer_t));
        if(*pipe_buffer == NULL){
            return AICAM_ERROR_NO_MEMORY;
        }
        
        mem_type_t buf_mem_type = (pipe_id == DCMIPP_PIPE1) ? MEM_VIDEO : MEM_LARGE;
        ret = pipe_buffer_acquire(*pipe_buffer, pipe_param, dq, buf_mem_type);
        if(ret != 0){
            LOG_DRV_ERROR("pipe%lu buffer acquire failed \r\n", pipe_id);
            pipe_buffer_release(*pipe_buffer, pipe_param, dq);
            hal_mem_free(*pipe_buffer);
            *pipe_buffer = NULL;
            return AICAM_ERROR_NO_MEMORY;
        }
        
        buffer = buffer_acquire(*pipe_buffer, pipe_param->buffer_nb, dq);
        if(buffer != NULL){
            camera->skip_frame_counter = camera->startup_skip_frames;
            // clear possible residual hardware error flags before startup
            DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
            if (hdcmipp != NULL) {
                // clear Pipe Overrun flag
                if (pipe_id == DCMIPP_PIPE1) {
                    __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_OVR);
                } else if (pipe_id == DCMIPP_PIPE2) {
                    __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_PIPE2_OVR);
                }
                
                // clear AXI Transfer Error flag
                __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_AXI_TRANSFER_ERROR);
                
                // clear CSI error flags (CRC, Sync, Watchdog, etc.)
                // CSI is a CMSIS macro, pointing to the CSI register base address
                __HAL_DCMIPP_CSI_CLEAR_FLAG(CSI_S, DCMIPP_CSI_FLAG_CRCERR | 
                                                  DCMIPP_CSI_FLAG_SYNCERR | 
                                                  DCMIPP_CSI_FLAG_WDERR | 
                                                  DCMIPP_CSI_FLAG_SPKTERR | 
                                                  DCMIPP_CSI_FLAG_IDERR);
            }
            if (hdcmipp != NULL) {
                if (pipe_id == DCMIPP_PIPE1) {
                    /* Ensure continuous mode clears any prior DCMIPP_MODE_SNAPSHOT bit
                     * because HAL DCMIPP_SetConfig uses bitwise OR on P1FCTCR. */
                    CLEAR_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTMODE);
                }
            }
            ret = CMW_CAMERA_Start(pipe_id, buffer->data, CMW_MODE_CONTINUOUS);
            if(ret == CMW_ERROR_NONE){
                *pipe_state = PIPE_START;
                return AICAM_OK;
            }else{
                // Clean up resources on startup failure
                buffer_release_isr(buffer, dq);
                pipe_buffer_release(*pipe_buffer, pipe_param, dq);
                hal_mem_free(*pipe_buffer);
                *pipe_buffer = NULL;
                LOG_DRV_ERROR("pipe%lu start failed: %d\r\n", pipe_id, ret);
                return AICAM_ERROR;
            }
        }else{
            // Clean up resources when buffer cannot be acquired
            pipe_buffer_release(*pipe_buffer, pipe_param, dq);
            hal_mem_free(*pipe_buffer);
            *pipe_buffer = NULL;
            return AICAM_ERROR_BUSY;
        }
    }
    LOG_DRV_DEBUG("pipe%lu already start \r\n", pipe_id);
    return AICAM_OK;
}

/* On-demand single-frame PIPE1 snapshot mode (buffer_nb == 1):
 * Keeps 0 B allocated while idle (PIPE2 previews/AI run uninterrupted) and
 * keeps P1FSCR.PIPEN + PIPE1_VSYNC active so ISP AE/AWB statistics stay alive.
 * A single 4MP buffer is allocated in MEM_VIDEO only when a capture is requested
 * and freed immediately on CAM_CMD_RETURN_PIPE1_BUFFER. */
static int pipe1_start_ondemand(camera_t *camera)
{
    if (!camera->is_init) {
        return AICAM_ERROR_NOT_FOUND;
    }
    if (camera->state.pipe1_state == PIPE_START) {
        return AICAM_OK;
    }
    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
    if (hdcmipp == NULL) {
        return AICAM_ERROR;
    }

    camera->pipe1_ondemand = true;
    camera->pipe1_snap_buf = NULL;
    camera->pipe1_snap_active = false;
    camera->pipe1_snap_done = false;
    camera->skip_frame_counter = camera->startup_skip_frames;

    /* If PIPE2 is not active (e.g. quick_snapshot without AI), run one
     * CMW_CAMERA_Start snapshot so Camera_Drv.Start() & CSI VC0 are started. */
    if (camera->state.pipe2_state != PIPE_START) {
        size_t frame_bytes = (size_t)camera->pipe1_param.width *
                             (size_t)camera->pipe1_param.height *
                             (size_t)camera->pipe1_param.bpp;
        uint8_t *kick_buf = hal_mem_alloc_aligned(frame_bytes, CAMERA_MEMORY_ALIGNMENT, MEM_VIDEO);
        if (kick_buf == NULL) {
            camera->pipe1_ondemand = false;
            return AICAM_ERROR_NO_MEMORY;
        }
        while (osSemaphoreAcquire(camera->sem_pipe1, 0) == osOK) {}
        CLEAR_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTREQ | DCMIPP_P1FCTCR_CPTMODE);
        __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_FRAME | DCMIPP_FLAG_PIPE1_OVR | DCMIPP_FLAG_AXI_TRANSFER_ERROR);
        hdcmipp->PipeState[DCMIPP_PIPE1] = HAL_DCMIPP_PIPE_STATE_READY;
        camera->pipe1_snap_active = true;
        camera->pipe1_snap_done = false;
        int32_t ret = CMW_CAMERA_Start(DCMIPP_PIPE1, kick_buf, CMW_MODE_SNAPSHOT);
        if (ret != CMW_ERROR_NONE) {
            camera->pipe1_snap_active = false;
            camera->pipe1_ondemand = false;
            hal_mem_free(kick_buf);
            LOG_DRV_ERROR("pipe1 on-demand kick start failed: %ld", (long)ret);
            return AICAM_ERROR;
        }
        (void)osSemaphoreAcquire(camera->sem_pipe1, 500);
        CLEAR_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTREQ);
        uint32_t t0 = HAL_GetTick();
        while ((hdcmipp->Instance->CMSR1 & DCMIPP_CMSR1_P1CPTACT) != 0U &&
               (HAL_GetTick() - t0) < 100U) {
            osDelay(1);
        }
        WRITE_REG(hdcmipp->Instance->P1PPM0AR1, 0U);
        camera->pipe1_snap_active = false;
        hal_mem_free(kick_buf);
    } else {
        /* PIPE2 already started sensor + CSI VC0. Arm PIPE1 VC0 + PIPEN with
         * CPTREQ=0 (no DMA writes, 0 B buffer) and enable PIPE1 VSYNC for ISP. */
        CLEAR_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTREQ | DCMIPP_P1FCTCR_CPTMODE);
        WRITE_REG(hdcmipp->Instance->P1PPM0AR1, 0U);
        MODIFY_REG(hdcmipp->Instance->P1FSCR, DCMIPP_P1FSCR_VC,
                   DCMIPP_VIRTUAL_CHANNEL0 << DCMIPP_P1FSCR_VC_Pos);
        SET_BIT(hdcmipp->Instance->P1FSCR, DCMIPP_P1FSCR_PIPEN);
    }

    __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_VSYNC | DCMIPP_FLAG_PIPE1_FRAME |
                                     DCMIPP_FLAG_PIPE1_OVR | DCMIPP_FLAG_AXI_TRANSFER_ERROR);
    hdcmipp->PipeState[DCMIPP_PIPE1] = HAL_DCMIPP_PIPE_STATE_READY;
    __HAL_DCMIPP_ENABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_VSYNC);
    camera->state.pipe1_state = PIPE_START;
    LOG_DRV_INFO("pipe1 started in on-demand snapshot mode (%dx%d, 0 B idle)",
                 camera->pipe1_param.width, camera->pipe1_param.height);
    return AICAM_OK;
}

static int pipe1_stop_ondemand(camera_t *camera, bool stop_vc)
{
    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
    if (hdcmipp != NULL) {
        __HAL_DCMIPP_DISABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_FRAME | DCMIPP_IT_PIPE1_VSYNC | DCMIPP_IT_PIPE1_OVR);
        if (stop_vc) {
            (void)HAL_DCMIPP_CSI_PIPE_Stop(hdcmipp, DCMIPP_PIPE1, DCMIPP_VIRTUAL_CHANNEL0);
        } else {
            /* Stop PIPE1 ONLY without touching shared CSI VC0 (PIPE2 stays live). */
            CLEAR_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTREQ | DCMIPP_P1FCTCR_CPTMODE);
            uint32_t t0 = HAL_GetTick();
            while ((hdcmipp->Instance->CMSR1 & DCMIPP_CMSR1_P1CPTACT) != 0U &&
                   (HAL_GetTick() - t0) < 100U) {
                osDelay(1);
            }
            CLEAR_BIT(hdcmipp->Instance->P1FSCR, DCMIPP_P1FSCR_PIPEN);
            hdcmipp->PipeState[DCMIPP_PIPE1] = HAL_DCMIPP_PIPE_STATE_READY;
        }
        WRITE_REG(hdcmipp->Instance->P1PPM0AR1, 0U);
        __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_FRAME | DCMIPP_FLAG_PIPE1_VSYNC |
                                         DCMIPP_FLAG_PIPE1_OVR | DCMIPP_FLAG_AXI_TRANSFER_ERROR);
    }
    if (camera->pipe1_snap_buf != NULL) {
        hal_mem_free(camera->pipe1_snap_buf);
        camera->pipe1_snap_buf = NULL;
    }
    camera->pipe1_ondemand = false;
    camera->pipe1_snap_active = false;
    camera->pipe1_snap_done = false;
    camera->state.pipe1_state = PIPE_STOP;
    return AICAM_OK;
}

/* Trigger a single 1-frame DCMIPP snapshot into a freshly allocated MEM_VIDEO
 * buffer. Caller MUST hold camera->mtx_id (temporarily released while waiting
 * on hardware DMA so PIPE2 preview/AI ioctls never stall). */
static int pipe1_ondemand_capture(camera_t *camera, uint8_t **out_buf, uint32_t *out_size, uint32_t *out_frame_id)
{
    if (!camera || !out_buf || !out_size) {
        return AICAM_ERROR_INVALID_PARAM;
    }
    if (camera->pipe1_snap_buf != NULL || camera->pipe1_snap_active) {
        return AICAM_ERROR_BUSY;
    }

    /* Honor startup_skip_frames if a fast-capture caller arrives right after start */
    if (camera->skip_frame_counter > 0) {
        uint32_t wait_ms = (uint32_t)camera->skip_frame_counter * 45U + 200U;
        uint32_t t0 = HAL_GetTick();
        camera->mtx_isr = 0;
        osMutexRelease(camera->mtx_id);
        while (camera->skip_frame_counter > 0 && (HAL_GetTick() - t0) < wait_ms) {
            osDelay(10);
        }
        osMutexAcquire(camera->mtx_id, osWaitForever);
        camera->mtx_isr = 1;
        if (!camera->pipe1_ondemand || camera->state.pipe1_state != PIPE_START) {
            return AICAM_ERROR_NOT_SUPPORTED;
        }
        if (camera->pipe1_snap_buf != NULL || camera->pipe1_snap_active) {
            return AICAM_ERROR_BUSY;
        }
    }

    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
    if (hdcmipp == NULL) {
        return AICAM_ERROR;
    }

    size_t frame_bytes = (size_t)camera->pipe1_param.width *
                         (size_t)camera->pipe1_param.height *
                         (size_t)camera->pipe1_param.bpp;
    uint8_t *snap_buf = hal_mem_alloc_aligned(frame_bytes, CAMERA_MEMORY_ALIGNMENT, MEM_VIDEO);
    if (snap_buf == NULL) {
        LOG_DRV_ERROR("pipe1 on-demand snapshot alloc failed (%u bytes)", (unsigned)frame_bytes);
        return AICAM_ERROR_NO_MEMORY;
    }

    while (osSemaphoreAcquire(camera->sem_pipe1, 0) == osOK) {}

    CLEAR_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTREQ | DCMIPP_P1FCTCR_CPTMODE);
    __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_FRAME | DCMIPP_FLAG_PIPE1_OVR | DCMIPP_FLAG_AXI_TRANSFER_ERROR);
    __HAL_DCMIPP_CSI_CLEAR_FLAG(CSI_S, DCMIPP_CSI_FLAG_CRCERR | DCMIPP_CSI_FLAG_SYNCERR |
                                       DCMIPP_CSI_FLAG_WDERR | DCMIPP_CSI_FLAG_SPKTERR | DCMIPP_CSI_FLAG_IDERR);
    hdcmipp->PipeState[DCMIPP_PIPE1] = HAL_DCMIPP_PIPE_STATE_READY;

    camera->pipe1_snap_buf = snap_buf;
    camera->pipe1_snap_done = false;
    camera->pipe1_snap_active = true;

    HAL_StatusTypeDef hret = HAL_DCMIPP_CSI_PIPE_Start(hdcmipp, DCMIPP_PIPE1,
                                                       DCMIPP_VIRTUAL_CHANNEL0,
                                                       (uint32_t)snap_buf,
                                                       DCMIPP_MODE_SNAPSHOT);
    if (hret != HAL_OK) {
        camera->pipe1_snap_active = false;
        camera->pipe1_snap_buf = NULL;
        hal_mem_free(snap_buf);
        __HAL_DCMIPP_ENABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_VSYNC);
        LOG_DRV_ERROR("pipe1 on-demand snapshot start failed: %d", (int)hret);
        return AICAM_ERROR;
    }

    /* Release camera mutex while waiting ~33-66ms for hardware DMA so PIPE2 stays fluent */
    camera->mtx_isr = 0;
    osMutexRelease(camera->mtx_id);
    osStatus_t sem_st = osSemaphoreAcquire(camera->sem_pipe1, 1000);
    osMutexAcquire(camera->mtx_id, osWaitForever);
    camera->mtx_isr = 1;

    if (sem_st != osOK || !camera->pipe1_snap_done) {
        LOG_DRV_ERROR("pipe1 on-demand snapshot timeout (sem=%d done=%d cptact=%lu ovr=%d)",
                      (int)sem_st, (int)camera->pipe1_snap_done,
                      (unsigned long)((hdcmipp->Instance->CMSR1 & DCMIPP_CMSR1_P1CPTACT) ? 1U : 0U),
                      __HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_OVR) ? 1 : 0);
        __HAL_DCMIPP_DISABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_FRAME | DCMIPP_IT_PIPE1_OVR);
        CLEAR_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTREQ | DCMIPP_P1FCTCR_CPTMODE);
        uint32_t t0 = HAL_GetTick();
        while ((hdcmipp->Instance->CMSR1 & DCMIPP_CMSR1_P1CPTACT) != 0U &&
               (HAL_GetTick() - t0) < 100U) {
            osDelay(1);
        }
        WRITE_REG(hdcmipp->Instance->P1PPM0AR1, 0U);
        hdcmipp->PipeState[DCMIPP_PIPE1] = HAL_DCMIPP_PIPE_STATE_READY;
        __HAL_DCMIPP_ENABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_VSYNC);
        camera->pipe1_snap_active = false;
        if (camera->pipe1_snap_buf != NULL) {
            hal_mem_free(camera->pipe1_snap_buf);
            camera->pipe1_snap_buf = NULL;
        }
        return AICAM_ERROR_TIMEOUT;
    }

    /* Ensure CPU reads freshly DMA'd pixels from PSRAM */
    uintptr_t inv_start = ((uintptr_t)snap_buf) & ~((uintptr_t)31U);
    uintptr_t inv_end = (((uintptr_t)snap_buf) + frame_bytes + 31U) & ~((uintptr_t)31U);
    SCB_InvalidateDCache_by_Addr((uint32_t *)inv_start, (int32_t)(inv_end - inv_start));

    *out_buf = snap_buf;
    *out_size = (uint32_t)frame_bytes;
    if (out_frame_id != NULL) {
        *out_frame_id = (uint32_t)camera->current_frame_id;
    }
    return AICAM_OK;
}

static int pipe1_start(camera_t *camera)
{
    if (camera->pipe1_param.buffer_nb == 1) {
        return pipe1_start_ondemand(camera);
    }
    camera->pipe1_ondemand = false;
    return pipe_start_common(camera, DCMIPP_PIPE1, &camera->pipe1_buffer, 
                           &camera->pipe1_param, &camera->pipe1_dq, &camera->state.pipe1_state);
}

// Common pipe stop function
static int pipe_stop_common(camera_t *camera, uint32_t pipe_id, pipe_buffer_t **pipe_buffer, 
                           pipe_params_t *pipe_param, camera_dq_t *dq, PIPE_STATE_E *pipe_state)
{
    LOG_DRV_DEBUG("camera pipe%lu stop", pipe_id);
    int32_t ret = HAL_OK;
    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
    
    if(!camera->is_init)
        return AICAM_ERROR_NOT_FOUND;
        
    if(*pipe_state == PIPE_START){
        // disable frame interrupt
        if (hdcmipp != NULL) {
            if (pipe_id == DCMIPP_PIPE1) {
                __HAL_DCMIPP_DISABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_FRAME | DCMIPP_IT_PIPE1_VSYNC);
            } else if (pipe_id == DCMIPP_PIPE2) {
                __HAL_DCMIPP_DISABLE_IT(hdcmipp, DCMIPP_IT_PIPE2_FRAME | DCMIPP_IT_PIPE2_VSYNC);
            }
        }
        
        // stop pipe
        ret = HAL_DCMIPP_CSI_PIPE_Stop(hdcmipp, pipe_id, DCMIPP_VIRTUAL_CHANNEL0);
        if(ret == HAL_OK){
            // clear memory address register, prevent DCMIPP from accessing released memory
            if (hdcmipp != NULL) {
                if (pipe_id == DCMIPP_PIPE1) {
                    WRITE_REG(hdcmipp->Instance->P1PPM0AR1, 0U);
                    if ((hdcmipp->Instance->P1PPCR & DCMIPP_P1PPCR_DBM) == DCMIPP_P1PPCR_DBM) {
                        WRITE_REG(hdcmipp->Instance->P1PPM0AR2, 0U);
                    }
                } else if (pipe_id == DCMIPP_PIPE2) {
                    WRITE_REG(hdcmipp->Instance->P2PPM0AR1, 0U);
                    if ((hdcmipp->Instance->P2PPCR & DCMIPP_P2PPCR_DBM) == DCMIPP_P2PPCR_DBM) {
                        WRITE_REG(hdcmipp->Instance->P2PPM0AR2, 0U);
                    }
                }
                
                // clear AXI Transfer Error flag
                __HAL_DCMIPP_CLEAR_FLAG(hdcmipp, DCMIPP_FLAG_AXI_TRANSFER_ERROR);
            }
            
            // update state and release resources
            buffer_reset(*pipe_buffer, pipe_param->buffer_nb, dq);
            *pipe_state = PIPE_STOP;
            pipe_buffer_release(*pipe_buffer, pipe_param, dq);
            hal_mem_free(*pipe_buffer);
            *pipe_buffer = NULL;
            return AICAM_OK;
        }else{
            /*
             * The stop failed and PIPEN says which half. If the pipe is still
             * enabled, DCMIPP_Stop timed out with the capture request already
             * cleared: DMA may still be active so the buffers must stay, and
             * re-enabling the interrupt alone would not bring frames back --
             * re-assert the capture request so the pipe genuinely keeps
             * running for the caller's retry. If the pipe is disabled, the
             * capture drained but the CSI virtual channel failed to stop; the
             * HAL pipe state cannot be rebuilt from here, so just report it.
             */
            if (hdcmipp != NULL) {
                if (pipe_id == DCMIPP_PIPE1 &&
                    (hdcmipp->Instance->P1FSCR & DCMIPP_P1FSCR_PIPEN) != 0U) {
                    SET_BIT(hdcmipp->Instance->P1FCTCR, DCMIPP_P1FCTCR_CPTREQ);
                    __HAL_DCMIPP_ENABLE_IT(hdcmipp, DCMIPP_IT_PIPE1_FRAME | DCMIPP_IT_PIPE1_VSYNC);
                } else if (pipe_id == DCMIPP_PIPE2 &&
                           (hdcmipp->Instance->P2FSCR & DCMIPP_P2FSCR_PIPEN) != 0U) {
                    SET_BIT(hdcmipp->Instance->P2FCTCR, DCMIPP_P2FCTCR_CPTREQ);
                    __HAL_DCMIPP_ENABLE_IT(hdcmipp, DCMIPP_IT_PIPE2_FRAME | DCMIPP_IT_PIPE2_VSYNC);
                }
            }
            LOG_DRV_ERROR("pipe%lu stop failed: %d\r\n", pipe_id, ret);
            return AICAM_ERROR;
        }
    }
    LOG_DRV_DEBUG("pipe%lu already stop \r\n", pipe_id);
    return AICAM_OK;
}

static int pipe1_stop(camera_t *camera)
{
    if (camera->pipe1_ondemand) {
        bool stop_vc = (camera->state.pipe2_state != PIPE_START);
        return pipe1_stop_ondemand(camera, stop_vc);
    }
    return pipe_stop_common(camera, DCMIPP_PIPE1, &camera->pipe1_buffer, 
                          &camera->pipe1_param, &camera->pipe1_dq, &camera->state.pipe1_state);
}

static int pipe2_start(camera_t *camera)
{
    return pipe_start_common(camera, DCMIPP_PIPE2, &camera->pipe2_buffer, 
                           &camera->pipe2_param, &camera->pipe2_dq, &camera->state.pipe2_state);
}

static int pipe2_stop(camera_t *camera)
{
    return pipe_stop_common(camera, DCMIPP_PIPE2, &camera->pipe2_buffer, 
                          &camera->pipe2_param, &camera->pipe2_dq, &camera->state.pipe2_state);
}

static int camera_start(void *priv)
{
    LOG_DRV_DEBUG("camera_start \r\n");
    camera_t *camera = (camera_t *)priv;
    int ret;
    if(!camera->is_init){
        if (camera->sem_init == NULL || osSemaphoreAcquire(camera->sem_init, 2000) != osOK || !camera->is_init) {
            return AICAM_ERROR_NOT_FOUND;
        }
    }

    osMutexAcquire(camera->mtx_id, osWaitForever);
    camera->mtx_isr = 1;
    if(camera->state.camera_state == CAMERA_START){
        LOG_DRV_DEBUG("camera already start \r\n");
        camera->mtx_isr = 0;
        osMutexRelease(camera->mtx_id);
        return AICAM_OK;
    }

    // Set ISP initialization parameters before starting camera
    CMW_CAMERA_SetISPInitParam(&camera->isp_iq_param);
    /* QS fast wake: hand the AE restart state to the middleware so AEC init
     * resumes from the last convergent exposure/gain instead of the black
     * frame (seeded from NVS "ae_state" by the snapshot thread). */
    (void)CMW_CAMERA_EnableRestartState(&s_ae_restart_state);

    /* When PIPE1 uses on-demand snapshot (buffer_nb == 1) alongside PIPE2,
     * start PIPE2 first so CMW_CAMERA_Start(PIPE2) brings up sensor + CSI VC0. */
    bool start_pipe2_first = ((camera->device_ctrl_pipe & CAMERA_CTRL_PIPE1_BIT) != 0) &&
                             ((camera->device_ctrl_pipe & CAMERA_CTRL_PIPE2_BIT) != 0) &&
                             (camera->pipe1_param.buffer_nb == 1);

    if (start_pipe2_first) {
        ret = pipe2_start(camera);
        if(ret != AICAM_OK){
            camera->mtx_isr = 0;
            osMutexRelease(camera->mtx_id);
            return ret;
        }
        ret = pipe1_start(camera);
        if(ret != AICAM_OK){
            pipe2_stop(camera);
            camera->mtx_isr = 0;
            osMutexRelease(camera->mtx_id);
            return ret;
        }
    } else {
        if((camera->device_ctrl_pipe & CAMERA_CTRL_PIPE1_BIT) != 0){
            ret = pipe1_start(camera);
            if(ret != AICAM_OK){
                camera->mtx_isr = 0;
                osMutexRelease(camera->mtx_id);
                return ret;
            }
        }

        if((camera->device_ctrl_pipe & CAMERA_CTRL_PIPE2_BIT) != 0){
            ret = pipe2_start(camera);
            if(ret != AICAM_OK){
                if((camera->device_ctrl_pipe & CAMERA_CTRL_PIPE1_BIT) != 0){
                    pipe1_stop(camera);
                }
                camera->mtx_isr = 0;
                osMutexRelease(camera->mtx_id);
                return ret;
            }
        }
    }

    camera->state.camera_state = CAMERA_START;
    camera->mtx_isr = 0;
    osMutexRelease(camera->mtx_id);
    return AICAM_OK;
}

static int camera_stop(void *priv)
{
    LOG_DRV_DEBUG("camera_stop \r\n");
    camera_t *camera = (camera_t *)priv;
    if(!camera->is_init)
        return AICAM_ERROR_NOT_FOUND;

    osMutexAcquire(camera->mtx_id, osWaitForever);
    camera->mtx_isr = 1;
    if(camera->state.camera_state == CAMERA_STOP){
        LOG_DRV_DEBUG("camera already stop \r\n");
        camera->mtx_isr = 0;
        osMutexRelease(camera->mtx_id);
        return AICAM_OK;
    }

    if((camera->device_ctrl_pipe & CAMERA_CTRL_PIPE1_BIT) != 0){
        pipe1_stop(camera);
    }

    if((camera->device_ctrl_pipe & CAMERA_CTRL_PIPE2_BIT) != 0){
        pipe2_stop(camera);
    }

    camera->state.camera_state = CAMERA_STOP;
    camera->mtx_isr = 0;
    osMutexRelease(camera->mtx_id);
    return AICAM_OK;
}

static void cameraProcess(void *argument)
{
    camera_t *camera = (camera_t *)argument;
    int ret;

#if CAMERA_TASK_DELAY_MS > 0
    osDelay(CAMERA_TASK_DELAY_MS);
#endif
    /* IR-CUT homing edge (IR boards): the filter driver is edge-driven and
     * its lens position is unknown after power-up. The pin was claimed at
     * the strap level (HIGH = day, no edge) in camera_init; pulling it LOW
     * here is the one deterministic edge — it homes the new (inverted)
     * filter into the NIGHT position, the boot default. The sensor rail was
     * enabled in camera_init a moment ago: give it a short stabilization
     * delay first so the edge cannot precede driver power-up (review
     * feedback). The LOW level then persists through the whole CAM_Init
     * sensor bring-up (settle window), and the system boots in NIGHT mode
     * by default. */
    const aicam_bool_t ircut_home =
        (board_is_ir() == AICAM_TRUE) && (s_ircut_state != 0xFFU);
    if (ircut_home) {
        osDelay(10); /* IR-CUT power-rail (PA6) stabilization before the homing edge */
        camera_ircut_write(1U); /* LOW = night: the homing edge */
    }
    ret = CAM_Init(camera);
    // printf("camera init end, %lu ms\r\n", HAL_GetTick());
    if(ret != CMW_ERROR_NONE){
        if (camera->ircut_pwr_handle != 0) {
            HAL_GPIO_WritePin(IR_CUT_A_GPIO_Port, IR_CUT_A_Pin, GPIO_PIN_RESET);
            pwr_manager_release(camera->ircut_pwr_handle);
            camera->ircut_pwr_handle = 0;
            s_ircut_state = 0xFFU;
        }
        pwr_manager_release(camera->pwr_handle);
        LOG_DRV_ERROR("camera init failed \r\n");
        osThreadExit();
        return;
    }
    if (ircut_home) s_ircut_state = 1U; /* homed to NIGHT — LOW stays as the boot default */
    camera->is_init = true;
    osSemaphoreRelease(camera->sem_init);
    while (camera->is_init) {
        if (osSemaphoreAcquire(camera->sem_isp, CAMERA_ISP_SEM_TIMEOUT_MS) == osOK) {
            //osMutexAcquire(camera->mtx_id, osWaitForever);
            CMW_CAMERA_Run();
            //osMutexRelease(camera->mtx_id);
        }
        // if (g_camera.current_frame_id % 30 == 0) {
        //     printf("id: %ld\r\n", g_camera.current_frame_id);
        // }
    }
    osThreadExit();
}

/* Wait for a READY frame while releasing camera->mtx_id during the semaphore
 * sleep so concurrent RETURN_PIPE1/2_BUFFER and other-pipe ioctls never stall
 * behind a waiting consumer. */
static pipe_buffer_t *pipe_wait_for_ready_buffer(camera_t *camera,
                                                 pipe_buffer_t **pipe_buf_ptr,
                                                 pipe_params_t *pipe_param,
                                                 camera_dq_t *dq,
                                                 PIPE_STATE_E *pipe_state,
                                                 osSemaphoreId_t sem,
                                                 bool clean_only,
                                                 uint8_t *clean_waiters)
{
    pipe_buffer_t *buf = buffer_get_latest_ready(*pipe_buf_ptr, pipe_param->buffer_nb, dq, clean_only);
    if (buf != NULL) {
        return buf;
    }

    uint32_t timeout = CAMERA_BUFFER_TIMEOUT_MS;
    if (clean_only && timeout < 120U) {
        /* Allow up to ~3 frames so an in-flight mutated VENC frame on a
         * 2-buffer pool finishes and the next frame arrives unmutated. */
        timeout = 120U;
    }
    if (camera->skip_frame_counter > 0 && pipe_param->fps > 0) {
        timeout += (camera->skip_frame_counter * 1000U / pipe_param->fps) + CAMERA_BUFFER_TIMEOUT_MS;
    }
    uint32_t t0 = HAL_GetTick();

    if (clean_only && clean_waiters != NULL) {
        (*clean_waiters)++;
    }

    while (1) {
        uint32_t elapsed = HAL_GetTick() - t0;
        if (elapsed >= timeout) {
            break;
        }
        uint32_t remain = timeout - elapsed;
        camera->mtx_isr = 0;
        osMutexRelease(camera->mtx_id);
        osStatus_t st = osSemaphoreAcquire(sem, remain);
        osMutexAcquire(camera->mtx_id, osWaitForever);
        camera->mtx_isr = 1;

        if (*pipe_state != PIPE_START || *pipe_buf_ptr == NULL) {
            buf = NULL;
            break;
        }
        buf = buffer_get_latest_ready(*pipe_buf_ptr, pipe_param->buffer_nb, dq, clean_only);
        if (buf != NULL || st != osOK) {
            break;
        }
    }

    if (clean_only && clean_waiters != NULL && *clean_waiters > 0) {
        (*clean_waiters)--;
    }
    return buf;
}

static int camera_ioctl(void *priv, unsigned int cmd, unsigned char* ubuf, unsigned long arg)
{
    camera_t *camera = (camera_t *)priv;
    CAM_CMD_E cam_cmd = (CAM_CMD_E)cmd;
    pipe_buffer_t *buffer = NULL;
    uint8_t *new_buffer = NULL; // buffer to replace the unshared buffer
    int ret = AICAM_OK;
    int i = 0;

    if(!camera->is_init){
        if (camera->sem_init == NULL || osSemaphoreAcquire(camera->sem_init, 2000) != osOK || !camera->is_init) {
            return AICAM_ERROR_NOT_FOUND;
        }
    }
    osMutexAcquire(camera->mtx_id, osWaitForever);
    camera->mtx_isr = 1;
    switch (cam_cmd)
    {
        case CAM_CMD_SET_SENSOR_PARAM:
            if(ubuf == NULL || arg != sizeof(sensor_params_t)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            sensor_params_t temp_param;
            memcpy(&temp_param, ubuf, sizeof(sensor_params_t));

            if(temp_param.mirror_flip != camera->sensor_param.mirror_flip){
                if(CMW_CAMERA_SetMirrorFlip(temp_param.mirror_flip) != CMW_ERROR_NONE){
                    ret = AICAM_ERROR_INVALID_PARAM;
                    break;
                }else{
                    camera->sensor_param.mirror_flip = temp_param.mirror_flip;
                }
            }

            ret = AICAM_OK;
            break;
        
        case CAM_CMD_GET_SENSOR_PARAM:
            if(ubuf == NULL || arg != sizeof(sensor_params_t)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }

            memcpy(ubuf, &camera->sensor_param, sizeof(sensor_params_t));
            ret = AICAM_OK;
            break;

        case CAM_CMD_SET_ISP_PARAM:
            if(ubuf == NULL || arg != sizeof(ISP_IQParamTypeDef)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            memcpy(&camera->isp_iq_param, ubuf, sizeof(ISP_IQParamTypeDef));
            ret = AICAM_OK;
            // #include "crc.h"
            // uint32_t crc32 = CRC_Calculate(ubuf, sizeof(ISP_IQParamTypeDef));
            // printf("isp crc32: 0x%08lX\r\n", crc32);
            break;

        case CAM_CMD_GET_ISP_PARAM:
            if(ubuf == NULL || arg != sizeof(ISP_IQParamTypeDef)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            memcpy(ubuf, &camera->isp_iq_param, sizeof(ISP_IQParamTypeDef));
            ret = AICAM_OK;
            break;

        case CAM_CMD_SET_PIPE_CTRL:
            if(camera->state.camera_state == CAMERA_START){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            camera->device_ctrl_pipe = *ubuf & (CAMERA_CTRL_PIPE1_BIT | CAMERA_CTRL_PIPE2_BIT);
            ret = AICAM_OK;
            break;
        case CAM_CMD_SET_PIPE1_PARAM:
            if(camera->state.pipe1_state != PIPE_STOP){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            if(ubuf == NULL || arg != sizeof(pipe_params_t)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            /* buffer_nb == 1 selects on-demand single-frame DCMIPP snapshot mode;
               buffer_nb >= 2 uses continuous multi-buffer DMA ring. */
            if(((pipe_params_t *)ubuf)->buffer_nb < 1){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            memcpy(&camera->pipe1_param, ubuf, sizeof(pipe_params_t));
            ret = DCMIPP_Pipe1Init(camera);
            break;

        case CAM_CMD_SET_PIPE2_PARAM:
            if(camera->state.pipe2_state != PIPE_STOP){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            if(ubuf == NULL || arg != sizeof(pipe_params_t)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            /* One buffer cannot work: the frame event needs somewhere to write
               while a consumer holds the published frame. */
            if(((pipe_params_t *)ubuf)->buffer_nb < 2){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            memcpy(&camera->pipe2_param, ubuf, sizeof(pipe_params_t));
            ret = DCMIPP_Pipe2Init(camera);
            break;

        case CAM_CMD_GET_PIPE1_PARAM:
            if(ubuf == NULL || arg != sizeof(pipe_params_t)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            memcpy(ubuf, &camera->pipe1_param, sizeof(pipe_params_t));
            ret = AICAM_OK;
            break;

        case CAM_CMD_GET_PIPE2_PARAM:
            if(ubuf == NULL || arg != sizeof(pipe_params_t)){
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            memcpy(ubuf, &camera->pipe2_param, sizeof(pipe_params_t));
            ret = AICAM_OK;
            break;

        case CAM_CMD_SET_PIPE1_START:
            if(camera->state.camera_state == CAMERA_START){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            ret = pipe1_start(camera);
            break;

        case CAM_CMD_SET_PIPE1_STOP:
            if(camera->state.camera_state == CAMERA_STOP){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            ret = pipe1_stop(camera);
            break;

        case CAM_CMD_SET_PIPE2_START:
            if(camera->state.camera_state == CAMERA_START){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            ret = pipe2_start(camera);
            break;

        case CAM_CMD_SET_PIPE2_STOP:
            if(camera->state.camera_state == CAMERA_STOP){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            ret = pipe2_stop(camera);
            break;

        case CAM_CMD_GET_PIPE1_BUFFER:
            if(camera->state.pipe1_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            if (camera->pipe1_ondemand) {
                uint8_t *snap_buf = NULL;
                uint32_t snap_sz = 0;
                ret = pipe1_ondemand_capture(camera, &snap_buf, &snap_sz, NULL);
                if (ret == AICAM_OK) {
                    *((unsigned char **)ubuf) = snap_buf;
                    ret = (int)snap_sz;
                }
                break;
            }
            buffer = pipe_wait_for_ready_buffer(camera, &camera->pipe1_buffer, &camera->pipe1_param,
                                                &camera->pipe1_dq, &camera->state.pipe1_state, camera->sem_pipe1,
                                                (arg & CAM_GET_BUF_FLAG_CLEAN) != 0UL,
                                                &camera->pipe1_clean_waiters);
            if (buffer != NULL) {
                *((unsigned char **)ubuf) = buffer->data;
                ret = camera->pipe1_param.width * camera->pipe1_param.height * camera->pipe1_param.bpp;
            } else {
                ret = AICAM_ERROR_NOT_FOUND;
            }
            break;
        
        case CAM_CMD_GET_PIPE2_BUFFER:
            if(camera->state.pipe2_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            if (camera->pipe2_param.extbuffer_flag == 1) {
                if(camera->pipe2_param.extbuffer != NULL) {
                    *((unsigned char **)ubuf) = camera->pipe2_param.extbuffer;
                    ret = camera->pipe2_param.width * camera->pipe2_param.height * camera->pipe2_param.bpp;
                } else {
                    ret = AICAM_ERROR_NOT_FOUND;
                }
            } else {
                buffer = pipe_wait_for_ready_buffer(camera, &camera->pipe2_buffer, &camera->pipe2_param,
                                                    &camera->pipe2_dq, &camera->state.pipe2_state, camera->sem_pipe2,
                                                    false, NULL);
                if (buffer != NULL) {
                    *((unsigned char **)ubuf) = buffer->data;
                    ret = camera->pipe2_param.width * camera->pipe2_param.height * camera->pipe2_param.bpp;
                } else {
                    ret = AICAM_ERROR_NOT_FOUND;
                }
            }
            break;

        case CAM_CMD_GET_PIPE1_BUFFER_WITH_FRAME_ID:
            if(camera->state.pipe1_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            if (camera->pipe1_ondemand) {
                camera_buffer_with_frame_id_t *result = (camera_buffer_with_frame_id_t *)ubuf;
                ret = pipe1_ondemand_capture(camera, &result->buffer, &result->size, &result->frame_id);
                break;
            }
            buffer = pipe_wait_for_ready_buffer(camera, &camera->pipe1_buffer, &camera->pipe1_param,
                                                &camera->pipe1_dq, &camera->state.pipe1_state, camera->sem_pipe1,
                                                (arg & CAM_GET_BUF_FLAG_CLEAN) != 0UL,
                                                &camera->pipe1_clean_waiters);
            if (buffer != NULL) {
                camera_buffer_with_frame_id_t *result = (camera_buffer_with_frame_id_t *)ubuf;
                result->buffer = buffer->data;
                result->frame_id = buffer->frame_id;
                result->size = camera->pipe1_param.width * camera->pipe1_param.height * camera->pipe1_param.bpp;
                ret = AICAM_OK;
            } else {
                ret = AICAM_ERROR_NOT_FOUND;
            }
            break;

        case CAM_CMD_GET_PIPE2_BUFFER_WITH_FRAME_ID:
            if(camera->state.pipe2_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            if (camera->pipe2_param.extbuffer_flag == 1) {
                if(camera->pipe2_param.extbuffer != NULL) {
                    camera_buffer_with_frame_id_t *result = (camera_buffer_with_frame_id_t *)ubuf;
                    result->buffer = camera->pipe2_param.extbuffer;
                    result->frame_id = camera->current_frame_id;  // Use current_frame_id for extbuffer
                    result->size = camera->pipe2_param.width * camera->pipe2_param.height * camera->pipe2_param.bpp;
                    ret = AICAM_OK;
                } else {
                    ret = AICAM_ERROR_NOT_FOUND;
                }
            } else {
                buffer = pipe_wait_for_ready_buffer(camera, &camera->pipe2_buffer, &camera->pipe2_param,
                                                    &camera->pipe2_dq, &camera->state.pipe2_state, camera->sem_pipe2,
                                                    false, NULL);
                if(buffer != NULL){
                    camera_buffer_with_frame_id_t *result = (camera_buffer_with_frame_id_t *)ubuf;
                    result->buffer = buffer->data;
                    result->frame_id = buffer->frame_id;
                    result->size = camera->pipe2_param.width * camera->pipe2_param.height * camera->pipe2_param.bpp;
                    ret = AICAM_OK;
                }else{
                    ret = AICAM_ERROR_NOT_FOUND;
                }
            }
            break;

        case CAM_CMD_RETURN_PIPE1_BUFFER:
            if (camera->state.pipe1_state != PIPE_START){
                ret = AICAM_ERROR_NOT_FOUND;
                break;
            }
            if (camera->pipe1_ondemand) {
                if (camera->pipe1_snap_buf != NULL && camera->pipe1_snap_buf == ubuf) {
                    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
                    if (hdcmipp != NULL) {
                        WRITE_REG(hdcmipp->Instance->P1PPM0AR1, 0U);
                    }
                    hal_mem_free(camera->pipe1_snap_buf);
                    camera->pipe1_snap_buf = NULL;
                    ret = AICAM_OK;
                } else {
                    ret = AICAM_ERROR_NOT_FOUND;
                }
                break;
            }
            // printf("Return PIPE1 buffer: 0x%p, osThreadGetId: 0x%p\r\n", ubuf, osThreadGetId());
            ret = AICAM_ERROR_NOT_FOUND; /* caller can fall back to the other pipe's pool */
            for (i = 0; i < camera->pipe1_param.buffer_nb; ++i) {
                if (camera->pipe1_buffer[i].data == ubuf) {
                    camera->pipe1_buffer[i].return_count++;
                    if (camera->pipe1_buffer[i].return_count >= camera->pipe1_buffer[i].owner_count) {
                        buffer_release_isr(&camera->pipe1_buffer[i], &camera->pipe1_dq);
                    }
                    ret = AICAM_OK;
                    break;
                }
            }
            break;

        case CAM_CMD_RETURN_PIPE2_BUFFER:
            if (camera->state.pipe2_state != PIPE_START){
                ret = AICAM_ERROR_NOT_FOUND;
                break;
            }
            // printf("Return PIPE2 buffer: 0x%p, osThreadGetId: 0x%p\r\n", ubuf, osThreadGetId());
            ret = AICAM_ERROR_NOT_FOUND; /* caller can fall back to the other pipe's pool */
            for (i = 0; i < camera->pipe2_param.buffer_nb; ++i) {
                if (camera->pipe2_buffer[i].data == ubuf) {
                    camera->pipe2_buffer[i].return_count++;
                    if (camera->pipe2_buffer[i].return_count >= camera->pipe2_buffer[i].owner_count) {
                        buffer_release_isr(&camera->pipe2_buffer[i], &camera->pipe2_dq);
                    }
                    ret = AICAM_OK;
                    break;
                }
            }
            break;
            
        case CAM_CMD_LOCK_PIPE1_BUFFER:
            if(camera->state.pipe1_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            if (camera->pipe1_ondemand) {
                ret = (camera->pipe1_snap_buf != NULL && camera->pipe1_snap_buf == ubuf) ? AICAM_OK : AICAM_ERROR_NOT_FOUND;
                break;
            }
            if ((arg & CAM_LOCK_FLAG_YIELD_TO_CLEAN) != 0UL && camera->pipe1_clean_waiters > 0) {
                /* A capture is waiting for an unmutated frame: skip preview
                 * in-place drawing for this frame and wake the waiter so it
                 * can share this clean buffer immediately (even on 2-buffer pools). */
                if (camera->sem_pipe1 != NULL) {
                    (void)osSemaphoreRelease(camera->sem_pipe1);
                }
                ret = AICAM_ERROR_BUSY;
                break;
            }
            ret = AICAM_ERROR_BUSY;
            for (i = 0; i < camera->pipe1_param.buffer_nb; ++i) {
                if (camera->pipe1_buffer[i].data == ubuf &&
                    camera->pipe1_buffer[i].state == BUFFER_IN_USE &&
                    (camera->pipe1_buffer[i].owner_count - camera->pipe1_buffer[i].return_count) == 1) {
                    camera->pipe1_buffer[i].is_locked = 1;
                    ret = AICAM_OK;
                    break;
                }
            }
            break;
        
        case CAM_CMD_LOCK_PIPE2_BUFFER:
            if(camera->state.pipe2_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            ret = AICAM_ERROR_BUSY;
            for (i = 0; i < camera->pipe2_param.buffer_nb; ++i) {
                if (camera->pipe2_buffer[i].data == ubuf &&
                    camera->pipe2_buffer[i].state == BUFFER_IN_USE &&
                    (camera->pipe2_buffer[i].owner_count - camera->pipe2_buffer[i].return_count) == 1) {
                    camera->pipe2_buffer[i].is_locked = 1;
                    ret = AICAM_OK;
                    break;
                }
            }
            break;
        
        case CAM_CMD_UNLOCK_PIPE1_BUFFER:
            if(camera->state.pipe1_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            if (camera->pipe1_ondemand) {
                ret = (camera->pipe1_snap_buf != NULL && camera->pipe1_snap_buf == ubuf) ? AICAM_OK : AICAM_ERROR_NOT_FOUND;
                break;
            }
            ret = AICAM_ERROR_NOT_FOUND;
            for (i = 0; i < camera->pipe1_param.buffer_nb; ++i) {
                if (camera->pipe1_buffer[i].data == ubuf && camera->pipe1_buffer[i].is_locked == 1) {
                    camera->pipe1_buffer[i].is_locked = 0;
                    if ((arg & CAM_UNLOCK_FLAG_MUTATED) != 0UL) {
                        camera->pipe1_buffer[i].is_mutated = 1;
                    }
                    ret = AICAM_OK;
                    break;
                }
            }
            break;
        
        case CAM_CMD_UNLOCK_PIPE2_BUFFER:
            if(camera->state.pipe2_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            ret = AICAM_ERROR_NOT_FOUND;
            for (i = 0; i < camera->pipe2_param.buffer_nb; ++i) {
                if (camera->pipe2_buffer[i].data == ubuf && camera->pipe2_buffer[i].is_locked == 1) {
                    camera->pipe2_buffer[i].is_locked = 0;
                    ret = AICAM_OK;
                    break;
                }
            }
            break;

        case CAM_CMD_SET_STARTUP_SKIP_FRAMES:
            if (arg >= 0 && arg <= 300) {  // Limit to reasonable range (max ~10s at 30fps)
                camera->startup_skip_frames = (int)arg;
                ret = AICAM_OK;
            } else {
                ret = AICAM_ERROR_INVALID_PARAM;
            }
            break;

        case CAM_CMD_GET_STARTUP_SKIP_FRAMES:
            if (ubuf != NULL) {
                *((int *)ubuf) = camera->startup_skip_frames;
                ret = AICAM_OK;
            } else {
                ret = AICAM_ERROR_INVALID_PARAM;
            }
            break;

        case CAM_CMD_SET_PIPE2_BUFFER_ADDR:
            if(camera->state.pipe2_state == PIPE_START){
                ret = AICAM_ERROR_BUSY;
                break;
            }
            if(camera->pipe2_buffer != NULL){
                pipe_buffer_release(camera->pipe2_buffer, &camera->pipe2_param, &camera->pipe2_dq);
                hal_mem_free(camera->pipe2_buffer);
                camera->pipe2_buffer = NULL;
            }

            camera->pipe2_param.buffer_nb = 1;
            camera->pipe2_param.extbuffer_flag = 1;
            camera->pipe2_param.extbuffer = (unsigned char *)ubuf;
            ret = AICAM_OK;
            break;

        case CAM_CMD_UNSHARE_PIPE1_BUFFER:
            if(camera->state.pipe1_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            if (camera->pipe1_ondemand) {
                if (camera->pipe1_snap_buf != NULL && camera->pipe1_snap_buf == ubuf) {
                    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
                    if (hdcmipp != NULL) {
                        WRITE_REG(hdcmipp->Instance->P1PPM0AR1, 0U);
                    }
                    camera->pipe1_snap_buf = NULL;
                    ret = AICAM_OK;
                } else {
                    ret = AICAM_ERROR_NOT_FOUND;
                }
                break;
            }
            ret = AICAM_ERROR_NOT_FOUND;
            for (i = 0; i < camera->pipe1_param.buffer_nb; ++i) {
                if (camera->pipe1_buffer[i].data == ubuf && camera->pipe1_buffer[i].state == BUFFER_IN_USE && camera->pipe1_buffer[i].owner_count == 1 && camera->pipe1_buffer[i].owner_list[0] == osThreadGetId()) {
                    if (arg != 0UL) {
                        /* Detach without allocating a replacement buffer (caller is
                         * stopping the pipe immediately). Keep slot IN_USE + locked
                         * so DCMIPP ISR never touches it before pipe_stop_common()
                         * runs, and pipe_buffer_release() skips NULL data pointers. */
                        camera->pipe1_buffer[i].data = NULL;
                        camera->pipe1_buffer[i].is_locked = 1;
                        ret = AICAM_OK;
                        break;
                    }
                    size_t frame_bytes = (size_t)g_camera.pipe1_param.width * g_camera.pipe1_param.height * g_camera.pipe1_param.bpp;
                    new_buffer = hal_mem_alloc_aligned(frame_bytes, CAMERA_MEMORY_ALIGNMENT, MEM_VIDEO);
                    if(new_buffer == NULL){
                        /* Fall back to MEM_LARGE when MEM_VIDEO is at peak */
                        new_buffer = hal_mem_alloc_aligned(frame_bytes, CAMERA_MEMORY_ALIGNMENT, MEM_LARGE);
                    }
                    if(new_buffer == NULL){
                        ret = AICAM_ERROR_OUT_OF_MEMORY;
                        break;
                    }
                    camera->pipe1_buffer[i].data = new_buffer;
                    buffer_release_isr(&camera->pipe1_buffer[i], &camera->pipe1_dq);
                    ret = AICAM_OK;
                    break;
                }
            }
            break;
        case CAM_CMD_UNSHARE_PIPE2_BUFFER:
            if(camera->state.pipe2_state != PIPE_START){
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            ret = AICAM_ERROR_NOT_FOUND;
            for (i = 0; i < camera->pipe2_param.buffer_nb; ++i) {
                if (camera->pipe2_buffer[i].data == ubuf && camera->pipe2_buffer[i].state == BUFFER_IN_USE && camera->pipe2_buffer[i].owner_count == 1 && camera->pipe2_buffer[i].owner_list[0] == osThreadGetId()) {
                    if (arg != 0UL) {
                        camera->pipe2_buffer[i].data = NULL;
                        camera->pipe2_buffer[i].is_locked = 1;
                        ret = AICAM_OK;
                        break;
                    }
                    new_buffer = hal_mem_alloc_aligned(g_camera.pipe2_param.width * g_camera.pipe2_param.height * g_camera.pipe2_param.bpp, CAMERA_MEMORY_ALIGNMENT, MEM_LARGE);
                    if(new_buffer == NULL){
                        ret = AICAM_ERROR_OUT_OF_MEMORY;
                        break;
                    }
                    camera->pipe2_buffer[i].data = new_buffer;
                    buffer_release_isr(&camera->pipe2_buffer[i], &camera->pipe2_dq);
                    ret = AICAM_OK;
                    break;
                }
            }
            break;
        case CAM_CMD_APPLY_ISP_IQ:
            /* Hot-swap ISP IQ on a running pipeline. Mutex is already held,
               serializing against cameraProcess/ISP background processing. */
            if (ubuf == NULL || arg != sizeof(ISP_IQParamTypeDef)) {
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            if (camera->state.camera_state != CAMERA_START) {
                /* Camera not streaming: just cache for next start. */
                memcpy(&camera->isp_iq_param, ubuf, sizeof(ISP_IQParamTypeDef));
                ret = AICAM_OK;
                break;
            }
            {
                ISP_HandleTypeDef *hIsp = camera_get_isp_handle();
                if (hIsp == NULL) {
                    ret = AICAM_ERROR_NOT_FOUND;
                    break;
                }
                ret = camera_apply_isp_iq_runtime(hIsp, (ISP_IQParamTypeDef *)ubuf);
                if (ret == AICAM_OK) {
                    memcpy(&camera->isp_iq_param, ubuf, sizeof(ISP_IQParamTypeDef));
                }
            }
            break;

        case CAM_CMD_GET_STATE:
            /* Snapshot of camera/pipe run states so callers can detect a device
               that was stopped behind their back (e.g. OTA stopped the camera
               mid-burn and the cleanup path never ran). */
            if (ubuf == NULL || arg != sizeof(camera_state_t)) {
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            memcpy(ubuf, &camera->state, sizeof(camera_state_t));
            ret = AICAM_OK;
            break;

        case CAM_CMD_IRCUT_SET:
            /* IR-CUT filter (IR boards). Powered by the sensor rail this
               component holds since camera_init; this ioctl waits for the
               camera init semaphore, so the boot homing edge in
               cameraProcess has already established a deterministic
               position (NIGHT by default with the new filter). The driver
               acts on level CHANGES only — write on
               an actual change, skip same-level commands. */
            if (ubuf == NULL) {
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            if (s_ircut_state == 0xFFU) {
                ret = AICAM_ERROR_NOT_SUPPORTED;
                break;
            }
            {
                uint8_t night = (*ubuf != 0U) ? 1U : 0U;
                if (s_ircut_state != night) {
                    camera_ircut_write(night);
                    s_ircut_state = night;
                }
                /* else: same level — already in position, no edge needed. */
            }
            break;

        case CAM_CMD_IRCUT_GET:
            if (ubuf == NULL) {
                ret = AICAM_ERROR_INVALID_PARAM;
                break;
            }
            *ubuf = s_ircut_state;
            ret = AICAM_OK;
            break;
        default:
            ret = AICAM_ERROR_NOT_SUPPORTED;
            break;
    }
    camera->mtx_isr = 0;
    osMutexRelease(camera->mtx_id);
    return ret;
}
static int pipe_buffer_acquire(pipe_buffer_t *pipe_buffer, pipe_params_t *pipe_param, camera_dq_t *dq, mem_type_t mem_type)
{
    for (int i = 0; i < pipe_param->buffer_nb; i++) {
        pipe_buffer[i].state = BUFFER_IDLE;
        pipe_buffer[i].frame_id = 0;
        if(pipe_param->extbuffer_flag == 1){
            pipe_buffer[i].data = pipe_param->extbuffer;
        }else{
            pipe_buffer[i].data = hal_mem_alloc_aligned(pipe_param->width * pipe_param->height * pipe_param->bpp, CAMERA_MEMORY_ALIGNMENT, mem_type);
            LOG_DRV_DEBUG("pipe buffer alloc address 0x%x size %d\r\n", pipe_buffer[i].data, pipe_param->width * pipe_param->height * pipe_param->bpp);
        }
        if(pipe_buffer[i].data == NULL){
            LOG_DRV_ERROR("pipe buffer alloc failed \r\n");
            return -1;
        }
    }
    // dq->ready_queue = osMessageQueueNew(pipe_param->buffer_nb, sizeof(uint32_t), NULL);
    // dq->idle_sem = osSemaphoreNew(pipe_param->buffer_nb, pipe_param->buffer_nb, NULL);

    /* The array comes from hal_mem_alloc_fast (uninitialized heap): clear the
       owner fields too, or buffer_get_latest_ready's duplicate scan reads
       garbage until the first buffer_release_isr happens to clear them. */
    buffer_reset(pipe_buffer, pipe_param->buffer_nb, dq);

    return 0;
}


static int pipe_buffer_release(pipe_buffer_t *pipe_buffer, pipe_params_t *pipe_param, camera_dq_t *dq)
{
    
    // if (dq->ready_queue != NULL) {
    //     osMessageQueueDelete(dq->ready_queue);
    //     dq->ready_queue = NULL;
    // }

    // if (dq->idle_sem != NULL) {
    //     osSemaphoreDelete(dq->idle_sem);
    //     dq->idle_sem = NULL;
    // }

    if(pipe_param->extbuffer_flag == 1){
        return 0;
    }
    for (int i = 0; i < pipe_param->buffer_nb; i++) {
        if (pipe_buffer[i].data != NULL) {
            hal_mem_free(pipe_buffer[i].data);
        }
    }

    return 0;
}
static int camera_init(void *priv)
{
    // printf("camera init start, %lu ms\r\n", HAL_GetTick());
    camera_t *camera = (camera_t *)priv;
    camera->pwr_handle = pwr_manager_get_handle(PWR_SENSOR_NAME);
    pwr_manager_acquire(camera->pwr_handle);

    /* Motion-blur suppression (image config exposure_cap_us, NVS "img_exp_cap"):
     * BEST-EFFORT early apply. camera_init runs in boot Step 3 while
     * json_config initializes in Step 4, so this read usually fails and the
     * override stays at the default. Quick snapshot reads the NVS key itself
     * before AE restart. Device service reapplies it for normal streaming. */
    {
        image_config_t img_cfg;
        if (json_config_get_device_service_image_config(&img_cfg) == AICAM_OK) {
            CMW_OS04C10_SetExposureCapOverride(img_cfg.exposure_cap_us);
        } else {
            CMW_OS04C10_SetExposureCapOverride(0U); /* config unavailable: default */
        }
    }

    /* NE302 IR-CUT filter (IR boards): control pin PF12 (IR_CUT_A_Pin) with
     * independent power enable on PA6 (PWR_IRCUT_ON_Pin, HIGH = ON).
     * Claim PF12 at HIGH (day) first to avoid a low glitch on init, then turn
     * on the PA6 IR-CUT power rail via PWR_IRCUT_NAME. cameraProcess waits for
     * the rail to stabilize and issues one deterministic falling edge (LOW =
     * night) as the boot default. Standard boards leave PF12 untouched and
     * PA6 powered off. */
    if (board_is_ir() == AICAM_TRUE) {
        GPIO_InitTypeDef gpio = {0};
        __HAL_RCC_GPIOF_CLK_ENABLE();
        HAL_GPIO_WritePin(IR_CUT_A_GPIO_Port, IR_CUT_A_Pin, GPIO_PIN_SET);
        gpio.Pin = IR_CUT_A_Pin;
        gpio.Mode = GPIO_MODE_OUTPUT_PP;
        gpio.Pull = GPIO_NOPULL;
        gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
        HAL_GPIO_Init(IR_CUT_A_GPIO_Port, &gpio);
        camera->ircut_pwr_handle = pwr_manager_get_handle(PWR_IRCUT_NAME);
        pwr_manager_acquire(camera->ircut_pwr_handle);
        s_ircut_state = 0U; /* day — matches the HIGH level */
    } else {
        camera->ircut_pwr_handle = 0;
        s_ircut_state = 0xFFU; /* not available on this board */
    }

    camera->pipe1_param.width = PIPE1_DEFAULT_WIDTH;
    camera->pipe1_param.height = PIPE1_DEFAULT_HEIGHT;
    camera->pipe1_param.format = PIPE1_DEFAULT_FORMAT;
    camera->pipe1_param.bpp = PIPE1_DEFAULT_BPP;
    camera->pipe1_param.fps = CAMERA_FPS;
    camera->pipe1_param.buffer_nb = CAPTURE_BUFFER_NB;

    camera->pipe2_param.width = PIPE2_DEFAULT_WIDTH;
    camera->pipe2_param.height = PIPE2_DEFAULT_HEIGHT;
    camera->pipe2_param.format = PIPE2_DEFAULT_FORMAT;
    camera->pipe2_param.bpp = PIPE2_DEFAULT_BPP;
    camera->pipe2_param.fps = CAMERA_FPS;
    camera->pipe2_param.buffer_nb = NN_BUFFER_NB;


    camera->mtx_id = osMutexNew(NULL);
    camera->current_frame_id = 0;
    camera->startup_skip_frames = CAMERA_DEFAULT_STARTUP_SKIP_FRAMES;
    camera->sem_init = osSemaphoreNew(1, 0, NULL);
    camera->sem_isp = osSemaphoreNew(1, 0, NULL);
    camera->sem_pipe1 = osSemaphoreNew(1, 0, NULL);
    camera->sem_pipe2 = osSemaphoreNew(1, 0, NULL);
    camera->state.camera_state = CAMERA_STOP;
    camera->state.pipe1_state = PIPE_STOP;
    camera->state.pipe2_state = PIPE_STOP;

    camera->device_ctrl_pipe = CAMERA_CTRL_PIPE1_BIT | CAMERA_CTRL_PIPE2_BIT;
    camera->camera_processId = osThreadNew(cameraProcess, camera, &cameraTask_attributes);
    return 0;
}

static int camera_deinit(void *priv)
{
    camera_t *camera = (camera_t *)priv;

    if (camera->is_init == false) {
        return AICAM_OK;
    }
    CMW_CAMERA_DeInit();
    camera->is_init = false;
    osDelay(CAMERA_DEINIT_DELAY_MS);
    if (camera->camera_processId != NULL) {
        osThreadTerminate(camera->camera_processId);
        camera->camera_processId = NULL;
    }


    if (camera->ircut_pwr_handle != 0) {
        /* Drive PF12 LOW before removing PA6 power to avoid back-powering
         * the IR-CUT driver through the IO clamp diode. */
        HAL_GPIO_WritePin(IR_CUT_A_GPIO_Port, IR_CUT_A_Pin, GPIO_PIN_RESET);
        pwr_manager_release(camera->ircut_pwr_handle);
        camera->ircut_pwr_handle = 0;
        s_ircut_state = 0xFFU;
    }

    if (camera->pwr_handle != 0) {
        pwr_manager_release(camera->pwr_handle);
        camera->pwr_handle = 0;
    }

    if (camera->sem_init != NULL) {
        osSemaphoreRelease(camera->sem_init);
        osSemaphoreDelete(camera->sem_init);
        camera->sem_init = NULL;
    }

    if (camera->sem_isp != NULL) {
        osSemaphoreRelease(camera->sem_isp);
        osSemaphoreDelete(camera->sem_isp);
        camera->sem_isp = NULL;
    }

    if (camera->sem_pipe1 != NULL) {
        osSemaphoreDelete(camera->sem_pipe1);
        camera->sem_pipe1 = NULL;
    }

    if (camera->sem_pipe2 != NULL) {
        osSemaphoreDelete(camera->sem_pipe2);
        camera->sem_pipe2 = NULL;
    }

    if (camera->mtx_id != NULL) {
        osMutexDelete(camera->mtx_id);
        camera->mtx_id = NULL;
    }
    if (camera->pipe1_snap_buf) {
        hal_mem_free(camera->pipe1_snap_buf);
        camera->pipe1_snap_buf = NULL;
    }
    camera->pipe1_ondemand = false;
    camera->pipe1_snap_active = false;
    camera->pipe1_snap_done = false;
    if (camera->pipe1_buffer) {
        pipe_buffer_release(camera->pipe1_buffer, &camera->pipe1_param, &camera->pipe1_dq);
        hal_mem_free(camera->pipe1_buffer);
        camera->pipe1_buffer = NULL;
    }
    if (camera->pipe2_buffer) {
        pipe_buffer_release(camera->pipe2_buffer, &camera->pipe2_param, &camera->pipe2_dq);
        hal_mem_free(camera->pipe2_buffer);
        camera->pipe2_buffer = NULL;
    }

    return 0;
}

#if ENABLE_DEBUG_CLI
/* ==================== Camera Diagnostic (CLI: camdiag) ==================== */
static int s_diag_last_frame_id = -1;

static void camera_diag_dump_pipe(uint32_t pipe)
{
    const char *name = (pipe == 1) ? "pipe1" : "pipe2";
    pipe_buffer_t *bufs = (pipe == 1) ? g_camera.pipe1_buffer : g_camera.pipe2_buffer;
    pipe_params_t *param = (pipe == 1) ? &g_camera.pipe1_param : &g_camera.pipe2_param;
    camera_dq_t *dq = (pipe == 1) ? &g_camera.pipe1_dq : &g_camera.pipe2_dq;
    PIPE_STATE_E st = (pipe == 1) ? g_camera.state.pipe1_state : g_camera.state.pipe2_state;
    const char *st_str = (st == PIPE_START) ? "START" : (st == PIPE_SUSPEND) ? "SUSPEND" : "STOP";

    printf("  %s: state=%s %dx%d bpp=%d fps=%d buf_nb=%d\r\n",
           name, st_str, param->width, param->height, param->bpp, param->fps, param->buffer_nb);
    printf("    ready_queue=%d idle_sem=%s\r\n",
           (dq->ready_queue) ? (int)osMessageQueueGetCount(dq->ready_queue) : -1,
           (dq->idle_sem) ? "exists" : "NULL");
    if (bufs != NULL) {
        for (int i = 0; i < param->buffer_nb; i++) {
            const char *bstate = (bufs[i].state == BUFFER_IDLE) ? "IDLE" :
                                 (bufs[i].state == BUFFER_PROCESSING) ? "PROCESSING" :
                                 (bufs[i].state == BUFFER_READY) ? "READY" :
                                 (bufs[i].state == BUFFER_IN_USE) ? "IN_USE" : "?";
            printf("    buf[%d] addr=0x%08lx state=%s frame=%lu owner=%u/%u ret=%u\r\n",
                   i, (unsigned long)bufs[i].data, bstate,
                   (unsigned long)bufs[i].frame_id, bufs[i].owner_count,
                   CAMERA_BUF_MAX_OWNERS, bufs[i].return_count);
        }
    } else {
        printf("    buffer=NULL\r\n");
    }
}

static int camera_diag_cmd(int argc, char *argv[])
{
    (void)argc; (void)argv;

    int delta = (s_diag_last_frame_id >= 0) ?
                (g_camera.current_frame_id - s_diag_last_frame_id) : 0;

    printf("\r\n=== Camera Diag ===\r\n");
    printf("state: camera=%s pipe1=%s pipe2=%s\r\n",
           (g_camera.state.camera_state == CAMERA_START) ? "START" : "STOP",
           (g_camera.state.pipe1_state == PIPE_START) ? "START" : "STOP",
           (g_camera.state.pipe2_state == PIPE_START) ? "START" : "STOP");
    printf("current_frame_id=%d (delta=%d since last diag; >0 = frame IRQ alive)\r\n",
           g_camera.current_frame_id, delta);
    printf("ondemand=%d snap_buf=%p vsync: p1=%lu p2=%lu\r\n",
           (int)g_camera.pipe1_ondemand, g_camera.pipe1_snap_buf,
           (unsigned long)g_camera.pipe1_vsync_count, (unsigned long)g_camera.pipe2_vsync_count);
    {
        uint8_t luma = 0;
        uint32_t sfid = 0, exp = 0, gain = 0;
        (void)camera_stats_get_luma(&luma, &sfid);
        camera_ae_get_last(&exp, &gain);
        printf("ISP AE: luma=%u stats_fid=%lu exp=%luus gain=%lumdb\r\n",
               (unsigned)luma, (unsigned long)sfid, (unsigned long)exp, (unsigned long)gain);
    }
    printf("skip_frame_counter=%d/%d\r\n",
           g_camera.skip_frame_counter, g_camera.startup_skip_frames);
    s_diag_last_frame_id = g_camera.current_frame_id;

    DCMIPP_HandleTypeDef *hdcmipp = CMW_CAMERA_GetDCMIPPHandle();
    if (hdcmipp != NULL) {
        printf("DCMIPP flags: pipe1_ovr=%d pipe2_ovr=%d axi_err=%d irq_nvic=%d errcode=0x%08lx\r\n",
               __HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_OVR) ? 1 : 0,
               __HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_PIPE2_OVR) ? 1 : 0,
               __HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_AXI_TRANSFER_ERROR) ? 1 : 0,
               NVIC_GetEnableIRQ(DCMIPP_IRQn) ? 1 : 0,
               (unsigned long)hdcmipp->ErrorCode);
        printf("DCMIPP IT enable: p1_vsync=%d p1_frame=%d p2_vsync=%d p2_frame=%d\r\n",
               __HAL_DCMIPP_GET_IT_SOURCE(hdcmipp, DCMIPP_IT_PIPE1_VSYNC) ? 1 : 0,
               __HAL_DCMIPP_GET_IT_SOURCE(hdcmipp, DCMIPP_IT_PIPE1_FRAME) ? 1 : 0,
               __HAL_DCMIPP_GET_IT_SOURCE(hdcmipp, DCMIPP_IT_PIPE2_VSYNC) ? 1 : 0,
               __HAL_DCMIPP_GET_IT_SOURCE(hdcmipp, DCMIPP_IT_PIPE2_FRAME) ? 1 : 0);
        printf("DCMIPP VSYNC flag: p1=%d p2=%d\r\n",
               __HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_PIPE1_VSYNC) ? 1 : 0,
               __HAL_DCMIPP_GET_FLAG(hdcmipp, DCMIPP_FLAG_PIPE2_VSYNC) ? 1 : 0);
    }
    printf("pipe err: count=%lu last_pipe=%lu ovr1=%lu ovr2=%lu axi=%lu frame=%lu\r\n",
           (unsigned long)s_camera_pipe_err.count, (unsigned long)s_camera_pipe_err.pipe,
           (unsigned long)s_camera_pipe_err.pipe1_ovr, (unsigned long)s_camera_pipe_err.pipe2_ovr,
           (unsigned long)s_camera_pipe_err.axi_err, (unsigned long)s_camera_pipe_err.frame_id);

    camera_diag_dump_pipe(1);
    camera_diag_dump_pipe(2);
    return 0;
}

static void camera_cmd_register(void)
{
    static debug_cmd_reg_t camera_cmd_table[] = {
        {"camdiag", "camera pipe/buffer/frame diagnostics", camera_diag_cmd},
    };
    debug_cmdline_register(camera_cmd_table, sizeof(camera_cmd_table) / sizeof(camera_cmd_table[0]));
}
#endif /* ENABLE_DEBUG_CLI */

int camera_register(void)
{
    static dev_ops_t camera_ops ={
        .init = camera_init, 
        .deinit = camera_deinit, 
        .start = camera_start,
        .stop = camera_stop,
        .ioctl = camera_ioctl
    };

    if(g_camera.is_init == true){
        return AICAM_OK;
    }
    int ret;
    device_t *dev = hal_mem_alloc_fast(sizeof(device_t));
    g_camera.dev = dev;
    strcpy(dev->name, CAMERA_DEVICE_NAME);
    dev->type = DEV_TYPE_VIDEO;
    dev->ops = &camera_ops;
    dev->priv_data = &g_camera;

    ret = device_register(g_camera.dev);
    if(ret != 0){
        hal_mem_free(g_camera.dev);
        g_camera.dev = NULL;
        return AICAM_ERROR;
    }
    /* Defer command registration to driver_cmd_register_all (runs after debug is ready). */
#if ENABLE_DEBUG_CLI
    driver_cmd_register_callback("camera", camera_cmd_register);
#endif
    return AICAM_OK;
}

int camera_unregister(void)
{
    if (g_camera.dev) {
        device_unregister(g_camera.dev);
        hal_mem_free(g_camera.dev);
        g_camera.dev = NULL;
    }
    return AICAM_OK;
}

/* This function is used to deinit the camera but not unregister */
int camera_deinit_but_not_unregister(void)
{
    return camera_deinit(&g_camera);
}

void camera_free_unshared_buffer(uint8_t *buffer)
{
    if(buffer == NULL){
        return;
    }
    hal_mem_free(buffer);
}

ISP_HandleTypeDef* camera_get_isp_handle(void)
{
    if (g_camera.is_init == false || (g_camera.state.pipe2_state != PIPE_START && g_camera.state.pipe1_state != PIPE_START)) {
        LOG_DRV_ERROR("ISP not initialized or pipe not started \r\n");
        return NULL;
    }
    return CMW_CAMERA_GetISPHandle();
}
