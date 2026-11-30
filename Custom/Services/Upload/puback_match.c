/**
 ******************************************************************************
 * @file    puback_match.c
 * @author  CamThink
 *
 * @brief   See puback_match.h.  Pure logic, no firmware dependencies.
 ******************************************************************************
 */
#include "puback_match.h"

int puback_match_keep(int msg_id, uint32_t timeout_ms,
                      uint64_t (*now_ms)(void),
                      int (*pop_ack)(int *mid, uint32_t wait_ms, void *ctx),
                      int (*requeue_ack)(int mid, void *ctx),
                      void *ctx)
{
    if (msg_id <= 0 || !now_ms || !pop_ack) {
        return 0;
    }

    uint64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        uint64_t now = now_ms();
        if (now >= deadline) {
            return 0;
        }
        uint64_t remain = deadline - now;
        uint32_t wait = (remain > (uint64_t)0xFFFFFFFFu) ? 0xFFFFFFFFu
                                                         : (uint32_t)remain;
        int mid = 0;
        if (!pop_ack(&mid, wait, ctx)) {
            return 0;   /* no puback within the budget */
        }
        if (mid == msg_id) {
            return 1;   /* THIS message confirmed by the broker */
        }
        /* mismatched id: not necessarily stale - it may belong to another
         * concurrent upload task.  Hand it back so its owner can still pop
         * it; only when no requeue hook exists do we drop (legacy callers).
         * It never confirms the current photo. */
        if (requeue_ack) {
            (void)requeue_ack(mid, ctx);
        }
    }
}

int puback_match_wait(int msg_id, uint32_t timeout_ms,
                      uint64_t (*now_ms)(void),
                      int (*pop_ack)(int *mid, uint32_t wait_ms, void *ctx),
                      void *ctx)
{
    return puback_match_keep(msg_id, timeout_ms, now_ms, pop_ack, NULL, ctx);
}
