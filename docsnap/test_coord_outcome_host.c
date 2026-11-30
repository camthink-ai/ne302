/*
 * Host test driving the REAL upload_coordinator through its actual business
 * chain (persist -> upload_one_record -> publish -> PUBACK match), stubbing
 * only the I/O edges (filesystem, mqtt broker, clock).  A review 2026-11-30:
 * the three docsnap outcomes must be distinguishable through this chain:
 *
 *   LOST      capture/storage failed, nothing survived -> docsnap: no latch,
 *             no blink (system_service clears the image id)
 *   PENDING   photo persisted, upload unconfirmed -> latch, NO blink,
 *             coordinator retransmits later
 *   CONFIRMED photo persisted AND its own message id puback-matched ->
 *             latch + blink
 *
 * Build (from repo root):
 *   clang -I docsnap/host_stubs_coord -I Custom/Common/Inc -I Custom/Hal \
 *         -I Custom/Core/Data -I Custom/Core/System -I Custom/Services/Upload \
 *         -I Custom/Common/Lib/cJSON \
 *         docsnap/test_coord_outcome_host.c \
 *         Custom/Services/Upload/upload_coordinator.c \
 *         Custom/Services/Upload/puback_match.c \
 *         Custom/Common/Lib/cJSON/cJSON.c -o /tmp/t_coord && /tmp/t_coord
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "upload_coordinator.h"
#include "storage.h"
#include "puback_match.h"
#include "sd_file.h"
#include "wake_scheduler.h"

static int failures = 0;
#define CHECK(cond) do{ if(!(cond)){ printf("  FAIL %s:%d %s\n",__FILE__,__LINE__,#cond); failures++; } }while(0)
int test_verbose = 1;
/* required by the copied cmsis_os2 stub (task hook stays inert: INSTANT does
 * its upload synchronously inside enqueue, the coordinator task never runs) */
uint32_t harness_pending;
uint32_t harness_delay_calls;
void harness_osThreadNew_hook(void(*fn)(void*), void *arg)
{ (void)fn; (void)arg; }

/* ================= fakes: sd card + wake scheduler =================
 * Storage present so records persist; wake scheduler reports no events. */
int  sd_is_detected(void){ return 1; }
int  sd_is_media_open(void){ return 1; }
uint32_t sd_media_generation(void){ return 1; }
int  sd_wait_ready_for_open(uint32_t timeout_ms){ (void)timeout_ms; return 1; }
int  sd_get_disk_info(sd_disk_info_t *info){ memset(info,0,sizeof(*info)); return 1; }
int  storage_is_lfs_mounted(void){ return 1; }
int  wake_scheduler_due_events(uint64_t now, uint64_t from, uint64_t to,
                               wake_event_t *out, int max)
{ (void)now; (void)from; (void)to; (void)out; (void)max; return 0; }
aicam_result_t wake_scheduler_invalidate(void){ return AICAM_OK; }
aicam_result_t wake_scheduler_next_event(uint64_t now, uint32_t duty, wake_event_t *out)
{ (void)now; (void)duty; (void)out; return AICAM_ERROR; }

/* ================= fakes: clock ================= */
static uint64_t fake_uptime;
static uint64_t fake_unix;
uint64_t rtc_get_uptime_ms(void){ return fake_uptime; }
uint64_t rtc_get_timeStamp(void){ return fake_unix; }

/* ================= fakes: buffer_mgr ================= */
void *buffer_calloc(size_t n, size_t size){ return calloc(n, size); }
void  buffer_free(void *p){ free(p); }

/* ================= fakes: in-memory filesystem (disk_file_*) =================
 * Minimal write/read/rename/remove/stat/dir emulation sufficient for
 * persist_record / parse_meta_file / move_record / upload_one_record. */
#define FS_MAX_FILES 256
#define FS_MAX_NAME  256
static struct { char path[FS_MAX_NAME]; unsigned char *data; size_t len; } g_fs[FS_MAX_FILES];
static int g_fs_fail_writes;                 /* persist-failure injection */

static int fs_find(const char *path)
{
    for (int i = 0; i < FS_MAX_FILES; i++)
        if (g_fs[i].data && strcmp(g_fs[i].path, path) == 0) return i;
    return -1;
}
static int fs_alloc(const char *path)
{
    for (int i = 0; i < FS_MAX_FILES; i++)
        if (!g_fs[i].data) {
            snprintf(g_fs[i].path, FS_MAX_NAME, "%s", path);
            return i;
        }
    return -1;
}
static void fs_reset(void){ memset(g_fs, 0, sizeof(g_fs)); g_fs_fail_writes = 0; }
static const char *fs_state_of(const char *id_fragment)
{
    /* locate meta json containing id_fragment; "state" is stored as the
     * record_state_t number (0=PENDING 1=SENT) - return its textual name */
    static char buf[4096];
    for (int i = 0; i < FS_MAX_FILES; i++) {
        if (g_fs[i].data && strstr(g_fs[i].path, "/meta/") && strstr(g_fs[i].path, id_fragment)) {
            size_t n = g_fs[i].len < sizeof(buf)-1 ? g_fs[i].len : sizeof(buf)-1;
            memcpy(buf, g_fs[i].data, n); buf[n] = 0;
            const char *s = strstr(buf, "\"state\"");
            if (!s) continue;
            const char *colon = strchr(s, ':');
            if (!colon) continue;
            int v = atoi(colon + 1);
            if (getenv("FS_DBG")) fprintf(stderr, "[DBG] meta=%s raw=%.*s\n", g_fs[i].path, (int)(g_fs[i].len > 200 ? 200 : g_fs[i].len), g_fs[i].data);
            static char name[16];
            snprintf(name, sizeof(name), "%s",
                     v == 0 ? "PENDING" : v == 1 ? "SENT" : "OTHER");
            return name;
        }
    }
    return NULL;
}

/* FILE emulation: fd indexes g_fs entry (bit0 set = opened-for-read snapshot) */
typedef struct { int slot; size_t pos; unsigned char *snap; size_t snap_len; } fake_fd_t;
static fake_fd_t g_fds[16];

void *disk_file_fopen(FS_Type_t type, const char *path, const char *mode)
{
    (void)type;
    int slot = fs_find(path);
    if (mode[0] == 'w' || mode[0] == 'a') {
        if (g_fs_fail_writes) return NULL;
        if (slot < 0) slot = fs_alloc(path);
        if (slot < 0) return NULL;
        free(g_fs[slot].data); g_fs[slot].data = NULL; g_fs[slot].len = 0;
        for (int i = 0; i < 16; i++) if (!g_fds[i].slot) { g_fds[i].slot = slot+1; g_fds[i].pos = 0; g_fds[i].snap=NULL; return &g_fds[i]; }
        return NULL;
    }
    if (slot < 0) return NULL;
    for (int i = 0; i < 16; i++) if (!g_fds[i].slot) {
        g_fds[i].slot = -(slot+1);
        g_fds[i].snap_len = g_fs[slot].len;
        g_fds[i].snap = malloc(g_fds[i].snap_len ? g_fds[i].snap_len : 1);
        memcpy(g_fds[i].snap, g_fs[slot].data, g_fds[i].snap_len);
        g_fds[i].pos = 0;
        return &g_fds[i];
    }
    return NULL;
}
int disk_file_fclose(FS_Type_t type, void *fd)
{
    (void)type;
    fake_fd_t *f = fd; if (!f) return -1;
    if (f->slot > 0) { /* write mode: commit snapshot-less (data already in place) */ }
    free(f->snap);
    f->slot = 0; f->snap = NULL;
    return 0;
}
int disk_file_fwrite(FS_Type_t type, void *fd, const void *buf, size_t size)
{
    (void)type;
    fake_fd_t *f = fd; if (!f || f->slot <= 0) return -1;
    int slot = f->slot - 1;
    unsigned char *nd = realloc(g_fs[slot].data, g_fs[slot].len + size);
    if (!nd) return -1;
    g_fs[slot].data = nd;
    memcpy(g_fs[slot].data + g_fs[slot].len, buf, size);
    g_fs[slot].len += size;
    return (int)size;
}
int disk_file_fread(FS_Type_t type, void *fd, void *buf, size_t size)
{
    (void)type;
    fake_fd_t *f = fd; if (!f || f->slot >= 0) return -1;
    int slot = (-f->slot) - 1;
    size_t avail = f->snap_len > f->pos ? f->snap_len - f->pos : 0;
    size_t n = size < avail ? size : avail;
    memcpy(buf, f->snap + f->pos, n);
    f->pos += n;
    return (int)n;
}
int disk_file_remove(FS_Type_t type, const char *path)
{
    (void)type;
    int slot = fs_find(path);
    if (slot < 0) return -1;
    free(g_fs[slot].data); g_fs[slot].data = NULL; g_fs[slot].len = 0; g_fs[slot].path[0]=0;
    return 0;
}
int disk_file_rename(FS_Type_t type, const char *oldpath, const char *newpath)
{
    (void)type;
    int s = fs_find(oldpath);
    if (s < 0) return -1;
    int d = fs_find(newpath);
    if (d >= 0) { free(g_fs[d].data); }
    snprintf(g_fs[s].path, FS_MAX_NAME, "%s", newpath);
    return 0;
}
int disk_file_fflush(FS_Type_t type, void *fd){ (void)type;(void)fd; return 0; }
long disk_file_ftell(FS_Type_t type, void *fd){ (void)type; fake_fd_t *f=fd; return f?(long)f->pos:-1; }
int disk_file_fseek(FS_Type_t type, void *fd, long offset, int whence)
{
    (void)type;
    fake_fd_t *f = fd; if (!f) return -1;
    if (whence == SEEK_SET) f->pos = offset;
    else if (whence == SEEK_CUR) f->pos += offset;
    else f->pos = f->snap_len;
    return 0;
}
static char g_dir_paths[8][FS_MAX_NAME]; static int g_dir_n;
void *disk_file_opendir(FS_Type_t type, const char *path)
{
    (void)type;
    if (g_dir_n >= 8) return NULL;
    snprintf(g_dir_paths[g_dir_n], FS_MAX_NAME, "%s", path);
    return (void*)(intptr_t)(++g_dir_n);   /* dir handle = slot number */
}
static int dir_scan_pos[8];
int disk_file_readdir(FS_Type_t type, void *dd, char *info)
{
    (void)type;
    int slot = (int)(intptr_t)dd - 1;
    const char *dir = g_dir_paths[slot];
    for (; dir_scan_pos[slot] < FS_MAX_FILES; dir_scan_pos[slot]++) {
        int i = dir_scan_pos[slot];
        if (g_fs[i].data && strncmp(g_fs[i].path, dir, strlen(dir)) == 0) {
            const char *base = strrchr(g_fs[i].path, '/');
            snprintf(info, 256, "%s", base ? base+1 : g_fs[i].path);
            dir_scan_pos[slot]++;
            return 1;
        }
    }
    return 0;   /* end */
}
int disk_file_closedir(FS_Type_t type, void *dd){ (void)type;(void)dd; return 0; }
int disk_file_stat(FS_Type_t type, const char *filename, struct stat *st)
{
    (void)type;
    int slot = fs_find(filename);
    if (slot < 0) return -1;
    st->st_size = (long)g_fs[slot].len;
    return 0;
}
int disk_file_mkdir(FS_Type_t type, const char *path){ (void)type;(void)path; return 0; }
/* littlefs direct calls observed in the coordinator */
uint64_t lfs_fs_size(void){ return g_fs_fail_writes ? (1ull<<40) : 1024; }
int lfs_mkdir(void){ return 0; }

/* ================= fakes: storage ================= */
static int fake_sd_connected = 0;
aicam_bool_t device_service_storage_is_sd_connected(void){ return fake_sd_connected; }
aicam_result_t storage_get_disk_info(storage_disk_info_t *info)
{
    info->free_KBytes = g_fs_fail_writes ? 0 : (1ull<<20);
    info->total_KBytes = 1ull<<21;
    return AICAM_OK;
}
uint64_t storage_free_bytes(void){ return g_fs_fail_writes ? 0 : (1ull<<30); }
void  storage_track(const char *op, const char *path){ (void)op;(void)path; }
int   storage_target(void){ return 0; }
int storage_nvs_read(int type, const char *key, void *data, size_t len){ (void)type;(void)key;(void)data;(void)len; return -1; }
int storage_nvs_write(int type, const char *key, const void *data, size_t len){ (void)type;(void)key;(void)data;(void)len; return 0; }

/* ================= fakes: service/webhook/device/wake ================= */
uint32_t service_get_ready_flags(void){ return 0xFFFFFFFFu; }
aicam_result_t service_wait_for_ready(uint32_t flags, aicam_bool_t wait_all, uint32_t timeout_ms)
{ (void)flags;(void)wait_all;(void)timeout_ms; return AICAM_OK; }
aicam_bool_t webhook_service_is_enabled(void){ return 0; }
aicam_result_t webhook_service_push_capture(uint8_t *jpeg, uint32_t size,
                                            const void *meta, const void *ai){ (void)jpeg;(void)size;(void)meta;(void)ai; return AICAM_ERROR; }
aicam_result_t webhook_service_wait_pending(uint32_t timeout_ms){ (void)timeout_ms; return AICAM_ERROR; }
aicam_bool_t device_service_get_cached_info(void){ return 0; }
void device_service_get_info(void){ }

/* ================= fakes: mqtt broker edge ================= */
static aicam_bool_t fake_mqtt_running = 1, fake_mqtt_connected = 1;
static int  fake_publish_msg_id;             /* id the next publish returns */
static int  fake_publish_fail;               /* publish returns -1 when set */
static int  fake_ack_q[16]; static int fake_ack_n;
static int  fake_requeue_calls; static int fake_requeue_last;
aicam_bool_t mqtt_service_is_running(void){ return fake_mqtt_running; }
aicam_bool_t mqtt_service_is_connected(void){ return fake_mqtt_connected; }
int mqtt_service_publish_image_with_ai(const char *topic, const uint8_t *jpeg, uint32_t jpeg_size,
                                       const mqtt_image_metadata_t *metadata, const mqtt_ai_result_t *ai)
{ (void)topic;(void)jpeg;(void)jpeg_size;(void)metadata;(void)ai;
  if (fake_publish_fail) return -1;
  return fake_publish_msg_id; }
int mqtt_service_publish_image_chunked(const char *topic, const uint8_t *jpeg, uint32_t jpeg_size,
                                       const mqtt_image_metadata_t *metadata, const mqtt_ai_result_t *ai,
                                       uint32_t chunk_size)
{ (void)topic;(void)jpeg;(void)jpeg_size;(void)metadata;(void)ai;(void)chunk_size;
  if (fake_publish_fail) return -1;
  return fake_publish_msg_id; }
aicam_result_t mqtt_service_get_acked_msg_id(int *out_msg_id, uint32_t timeout_ms)
{ (void)timeout_ms;
  if (fake_ack_n == 0) return AICAM_ERROR_TIMEOUT;
  *out_msg_id = fake_ack_q[0];
  for (int i = 1; i < fake_ack_n; i++) fake_ack_q[i-1] = fake_ack_q[i];
  fake_ack_n--;
  return AICAM_OK; }
aicam_result_t mqtt_service_requeue_acked_msg_id(int mid)
{ fake_requeue_calls++; fake_requeue_last = mid;
  if (fake_ack_n < 16) fake_ack_q[fake_ack_n++] = mid;
  return AICAM_OK; }
aicam_result_t mqtt_service_wait_for_event(ms_mqtt_event_id_t event_id, aicam_bool_t wait_all, uint32_t timeout_ms)
{ (void)event_id;(void)wait_all;(void)timeout_ms; return AICAM_OK; }
mqtt_report_content_t mqtt_service_get_report_content(void){ return MQTT_REPORT_CONTENT_FULL; }
aicam_result_t mqtt_service_init_ai_result(mqtt_ai_result_t *out, const nn_result_t *nn,
                                           const char *name, const char *ver, uint32_t t)
{ (void)nn;(void)name;(void)ver;(void)t; if (out) out->is_valid = 0; return AICAM_OK; }

/* ================= fakes: json_config ================= */
static capture_upload_config_t fake_cfg;
void json_config_capture_upload_defaults(capture_upload_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = CAPTURE_MODE_INSTANT;
    cfg->storage = CAPTURE_STORE_FLASH;
    cfg->policy = STORAGE_POLICY_WRAP;
    cfg->upload_protocol = UPLOAD_PROTO_MQTT;
    cfg->batch_count = 10;
    cfg->keep_sent_hours = 0xFFFFFFFFu;
    cfg->max_pending_records = 200;
}
aicam_result_t json_config_get_capture_upload_config(capture_upload_config_t *config)
{ *config = fake_cfg; return AICAM_OK; }

/* ================= test driver ================= */
static void reset_all(void)
{
    fs_reset();
    fake_uptime = 100000; fake_unix = 1796020000;
    fake_mqtt_running = fake_mqtt_connected = 1;
    fake_publish_msg_id = 100; fake_publish_fail = 0;
    fake_ack_n = 0; fake_requeue_calls = 0; fake_requeue_last = 0;
    fake_sd_connected = 0;
    memset(&fake_cfg, 0, sizeof(fake_cfg));
    json_config_capture_upload_defaults(&fake_cfg);
    CHECK(upload_coordinator_init(NULL) == AICAM_OK);
}

static aicam_result_t do_enqueue(const char *id, int *outcome)
{
    mqtt_image_metadata_t m; memset(&m, 0, sizeof(m));
    snprintf(m.image_id, sizeof(m.image_id), "%s", id);
    m.timestamp = fake_unix; m.format = 0;
    m.width = 1280; m.height = 720; m.size = 90000; m.quality = 60;
    static uint8_t jpeg[1024];
    return upload_coordinator_enqueue_capture(jpeg, sizeof(jpeg), NULL, 0,
                                              NULL, NULL, &m,
                                              AICAM_CAPTURE_TRIGGER_AI_DOC,
                                              WAKEUP_SOURCE_NONE, outcome);
}

int main(void)
{
    printf("T18 INSTANT confirmed: publish ok + own-id puback -> CONFIRMED / AICAM_OK\n");
    {
        reset_all();
        fake_publish_msg_id = 100;
        fake_ack_q[0] = 100; fake_ack_n = 1;
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_00001", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_CONFIRMED);
        const char *st = fs_state_of("cap_1796020000_00001");
        CHECK(st && strstr(st, "SENT"));
    }

    printf("T19 INSTANT puback never arrives -> PENDING / non-OK (docsnap latches, no blink)\n");
    {
        reset_all();
        fake_publish_msg_id = 101;
        fake_ack_n = 0;                          /* no puback within budget */
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_00002", &oc);
        CHECK(r != AICAM_OK);
        CHECK(oc == UCC_OUTCOME_PENDING);
        const char *st = fs_state_of("cap_1796020000_00002");
        CHECK(st && strstr(st, "PENDING"));      /* photo kept for retransmit */
    }

    printf("T20 INSTANT persist fails and direct fails -> LOST (id invalidated)\n");
    {
        reset_all();
        g_fs_fail_writes = 1;                    /* persist + WRAP cleanup fail */
        fake_mqtt_connected = 0;                 /* direct fallback cannot deliver */
        fake_publish_fail = 1;
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_000003", &oc);
        CHECK(r != AICAM_OK);
        CHECK(oc == UCC_OUTCOME_LOST);
    }

    printf("T21 INSTANT storage full but direct delivers -> CONFIRMED\n");
    {
        reset_all();
        g_fs_fail_writes = 1;                    /* persist fails */
        fake_publish_msg_id = 110;
        fake_ack_q[0] = 110; fake_ack_n = 1;     /* direct publish confirmed */
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_000004", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_CONFIRMED);
    }

    printf("T22 stale puback of another message is requeued, never confirms ours\n");
    {
        reset_all();
        fake_publish_msg_id = 120;
        fake_ack_q[0] = 7; fake_ack_q[1] = 120; fake_ack_n = 2;   /* 7 belongs elsewhere */
        fake_requeue_calls = 0;
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_000005", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_CONFIRMED);
        CHECK(fake_requeue_calls == 1);          /* 7 handed back, not dropped */
        CHECK(fake_requeue_last == 7);
        /* 7 must still be poppable for its owner */
        int mid = 0;
        CHECK(mqtt_service_get_acked_msg_id(&mid, 0) == AICAM_OK && mid == 7);
        /* App 354 (P0-03): after the mismatch the scanner backed off instead
         * of immediately re-popping 7 (busy-loop regression guard) */
        CHECK(harness_delay_calls >= 1);
    }

    printf("T22b interleaved owners: foreign acks survive two consecutive confirms\n");
    {
        reset_all();
        /* two owners' acks interleaved: 31(foreign),130(ours),32(foreign);
         * our keep(130) must skip-and-keep both foreign ids, then later the
         * owner of 31/32 pops them - nothing dropped, nothing stolen. */
        fake_publish_msg_id = 130;
        fake_ack_q[0] = 31; fake_ack_q[1] = 130; fake_ack_q[2] = 32; fake_ack_n = 3;
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_00007", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_CONFIRMED);
        /* keep() stops at the first match: only 31 was skipped-and-kept;
         * 32 was never popped by us at all */
        CHECK(fake_requeue_calls == 1);
        CHECK(fake_requeue_last == 31);
        int mid = 0;
        CHECK(mqtt_service_get_acked_msg_id(&mid, 0) == AICAM_OK && mid == 32);
        CHECK(mqtt_service_get_acked_msg_id(&mid, 0) == AICAM_OK && mid == 31);
    }

    printf("T23 BATCH mode persists and reports PENDING (queued for later flush)\n");
    {
        reset_all();
        fake_cfg.mode = CAPTURE_MODE_BATCH;
        CHECK(upload_coordinator_reload_config() == AICAM_OK);   /* coordinator keeps its own cfg copy */
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_00006", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_PENDING);
        /* seq numbers shift as cases are added - find any persisted meta */
        const char *st = fs_state_of("cap_");
        CHECK(st && strstr(st, "PENDING"));      /* persisted for the batch flush */
    }

    printf("T24 direct path (storage NONE): delivers -> CONFIRMED / fails -> LOST\n");
    {
        reset_all();
        fake_cfg.storage = CAPTURE_STORE_NONE;               /* in-memory only */
        CHECK(upload_coordinator_reload_config() == AICAM_OK);
        fake_publish_msg_id = 140;
        fake_ack_q[0] = 140; fake_ack_n = 1;
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_00008", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_CONFIRMED);                  /* App 354 P0-01 */

        reset_all();
        fake_cfg.storage = CAPTURE_STORE_NONE;
        CHECK(upload_coordinator_reload_config() == AICAM_OK);
        fake_mqtt_running = fake_mqtt_connected = 0;
        fake_publish_fail = 1;
        oc = -99;
        r = do_enqueue("cap_1796020000_00009", &oc);
        CHECK(r != AICAM_OK);
        CHECK(oc == UCC_OUTCOME_LOST);                       /* not persisted, not delivered */
    }

    printf("T25 count cap + STOP: INSTANT falls back to direct -> CONFIRMED\n");
    {
        reset_all();
        fake_cfg.policy = 1;                                 /* STORAGE_POLICY_STOP */
        fake_cfg.flash_max_records = 16;                     /* = CAPUP_FLASH_RECORDS_MIN */
        CHECK(upload_coordinator_reload_config() == AICAM_OK);
        /* fill the flash to the cap: 16 PENDING records (publish fails -> kept) */
        fake_publish_fail = 1;
        for (int i = 0; i < 16; i++) {
            int o = -99;
            (void)do_enqueue("cap_fill", &o);
        }
        /* next capture hits the cap; INSTANT goes direct and is confirmed */
        fake_publish_fail = 0;
        fake_publish_msg_id = 150;
        fake_ack_q[0] = 150; fake_ack_n = 1;
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_00010", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_CONFIRMED);                  /* App 354 P0-01 */
    }

    printf(failures ? "RESULT: FAIL (%d)\n" : "RESULT: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
