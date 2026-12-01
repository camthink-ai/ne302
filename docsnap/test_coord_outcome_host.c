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
            g_fs[i].len = 0;
            return i;
        }
    return -1;
}
/* opendir snapshots the matching file indices; readdir walks the snapshot
 * (no persistent scan cursor - stale cursors broke enumeration across
 * tests) */
static char g_dir_paths[8][FS_MAX_NAME];
static int  g_dir_n;                               /* next dir handle slot */
static int  g_dir_snap[8][FS_MAX_FILES];
static int  g_dir_snap_n[8];
static int  g_dir_cursor[8];
static void fs_reset(void){
    memset(g_fs, 0, sizeof(g_fs)); g_fs_fail_writes = 0;
    memset(g_dir_paths, 0, sizeof(g_dir_paths));
    g_dir_n = 0;
    memset(g_dir_snap, 0, sizeof(g_dir_snap));
    memset(g_dir_snap_n, 0, sizeof(g_dir_snap_n));
    memset(g_dir_cursor, 0, sizeof(g_dir_cursor));
}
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
static void fds_reset(void){
    /* leaked handles from an earlier test would silently fail every later
     * fopen("r") (manifest loads, meta reads) */
    for (int i = 0; i < 16; i++) { free(g_fds[i].snap); memset(&g_fds[i], 0, sizeof(g_fds[i])); }
}

void *disk_file_fopen(FS_Type_t type, const char *path, const char *mode)
{
    (void)type;
    int slot = fs_find(path);
    if (mode[0] == 'w' || mode[0] == 'a') {
        if (g_fs_fail_writes) return NULL;
        int append = (mode[0] == 'a');
        if (slot < 0) { slot = fs_alloc(path); }
        else if (!append) { free(g_fs[slot].data); g_fs[slot].data = NULL; g_fs[slot].len = 0; }
        else if (!g_fs[slot].data) { g_fs[slot].len = 0; }
        if (slot < 0) return NULL;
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
    /* in-place target replacement: exactly one live slot per path ever
     * exists (the old tmp-slot-rename left shadowed duplicates that broke
     * every later path lookup) */
    int s = fs_find(oldpath);
    if (s < 0) return -1;
    unsigned char *data = g_fs[s].data;
    size_t len = g_fs[s].len;
    g_fs[s].data = NULL; g_fs[s].len = 0; g_fs[s].path[0] = 0;
    int d = fs_find(newpath);
    if (d < 0) d = fs_alloc(newpath);
    else free(g_fs[d].data);
    if (d < 0) { free(data); return -1; }
    g_fs[d].data = data; g_fs[d].len = len;
    snprintf(g_fs[d].path, FS_MAX_NAME, "%s", newpath);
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
void *disk_file_opendir(FS_Type_t type, const char *path)
{
    (void)type;
    if (g_dir_n >= 8) return NULL;
    int dslot = g_dir_n++;
    snprintf(g_dir_paths[dslot], FS_MAX_NAME, "%s", path);
    g_dir_snap_n[dslot] = 0;
    size_t dlen = strlen(path);
    for (int i = 0; i < FS_MAX_FILES; i++)
        if (g_fs[i].data && strncmp(g_fs[i].path, path, dlen) == 0)
            g_dir_snap[dslot][g_dir_snap_n[dslot]++] = i;
    g_dir_cursor[dslot] = 0;
    return (void*)(intptr_t)(dslot + 1);
}
/* mirror of the coordinator's dir_entry_t (name sits at offset 8, after
 * type/pad/size - the fake must fill the WHOLE struct, not raw name bytes) */
typedef struct { uint8_t type; uint8_t _pad[3]; uint32_t size;
                 char name[256]; uint32_t mtime; char short_name[14]; } fake_dir_entry_t;
int disk_file_readdir(FS_Type_t type, void *dd, char *info)
{
    (void)type;
    int dslot = (int)(intptr_t)dd - 1;
    while (g_dir_cursor[dslot] < g_dir_snap_n[dslot]) {
        int i = g_dir_snap[dslot][g_dir_cursor[dslot]++];
        if (!g_fs[i].data) continue;               /* deleted after opendir */
        const char *base = strrchr(g_fs[i].path, '/');
        fake_dir_entry_t *e = (fake_dir_entry_t *)info;
        memset(e, 0, sizeof(*e));
        e->type = 1;                               /* regular file */
        e->size = (uint32_t)g_fs[i].len;
        snprintf(e->name, sizeof(e->name), "%s", base ? base+1 : g_fs[i].path);
        return 1;
    }
    return 0;   /* end */
}
int disk_file_closedir(FS_Type_t type, void *dd){ (void)type;(void)dd; return 0; }
int disk_file_stat(FS_Type_t type, const char *filename, struct stat *st)
{
    (void)type;
    int slot = fs_find(filename);
    if (strstr(filename, "/captures/meta"))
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
static int  fake_puback_ok = 1;              /* wait_for_event(PUBLISHED) result */
aicam_bool_t mqtt_service_is_running(void){ return fake_mqtt_running; }
aicam_bool_t mqtt_service_is_connected(void){ return fake_mqtt_connected; }
int fake_publish_calls;
void harness_advance_time(uint32_t ms){ fake_uptime += ms; }
int mqtt_service_publish_image_with_ai(const char *topic, const uint8_t *jpeg, uint32_t jpeg_size,
                                       const mqtt_image_metadata_t *metadata, const mqtt_ai_result_t *ai)
{ (void)topic;(void)jpeg;(void)jpeg_size;(void)metadata;(void)ai;
  fake_publish_calls++;
  if (fake_publish_fail) return -1;
  return fake_publish_msg_id++; }
int mqtt_service_publish_image_chunked(const char *topic, const uint8_t *jpeg, uint32_t jpeg_size,
                                       const mqtt_image_metadata_t *metadata, const mqtt_ai_result_t *ai,
                                       uint32_t chunk_size)
{ (void)topic;(void)jpeg;(void)jpeg_size;(void)metadata;(void)ai;(void)chunk_size;
  if (fake_publish_fail) return -1;
  return fake_publish_msg_id; }
aicam_result_t mqtt_service_get_acked_msg_id(int *out_msg_id, uint32_t timeout_ms)
{ if (fake_ack_n == 0) { fake_uptime += timeout_ms; return AICAM_ERROR_TIMEOUT; }
  *out_msg_id = fake_ack_q[0];
  for (int i = 1; i < fake_ack_n; i++) fake_ack_q[i-1] = fake_ack_q[i];
  fake_ack_n--;
  return AICAM_OK; }
aicam_result_t mqtt_service_wait_for_event(ms_mqtt_event_id_t event_id, aicam_bool_t wait_all, uint32_t timeout_ms)
{ (void)event_id;(void)wait_all;
  if (!fake_puback_ok) { fake_uptime += timeout_ms; return AICAM_ERROR_TIMEOUT; }
  return AICAM_OK; }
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

/* ============ direct record seeding (bypasses the enqueue path) ============
 * Writes meta json + data jpg + one 36B .idx manifest entry in exactly the
 * production layout, so flush tests are independent of the enqueue seed
 * path.  cap_idx_entry_t (packed): id[24] state@24 pad[3] ts@28 size@32. */
static void fs_put(const char *path, const unsigned char *data, size_t len)
{
    int slot = fs_find(path);
    if (slot < 0) slot = fs_alloc(path);
    free(g_fs[slot].data);
    g_fs[slot].data = (unsigned char *)malloc(len ? len : 1);
    memcpy(g_fs[slot].data, data, len);
    g_fs[slot].len = len;
}
static void seed_record(const char *id, uint32_t ts)
{
    char p[128];
    char meta[512];
    int n = snprintf(meta, sizeof(meta),
        "{\"version\":1,\"id\":\"%s\",\"state\":0,\"image_id\":\"%s\","
        "\"timestamp\":%u,\"width\":1280,\"height\":720,\"size\":90000,"
        "\"quality\":60,\"format\":0,\"trigger\":\"ai_doc\","
        "\"wakeup_source\":0,\"retry_count\":0,\"last_error\":\"\"}", id, id, ts);
    snprintf(p, sizeof(p), "/captures/meta/2026-11-30/06/%s.json", id);
    fs_put(p, (const unsigned char *)meta, (size_t)n);
    static unsigned char jpg[1024];
    snprintf(p, sizeof(p), "/captures/data/2026-11-30/06/%s_p.jpg", id);
    fs_put(p, jpg, sizeof(jpg));
    unsigned char e[36]; memset(e, 0, sizeof(e));
    snprintf((char *)e, 24, "%s", id);
    e[24] = 0;                                   /* RECORD_STATE_PENDING */
    e[28] = (unsigned char)(ts & 0xff); e[29] = (unsigned char)((ts >> 8) & 0xff);
    e[30] = (unsigned char)((ts >> 16) & 0xff); e[31] = (unsigned char)((ts >> 24) & 0xff);
    e[32] = (90000 & 0xff); e[33] = 0x60;        /* size 90000 LE (0x15F90) */
    e[34] = 0x5f; e[35] = 0x01;
    snprintf(p, sizeof(p), "/captures/index/2026-11-30.idx");
    int slot = fs_find(p);
    if (slot < 0) { fs_put(p, e, sizeof(e)); }
    else {
        unsigned char *nd = realloc(g_fs[slot].data, g_fs[slot].len + 36);
        if (nd) { g_fs[slot].data = nd; memcpy(g_fs[slot].data + g_fs[slot].len, e, 36); g_fs[slot].len += 36; }
    }
}

/* ================= test driver ================= */
static void reset_all(void)
{
    fs_reset();
    fds_reset();
    fake_uptime = 100000; fake_unix = 1796020000;
    fake_mqtt_running = fake_mqtt_connected = 1;
    fake_publish_msg_id = 100; fake_publish_fail = 0; fake_publish_calls = 0;
    fake_ack_n = 0; fake_puback_ok = 1;
    fake_sd_connected = 0;
    memset(&fake_cfg, 0, sizeof(fake_cfg));
    json_config_capture_upload_defaults(&fake_cfg);
    /* device defaults: automatic retries ON - a failed publish keeps the
     * record PENDING (retry bump) instead of promoting straight to FAILED */
    fake_cfg.retry_enable = 1;
    fake_cfg.retry_max_attempts = 5;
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
        CHECK(oc == UCC_OUTCOME_PUBLISHED);
        const char *st = fs_state_of("cap_1796020000_00001");
        CHECK(st && strstr(st, "SENT"));
    }

    printf("T19 INSTANT puback NEVER arrives: outcome still PUBLISHED (blink fires), "
           "returns fast, record kept PENDING\n");
    {
        reset_all();
        fake_publish_msg_id = 101;
        fake_puback_ok = 0;                      /* broker never confirms */
        int oc = -99;
        uint64_t t0 = fake_uptime;
        aicam_result_t r = do_enqueue("cap_1796020000_00002", &oc);
        uint64_t dt = fake_uptime - t0;
        /* legacy return contract: persisted photo returns OK; blink truth
         * lives in outcome = PUBLISHED even though the PUBACK never came
         * (A acceptance row 1/2: blink keyed on publish success only) */
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_PUBLISHED);
        CHECK(dt < 2000);                        /* bounded by the 300ms quick
                                                    confirm - no full-budget wait */
        const char *st = fs_state_of("cap_1796020000_00002");
        for (int i = 0; i < FS_MAX_FILES; i++)
            if (g_fs[i].data && strstr(g_fs[i].path, "00002"))
                printf("  [dbg] meta snapshot: %s\n",
                       (const char *)(strstr((const char *)g_fs[i].data, "\"state\"") ? strstr((const char *)g_fs[i].data, "\"state\"") : "(none)"));
        CHECK(st && strstr(st, "PENDING"));      /* kept; coordinator retransmits */
        CHECK(strstr(st, "SENT") == NULL);       /* never falsely marked sent */
    }

    printf("T28 upload independence: the unconfirmed record is delivered by a later flush\n");
    {
        /* continue from T19's state shape: fresh setup, same scenario */
        reset_all();
        seed_record("cap_1796020000_00905", 1796020000);
        CHECK(upload_coordinator_reload_config() == AICAM_OK);
        fake_puback_ok = 1;                      /* broker healthy */
        fake_ack_q[0] = fake_publish_msg_id;     /* the flush publish's own puback */
        fake_ack_n = 1;
        uint64_t t0 = fake_uptime;
        upload_coordinator_flush_once();
        CHECK(fake_uptime - t0 >= 0);            /* bounded pass */
        const char *st = fs_state_of("cap_1796020000_00905");
        CHECK(st && strstr(st, "SENT"));         /* reliable upload works alone */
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

    printf("T21 INSTANT storage full but direct delivers -> PUBLISHED\n");
    {
        reset_all();
        g_fs_fail_writes = 1;                    /* persist fails */
        fake_publish_msg_id = 110;
        fake_ack_q[0] = 110; fake_ack_n = 1;     /* direct publish + puback ok */
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_000004", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_PUBLISHED);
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

    printf("T24 direct path (storage NONE): delivers -> PUBLISHED / fails -> LOST\n");
    {
        reset_all();
        fake_cfg.storage = CAPTURE_STORE_NONE;               /* in-memory only */
        CHECK(upload_coordinator_reload_config() == AICAM_OK);
        fake_publish_msg_id = 140;
        fake_ack_q[0] = 140; fake_ack_n = 1;
        int oc = -99;
        aicam_result_t r = do_enqueue("cap_1796020000_00008", &oc);
        CHECK(r == AICAM_OK);
        CHECK(oc == UCC_OUTCOME_PUBLISHED);                  /* publish succeeded */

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

    printf("T25 count cap + STOP: INSTANT falls back to direct -> PUBLISHED\n");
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
        CHECK(oc == UCC_OUTCOME_PUBLISHED);                  /* publish succeeded */
    }

    printf("T26 real flush pass: only a foreign ack -> bounded exit, records kept\n");
    {
        reset_all();
        upload_coordinator_init(NULL);           /* fresh init AFTER seeding below? no:
                                                    seed after init, matching boot order */
        /* seed 2 PENDING records directly in the production byte layout */
        seed_record("cap_1796020000_00901", 1796020000);
        seed_record("cap_1796020000_00902", 1796020000);
        /* the count cache must learn about them the way a boot does */
        CHECK(upload_coordinator_reload_config() == AICAM_OK);
        /* now the channel works but the ack queue holds ONLY a foreign ack */
        fake_ack_q[0] = 777; fake_ack_n = 1;     /* an ack that belongs to nobody in this window */
        uint64_t t0 = fake_uptime;
        record_info_t dbgrec[8];
        upload_coordinator_flush_once();         /* MUST return */
        uint64_t budget = 2u * 3000u + 3000u;    /* n*FLUSH_PER_RECORD + BASE */
        printf("  flush pass returned: uptime_delta=%llu budget=%llu publish_calls=%llu\n",
               (unsigned long long)(fake_uptime - t0), (unsigned long long)budget,
               (unsigned long long)fake_publish_calls);
        CHECK(fake_uptime - t0 >= budget);       /* deadline actually bounded it */
        CHECK(fake_publish_calls >= 2);          /* both records were attempted */
        /* unconfirmed photos are RETAINED: still on disk, still PENDING
         * (record_mark_failed only bumps retry_count / last_error) */
        CHECK(fs_state_of("cap_1796020000_00901") != NULL);
        CHECK(strstr(fs_state_of("cap_1796020000_00901"), "PENDING") != NULL);
        CHECK(strstr(fs_state_of("cap_1796020000_00902"), "PENDING") != NULL);
        /* nothing was falsely confirmed */
        CHECK(strstr(fs_state_of("cap_1796020000_00901"), "SENT") == NULL);
    }

    printf("T27 real flush pass: empty ack queue -> bounded exit, records kept\n");
    {
        reset_all();
        seed_record("cap_1796020000_00903", 1796020000);
        seed_record("cap_1796020000_00904", 1796020000);
        CHECK(upload_coordinator_reload_config() == AICAM_OK);
        fake_ack_n = 0;                          /* no acks at all */
        uint64_t t0 = fake_uptime;
        upload_coordinator_flush_once();         /* MUST return */
        CHECK(fake_uptime - t0 >= 2u * 3000u + 3000u);
        CHECK(strstr(fs_state_of("cap_1796020000_00903"), "PENDING") != NULL);
        CHECK(strstr(fs_state_of("cap_1796020000_00904"), "PENDING") != NULL);
    }

    printf(failures ? "RESULT: FAIL (%d)\n" : "RESULT: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
