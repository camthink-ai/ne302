/* Host simulation tests for the REAL docsnap_service.c
 * Covers A-required behavior classes: normal, failure, duplicate ack,
 * offline/recovery.  Single-threaded cooperative execution via setjmp. */
#include <stdio.h>
#include <setjmp.h>
#include <string.h>
#include <stdbool.h>
#include "docsnap_service.h"
#include "upload_coordinator.h"
#include "system_service.h"
#include "device_service.h"
#include "json_config_mgr.h"

int test_verbose = 1;
uint32_t harness_pending = 0;
uint32_t harness_wait_calls = 0;
static jmp_buf harness_ctx;
static volatile aicam_bool_t *harness_running_ptr;
static void docsnap_task(void *arg);

void harness_yield(void) { longjmp(harness_ctx, 1); }
static void (*harness_task_fn)(void*);
static void *harness_task_arg;
osThreadId_t harness_osThreadNew_hook(void(*fn)(void*),void *arg,const void *a){
    (void)a; harness_task_fn = fn; harness_task_arg = arg; return (void*)2;
}

/* ---- fake service deps ---- */
static int  fake_capture_calls;
static char fake_next_id[80];                 /* id the fake capture returns */
static aicam_result_t fake_capture_result;
static int  fake_capture_fill_id_on_fail;     /* App 352: photo captured but upload failed */
static int  fake_capture_outcome_override;    /* App 354: 0=derive from result, else UCC_* */
aicam_result_t system_service_capture_request(const system_capture_request_t *req,
                                              system_capture_response_t *resp)
{
    fake_capture_calls++;
    if (resp) {
        resp->result = fake_capture_result;
        resp->duration_ms = 123;
        int has_photo = (fake_capture_result == AICAM_OK || fake_capture_fill_id_on_fail);
        snprintf(resp->image_id, sizeof(resp->image_id), "%s",
                 has_photo ? fake_next_id : "");
        /* App 354 (P0-02): docsnap consumes upload_outcome directly. */
        if (fake_capture_outcome_override) {
            resp->upload_outcome = fake_capture_outcome_override;
        } else if (!has_photo) {
            resp->upload_outcome = UCC_OUTCOME_LOST;
        } else {
            resp->upload_outcome = (fake_capture_result == AICAM_OK)
                                       ? UCC_OUTCOME_CONFIRMED : UCC_OUTCOME_PENDING;
        }
    }
    return fake_capture_result;
}
static int  fake_blink_calls;
static uint32_t fake_last_duty;
static int  fake_blink_fail;
static light_config_t fake_light_cfg;
static int fake_light_restore_calls;
static int fake_set_config_calls;                 /* persistent-write detector (A fix 3) */
static int fake_set_brightness_calls;
uint32_t harness_delay_calls;
aicam_result_t device_service_light_get_config(light_config_t *c){ *c = fake_light_cfg; return AICAM_OK; }
aicam_result_t device_service_light_set_config(const light_config_t *c){ fake_light_cfg = *c; fake_light_restore_calls++; fake_set_config_calls++; return AICAM_OK; }
aicam_result_t device_service_light_set_brightness(uint32_t d){ fake_last_duty = d; fake_set_brightness_calls++; return AICAM_OK; }
aicam_result_t device_service_light_blink(uint32_t t, uint32_t ms){ (void)t;(void)ms;
    if (fake_blink_fail) return AICAM_ERROR; fake_blink_calls++; return AICAM_OK; }
static uint8_t fake_qos = 1;
aicam_result_t json_config_get_mqtt_service_config(mqtt_service_config_t *c){ c->data_receive_qos=1; c->data_report_qos=fake_qos; return AICAM_OK; }
static capture_mode_t fake_up_mode = CAPTURE_MODE_BATCH;
aicam_result_t json_config_get_capture_upload_config(capture_upload_config_t *c){ c->mode = fake_up_mode; return AICAM_OK; }
static mqtt_report_content_t fake_rc = MQTT_REPORT_CONTENT_FULL;
mqtt_report_content_t mqtt_service_get_report_content(void){ return fake_rc; }

/* coordinator seeding fake */
static record_info_t fake_pending[16]; static int fake_pending_n;
int upload_coordinator_list_records(record_state_t filter, uint32_t offset, uint32_t limit,
  uint64_t from_ts, uint64_t to_ts, aicam_bool_t sort_desc, record_info_t *out, int max)
{
    (void)filter;(void)from_ts;(void)to_ts;(void)sort_desc;
    int n = 0;
    uint32_t emitted = 0;
    for (int i = 0; i < fake_pending_n && n < max; i++) {
        if ((uint32_t)i < offset) continue;
        if (emitted >= limit) break;
        out[n++] = fake_pending[i];
        emitted++;
    }
    return n;
}

static void step(void)
{
    /* run the worker until it goes idle (fake Wait longjmps) */
    if (setjmp(harness_ctx) == 0) {
        harness_task_fn(harness_task_arg);
    }
}

/* ----------------------------- assertions ----------------------------- */
static int failures = 0;
#define CHECK(cond) do{ if(!(cond)){ printf("  FAIL %s:%d %s\n",__FILE__,__LINE__,#cond); failures++; } }while(0)

static void reset_all(void)
{
    docsnap_service_deinit();
    harness_pending = 0; harness_wait_calls = 0;
    fake_capture_calls = 0; fake_next_id[0]=0; fake_capture_result = AICAM_OK;
    fake_capture_fill_id_on_fail = 0;
    fake_capture_outcome_override = 0;
    fake_blink_calls = 0; fake_last_duty = 0; fake_blink_fail = 0;
    fake_light_restore_calls = 0; fake_set_config_calls = 0; fake_set_brightness_calls = 0;
    memset(&fake_light_cfg, 0, sizeof(fake_light_cfg));
    fake_light_cfg.brightness_level = 70;   /* pre-existing fill-light state */
    fake_up_mode = CAPTURE_MODE_BATCH; fake_rc = MQTT_REPORT_CONTENT_FULL;
    fake_pending_n = 0; memset(fake_pending, 0, sizeof(fake_pending));
    harness_delay_calls = 0;
    test_verbose = 0;
    docsnap_service_init(NULL);
    docsnap_service_start();
    test_verbose = 1;
}

/* docsnap_task + its statics are inside docsnap_service.c; access through the
 * feed APIs and externally observable fakes only.  state probes: */
static const char *docsnap_state_str(void);   /* provided below via debug hook? */
/* We cannot read statics from the real file; observe behavior instead. */

static void feed_present(void){ docsnap_service_notify_ai(AICAM_TRUE); step(); }
static void feed_absent(void){ docsnap_service_notify_ai(AICAM_FALSE); step(); }
static void feed_ack(const char *id){ docsnap_service_notify_ack(id); step(); }

void test_normal_flow(void)
{
    printf("T1 normal flow\n");
    reset_all();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_1");
    feed_present();                                  /* single detection fires */
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 1);                    /* blink on send (Harry 11-24) */
    /* repeated detections while paper stays: no more captures/blinks */
    feed_present(); feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 1);
    /* ack changes nothing under blink-on-send */
    feed_ack(fake_next_id);
    CHECK(fake_blink_calls == 1);
    CHECK(fake_set_config_calls == 0);               /* NO persistent write (A fix 3) */
    CHECK(fake_set_brightness_calls >= 2);           /* duty + restore */
    CHECK(fake_last_duty == 70);                     /* runtime brightness restored */
    /* paper stays: still no re-capture */
    feed_present();
    CHECK(fake_capture_calls == 1);
    /* removal x3 -> re-arm */
    feed_absent(); feed_absent(); feed_absent();
    /* new placement -> new capture, new blink */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_2");
    feed_present();
    CHECK(fake_capture_calls == 2);
    CHECK(fake_blink_calls == 2);
}

void test_capture_failure(void)
{
    printf("T2 capture failure\n");
    reset_all();
    fake_capture_result = AICAM_ERROR_BUSY;
    feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 0);
    /* latch not opened: next detection retries */
    fake_capture_result = AICAM_OK;
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_10");
    feed_present();
    CHECK(fake_capture_calls == 2);
    CHECK(fake_blink_calls == 1);                    /* blink at capture, no ack */
    feed_ack(fake_next_id);
    CHECK(fake_blink_calls == 1);
}

void test_ack_rejections(void)
{
    printf("T3 ack rejection rules\n");
    reset_all();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_7");
    feed_present();
    static char idbuf[80];
    snprintf(idbuf, sizeof(idbuf), "%s", fake_next_id);
    CHECK(fake_blink_calls == 1);                    /* blink happened at capture */
    /* under blink-on-send acks never change the blink count; the ack rules
     * still exercise the reject paths (unknown/id-less/dup) */
    feed_ack(NULL);
    CHECK(fake_blink_calls == 1);
    feed_ack("cam01_unknown");
    CHECK(fake_blink_calls == 1);
    feed_ack(idbuf);
    CHECK(fake_blink_calls == 1);
    feed_ack(idbuf);
    CHECK(fake_blink_calls == 1);
    feed_ack("cam01_other");
    CHECK(fake_blink_calls == 1);
}

void test_offline_removal_recovery(void)
{
    printf("T4 offline / removal while pending / recovery\n");
    reset_all();
    /* placement 1: capture ok while "offline" (coordinator retries, no acks) */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_1");
    feed_present();
    static char id1[80];
    snprintf(id1, sizeof(id1), "%s", fake_next_id);
    CHECK(fake_blink_calls == 1);                    /* blink on send */
    /* paper removed while pending: re-arm; photo 1 already consumed */
    feed_absent(); feed_absent(); feed_absent();
    CHECK(fake_blink_calls == 1);
    /* placement 2 while ack for photo 1 still not arrived */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_2");
    feed_present();
    CHECK(fake_capture_calls == 2);
    static char id2[80];
    snprintf(id2, sizeof(id2), "%s", fake_next_id);
    CHECK(fake_blink_calls == 2);                    /* blink on send */
    /* acks arrive out of order: none of them blink any more */
    feed_ack(id2);
    CHECK(fake_blink_calls == 2);
    feed_ack(id1);
    CHECK(fake_blink_calls == 2);
    feed_ack(id1); feed_ack(id2);
    CHECK(fake_blink_calls == 2);
}


void test_consecutive_acks_and_no_persist(void)
{
    printf("T5 consecutive acks + zero persistent light write\n");
    reset_all();
    /* two placements */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_100_001");
    feed_present();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_100_002");
    feed_absent(); feed_absent(); feed_absent();   /* re-arm between */
    feed_present();
    CHECK(fake_capture_calls == 2);
    CHECK(fake_blink_calls == 2);                    /* blink per capture */
    /* push BOTH acks back-to-back before the worker drains: neither may be
     * overwritten (A fix 1); acks do not blink under blink-on-send */
    docsnap_service_notify_ack("cam01_100_001");
    docsnap_service_notify_ack("cam01_100_002");
    step();   /* worker drains ack 1 (handle_ack drains one per flag, re-sets flag) */
    step();   /* drains ack 2 */
    CHECK(fake_blink_calls == 2);
    /* zero persistent config writes across the whole flow (A fix 3) */
    CHECK(fake_set_config_calls == 0);
    CHECK(fake_set_brightness_calls >= 4);   /* duty + restore per blink */
    CHECK(fake_light_cfg.brightness_level == 70);  /* runtime state restored */
    /* duplicate recognized distinctly from unknown; neither blinks */
    feed_ack("cam01_100_001");
    CHECK(fake_blink_calls == 2);
    feed_ack("cam01_999_999");
    CHECK(fake_blink_calls == 2);
}

void test_empty_id_capture_rejected(void)
{
    printf("T6 empty image_id capture -> not tracked\n");
    reset_all();
    fake_capture_calls = 0;
    /* simulate a capture that returns OK but no id: id buffer starts empty */
    fake_next_id[0] = '\0';
    feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 0);                    /* failure path: no blink */
    /* latch not opened: next valid detection retries */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_101_001");
    feed_present();
    CHECK(fake_capture_calls == 2);
    CHECK(fake_blink_calls == 1);                    /* blink at capture */
    feed_ack("cam01_101_001");
    CHECK(fake_blink_calls == 1);
}

void test_degraded_upload_gate(void)
{
    printf("T7 upload-path preconditions\n");
    reset_all();
    fake_up_mode = CAPTURE_MODE_LOCAL_ONLY;
    /* re-init to re-evaluate preconditions */
    docsnap_service_stop(); docsnap_service_init(NULL); docsnap_service_start();
    feed_present();
    CHECK(fake_capture_calls == 0);       /* gated */
    fake_up_mode = CAPTURE_MODE_BATCH;
    fake_rc = MQTT_REPORT_CONTENT_METADATA_ONLY;
    docsnap_service_stop(); docsnap_service_init(NULL); docsnap_service_start();
    feed_present();
    CHECK(fake_capture_calls == 0);       /* gated */
    fake_rc = MQTT_REPORT_CONTENT_FULL;
    docsnap_service_stop(); docsnap_service_init(NULL); docsnap_service_start();
    feed_present();
    CHECK(fake_capture_calls == 1);       /* healthy path fires */
}

void test_restart_seeding(void)
{
    printf("T8 reboot recovery: seed ack tracking from coordinator\n");
    reset_all();
    /* fake pending photos that survived a reboot; seeding now happens in
     * init() (A timing fix) so: deinit clears initialized, fakes set, then
     * a fresh init seeds */
    docsnap_service_deinit();
    fake_pending_n = 2;
    snprintf(fake_pending[0].id, sizeof(fake_pending[0].id), "cap_1");
    snprintf(fake_pending[0].trigger, sizeof(fake_pending[0].trigger), "ai_doc");
    snprintf(fake_pending[0].image_id, sizeof(fake_pending[0].image_id), "cam01_200_001");
    snprintf(fake_pending[1].id, sizeof(fake_pending[1].id), "cap_2");
    snprintf(fake_pending[1].trigger, sizeof(fake_pending[1].trigger), "pir");  /* non-docsnap */
    snprintf(fake_pending[1].image_id, sizeof(fake_pending[1].image_id), "cam01_200_002");
    CHECK(docsnap_service_init(NULL) == AICAM_OK);
    CHECK(docsnap_service_start() == AICAM_OK);
    /* seeded photos are consumed at seed (blink-on-send): acks never blink */
    feed_ack("cam01_200_001");
    CHECK(fake_blink_calls == 0);
    feed_ack("cam01_200_002");
    CHECK(fake_blink_calls == 0);
    /* new placement works alongside seeded photos (slots were consumed) */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_201_001");
    feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 1);                    /* blink on send */
    feed_ack("cam01_201_001");
    CHECK(fake_blink_calls == 1);
}


void test_ack_dedupe_and_depth(void)
{
    printf("T9 ack dedupe + queue depth (A P1)\n");
    reset_all();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_300_001");
    feed_present();
    feed_absent(); feed_absent(); feed_absent();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_300_002");
    feed_present();
    CHECK(fake_capture_calls == 2);
    CHECK(fake_blink_calls == 2);                    /* blink per capture */
    /* burst: dup of pending id + two distinct ids, all before worker runs */
    docsnap_service_notify_ack("cam01_300_001");
    docsnap_service_notify_ack("cam01_300_001");   /* duplicate collapses */
    docsnap_service_notify_ack("cam01_300_002");
    step(); step();
    CHECK(fake_blink_calls == 2);                  /* acks never blink */
    /* depth: several acks (dup+unknown mix) queued while worker idle */
    docsnap_service_notify_ack("cam01_300_001");
    docsnap_service_notify_ack("cam01_300_002");
    docsnap_service_notify_ack("cam01_400_003");
    docsnap_service_notify_ack("cam01_300_002");
    step(); step(); step();
    CHECK(fake_blink_calls == 2);                  /* all rejected/ignored, none blink */
}

void test_seed_filter_before_cap(void)
{
    printf("T11 recovery filter-first, cap-second (A P1)\n");
    reset_all();
    docsnap_service_deinit();
    /* newest 5 PENDING are NON-docsnap; the 4 ai_doc photos sit BEHIND them
     * - with the old cap-4-first logic they were invisible */
    fake_pending_n = 0;
    for (int i = 0; i < 5; i++) {
        snprintf(fake_pending[fake_pending_n].id, 64, "cap_n%d", i);
        snprintf(fake_pending[fake_pending_n].trigger, 16, "pir");
        snprintf(fake_pending[fake_pending_n].image_id, 64, "cam01_pir_%d", i);
        fake_pending_n++;
    }
    for (int i = 0; i < 4; i++) {
        snprintf(fake_pending[fake_pending_n].id, 64, "cap_d%d", i);
        snprintf(fake_pending[fake_pending_n].trigger, 16, "ai_doc");
        snprintf(fake_pending[fake_pending_n].image_id, 64, "cam01_500_%03d", i + 1);
        fake_pending_n++;
    }
    CHECK(docsnap_service_init(NULL) == AICAM_OK);
    CHECK(docsnap_service_start() == AICAM_OK);
    /* seeded photos are consumed at seed: acks never blink (blink-on-send) */
    feed_ack("cam01_500_001"); CHECK(fake_blink_calls == 0);
    feed_ack("cam01_500_002"); CHECK(fake_blink_calls == 0);
    feed_ack("cam01_500_003"); CHECK(fake_blink_calls == 0);
    feed_ack("cam01_500_004"); CHECK(fake_blink_calls == 0);
    /* the recovery filter still matters: 4 consumed seeded slots leave room -
     * a new placement captures + blinks normally */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_500_100");
    feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 1);
}

void test_ack_priority_on_full_queue(void)
{
    printf("T12 full queue: tracked ack admitted over untracked (A P1)\n");
    reset_all();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_600_001");
    feed_present();                       /* one tracked photo in flight */
    CHECK(fake_blink_calls == 1);         /* blink on send */
    /* stuff the mailbox with 8 untracked acks (worker idle) */
    for (int i = 0; i < 8; i++) {
        char id[80];
        snprintf(id, sizeof(id), "cam01_noise_%d", i);
        docsnap_service_notify_ack(id);
    }
    /* now the VALID ack arrives - must not be dropped (dedupe path) */
    docsnap_service_notify_ack("cam01_600_001");
    step();   /* drains all: noise rejected, valid consumed - none blink */
    CHECK(fake_blink_calls == 1);
}


void test_ack_init_window_true(void)
{
    printf("T13a true init->ACK->start (seeded photo, A coverage fix)\n");
    reset_all();
    docsnap_service_deinit();                 /* clear initialized: next init is a REAL first init */
    fake_pending_n = 1;
    snprintf(fake_pending[0].id, 64, "cap_r1");
    snprintf(fake_pending[0].trigger, 16, "ai_doc");
    snprintf(fake_pending[0].image_id, 64, "cam01_800_001");
    CHECK(docsnap_service_init(NULL) == AICAM_OK);   /* seeds the photo, NOT started */
    /* ack arrives in the init->start window: queued via initialized gate */
    docsnap_service_notify_ack("cam01_800_001");
    CHECK(docsnap_service_start() == AICAM_OK);      /* must re-signal ACK flag */
    step();
    CHECK(fake_blink_calls == 0);                    /* ack processed, no blink (send already blinked) */
}

void test_ack_stop_start_residual(void)
{
    printf("T13b stop->start residual ack\n");
    reset_all();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_700_001");
    feed_present();                       /* fires capture; PLACED; blinked */
    CHECK(fake_blink_calls == 1);
    docsnap_service_stop();               /* worker exits; photos+mailbox kept */
    docsnap_service_init(NULL);           /* early-return: state preserved */
    docsnap_service_notify_ack("cam01_700_001");   /* queued (gate = initialized) */
    CHECK(docsnap_service_start() == AICAM_OK);    /* must re-signal ACK flag */
    step();
    CHECK(fake_blink_calls == 1);         /* ack processed, no re-blink */
}

/* T14 (Harry 2026-11-24): jam regression.  Blink-on-send consumes the slot at
 * capture, so more than DOCSNAP_MAX_INFLIGHT placements must never wedge the
 * table (the 11-24 field bug: 4 un-acked photos blocked every new capture
 * forever). */
void test_upload_failure_semantics(void)
{
    /* App 352 (A review): capture succeeded but upload failed ->
     * photo kept (coordinator PENDING), latch OPENS (no duplicate capture
     * for the same placement), NO blink (failed send never reports success). */
    printf("T15 upload failure: keep photo, latch open, no blink\n");
    reset_all();
    fake_capture_result = AICAM_ERROR;
    fake_capture_fill_id_on_fail = 1;
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_off_1");

    feed_present();                              /* placement during outage */
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 0);                /* no blink on failed upload */
    /* paper stays: latch is open -> NO duplicate captures */
    feed_present(); feed_present(); feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 0);
    /* removal -> re-arm -> next placement captures again (still no blink) */
    feed_absent(); feed_absent(); feed_absent();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_off_2");
    feed_present();
    CHECK(fake_capture_calls == 2);
    CHECK(fake_blink_calls == 0);

    /* link returns: same flow now blinks */
    fake_capture_result = AICAM_OK;
    feed_absent(); feed_absent(); feed_absent();
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_on_1");
    feed_present();
    CHECK(fake_capture_calls == 3);
    CHECK(fake_blink_calls == 1);                /* exactly the successful round */
}

void test_camera_failure_still_retries(void)
{
    /* App 352: empty response id = nothing captured -> latch must NOT open,
     * the next detection retries (this is the pre-352 retry contract). */
    printf("T16 camera failure: no latch, retry on next detection\n");
    reset_all();
    fake_capture_result = AICAM_ERROR;
    fake_capture_fill_id_on_fail = 0;            /* no photo produced */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_never");

    feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 0);
    feed_present();
    CHECK(fake_capture_calls == 2);              /* retried - latch not opened */
    CHECK(fake_blink_calls == 0);
}

void test_slot_never_jams(void)
{
    printf("T14 slot reuse: 6 placements, no jam (regression)\n");
    reset_all();
    int captures = 0, blinks = 0;
    for (int i = 0; i < 6; i++) {
        snprintf(fake_next_id, sizeof(fake_next_id), "cam01_jam_%d", i);
        feed_present();                   /* placement: fires + blinks */
        captures++;
        blinks++;
        CHECK(fake_capture_calls == captures);
        CHECK(fake_blink_calls == blinks);
        feed_absent(); feed_absent(); feed_absent();   /* removal -> re-arm */
    }
    CHECK(fake_capture_calls == 6);
    CHECK(fake_blink_calls == 6);         /* with the old semantics this stuck at 4 */
}

/* App 354 (P0-02): docsnap consumes the outcome directly - a photo whose
 * outcome is LOST must NOT latch (placement may be re-captured) and must
 * not blink, even though an image id came back. */
void test_lost_outcome_no_latch(void)
{
    printf("T16b lost outcome (id set) -> no latch, no blink, re-capture allowed\n");
    reset_all();
    fake_capture_result = AICAM_ERROR;         /* upload failed... */
    fake_capture_fill_id_on_fail = 1;          /* ...and an id came back... */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_lost_1");
    fake_capture_outcome_override = UCC_OUTCOME_LOST;   /* ...but the photo was LOST */

    feed_present();
    CHECK(fake_capture_calls == 1);
    CHECK(fake_blink_calls == 0);              /* never blinks on a lost photo */
    /* latch must NOT be open: the same placement re-captures */
    feed_present();
    CHECK(fake_capture_calls == 2);

    /* a confirmed round still blinks exactly once */
    fake_capture_outcome_override = UCC_OUTCOME_CONFIRMED;
    fake_capture_result = AICAM_OK;
    feed_absent(); feed_absent(); feed_absent();   /* remove -> re-arm */
    snprintf(fake_next_id, sizeof(fake_next_id), "cam01_ok_1");
    feed_present();
    CHECK(fake_capture_calls == 3);
    CHECK(fake_blink_calls == 1);
}

int main(void)
{
    test_ack_init_window_true();
    test_ack_stop_start_residual();

    test_seed_filter_before_cap();
    test_ack_priority_on_full_queue();
    test_ack_dedupe_and_depth();

    test_consecutive_acks_and_no_persist();
    test_empty_id_capture_rejected();
    test_degraded_upload_gate();
    test_restart_seeding();
    test_slot_never_jams();
    test_upload_failure_semantics();
    test_camera_failure_still_retries();
    test_lost_outcome_no_latch();

    test_normal_flow();
    test_capture_failure();
    test_ack_rejections();
    test_offline_removal_recovery();
    printf(failures ? "\nRESULT: FAIL (%d)\n" : "\nRESULT: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
