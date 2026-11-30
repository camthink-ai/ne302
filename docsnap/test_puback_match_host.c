/*
 * Host unit tests for Custom/Services/Upload/puback_match.c (App 352).
 * A review directive: PUBACK must be matched to the current photo's message
 * id - wrong and delayed pubacks are covered here.
 *
 * Build:
 *   clang -I Custom/Services/Upload docsnap/test_puback_match_host.c \
 *         Custom/Services/Upload/puback_match.c -o /tmp/t17 && /tmp/t17
 */
#include <stdio.h>
#include <string.h>
#include "puback_match.h"

static int failures = 0;
#define CHECK(cond) do{ if(!(cond)){ printf("  FAIL %s:%d %s\n",__FILE__,__LINE__,#cond); failures++; } }while(0)

/* --- fake clock + scripted ack queue --- */
static uint64_t fake_now;
static uint64_t clock_advance;               /* ms added per now() call */
static uint64_t now_calls;

static uint64_t fnow(void)
{
    uint64_t t = fake_now;
    fake_now += clock_advance;
    now_calls++;
    return t;
}

#define QCAP 16
static int  q[QCAP];
static int  qn;                              /* scripted pubacks, FIFO */
static int  pops;

static int fpop(int *mid, uint32_t wait_ms, void *ctx)
{
    (void)wait_ms; (void)ctx;
    pops++;
    if (qn == 0) {
        return 0;                            /* queue empty -> timeout */
    }
    *mid = q[0];
    for (int i = 1; i < qn; i++) q[i-1] = q[i];
    qn--;
    return 1;
}

static void qreset(uint64_t now, uint64_t adv)
{
    fake_now = now; clock_advance = adv; now_calls = 0;
    qn = 0; pops = 0;
}

/* requeue hook for the keep-variant tests (App 353/354) */
static int rq_log[8], rq_n;
static int frequeue(int mid, void *ctx) { (void)ctx; rq_log[rq_n++ & 7] = mid; return 1; }
static int  rq_fail_mode;                     /* when set, requeue always fails */
static int  rq_attempts;
static int  frequeue_fail(int mid, void *ctx) { (void)mid; (void)ctx; rq_attempts++; return 0; }
/* counting sleep: records every backoff call (App 354 P0-03) */
static int  sleep_calls;
static uint32_t sleep_last_ms;
static void fsleep(uint32_t ms, void *ctx) { (void)ctx; sleep_calls++; sleep_last_ms = ms; }

int main(void)
{
    printf("T17a exact puback matches immediately\n");
    {
        qreset(1000, 0);
        q[0] = 42; qn = 1;
        CHECK(puback_match_wait(42, 5000, fnow, fpop, NULL) == 1);
        CHECK(pops == 1);
    }

    printf("T17b wrong (stale) puback does not confirm; right one does\n");
    {
        qreset(1000, 0);
        q[0] = 7; q[1] = 8; q[2] = 42; qn = 3;   /* two stale, then ours */
        CHECK(puback_match_wait(42, 5000, fnow, fpop, NULL) == 1);
        CHECK(pops == 3);                        /* stale ones dropped, not counted */
    }

    printf("T17c delayed puback beyond budget = timeout (record stays pending)\n");
    {
        qreset(1000, 0);
        q[0] = 42; qn = 1;
        fake_now = 1000;
        /* budget 1000ms, clock stands still: deadline reached before any pop */
        clock_advance = 2000;                    /* each now() jumps past budget */
        CHECK(puback_match_wait(42, 1000, fnow, fpop, NULL) == 0);
        CHECK(pops == 0);                        /* never even popped */
    }

    printf("T17d empty queue = timeout\n");
    {
        qreset(1000, 1);
        CHECK(puback_match_wait(9, 1000, fnow, fpop, NULL) == 0);
    }

    printf("T17e invalid args rejected\n");
    {
        qreset(1000, 0);
        CHECK(puback_match_wait(0, 1000, fnow, fpop, NULL) == 0);
        CHECK(puback_match_wait(-3, 1000, fnow, fpop, NULL) == 0);
        CHECK(puback_match_wait(5, 1000, NULL, fpop, NULL) == 0);
        CHECK(puback_match_wait(5, 1000, fnow, NULL, NULL) == 0);
    }

    /* --- keep variants (App 353: mismatches requeued, not dropped) --- */
    printf("T17f keep: mismatched id is handed back, own id still confirms\n");
    {
        qreset(1000, 0); rq_n = 0; sleep_calls = 0;
        q[0] = 7; q[1] = 42; qn = 2;
        CHECK(puback_match_keep(42, 5000, fnow, fpop, frequeue, fsleep, NULL) == 1);
        CHECK(rq_n == 1 && rq_log[0] == 7);      /* 7 requeued for its owner */
        CHECK(sleep_calls == 1);                 /* App 354: rescan backoff ran */
        CHECK(sleep_last_ms == 20);              /* ...with the bounded slice */
    }

    printf("T17g keep: requeue-then-repop scenario, multiple mismatches all kept\n");
    {
        qreset(1000, 0); rq_n = 0; sleep_calls = 0;
        q[0] = 3; q[1] = 4; q[2] = 42; qn = 3;
        CHECK(puback_match_keep(42, 5000, fnow, fpop, frequeue, fsleep, NULL) == 1);
        CHECK(rq_n == 2 && rq_log[0] == 3 && rq_log[1] == 4);
        CHECK(sleep_calls == 2);                 /* backoff after each requeue */
    }

    printf("T17h keep: timeout still returns 0 even with requeue hook\n");
    {
        qreset(1000, 0); rq_n = 0;
        q[0] = 9; qn = 1;
        CHECK(puback_match_keep(42, 1000, fnow, fpop, frequeue, fsleep, NULL) == 0);
        CHECK(rq_n == 1 && rq_log[0] == 9);      /* 9 was kept before the timeout */
    }

    printf("T17i keep: no sleep hook is legal (legacy single-scanner)\n");
    {
        qreset(1000, 0); rq_n = 0;
        q[0] = 5; q[1] = 42; qn = 2;
        CHECK(puback_match_keep(42, 5000, fnow, fpop, frequeue, NULL, NULL) == 1);
        CHECK(rq_n == 1 && rq_log[0] == 5);
    }

    printf("T17j keep: failing requeue is retried a bounded number of times\n");
    {
        qreset(1000, 0); rq_attempts = 0; sleep_calls = 0;
        rq_fail_mode = 1;
        q[0] = 9; qn = 1;
        /* mid 9 pops once, requeue fails 3x (with backoff), 9 is gone ->
         * next pop times out: bounded, never spins forever */
        CHECK(puback_match_keep(42, 1000, fnow, fpop, frequeue_fail, fsleep, NULL) == 0);
        CHECK(rq_attempts == 3);                 /* PUBACK_REQUEUE_RETRIES */
        CHECK(sleep_calls >= 2);                 /* backoff between the retries */
        rq_fail_mode = 0;
    }

    printf(failures ? "RESULT: FAIL (%d)\n" : "RESULT: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
