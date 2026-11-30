/**
 ******************************************************************************
 * @file    puback_match.h
 * @author  CamThink
 *
 * @brief   Match an MQTT PUBACK to a specific published message id.
 *          A photo is "confirmed sent" only when the broker acks THAT
 *          message - not when any PUBACK arrives (stale pubacks of older
 *          publishes must not confirm a newer photo; A review 2026-11-30).
 *          Pure logic over injected callbacks: host-testable.
 *
 *          Fixture: App 4.3.1.352 QoS confirmation closure (A directive:
 *          "PUBACK 与当前照片消息 ID 匹配").
 ******************************************************************************
 */
#ifndef PUBACK_MATCH_H
#define PUBACK_MATCH_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Wait until the puback for @p msg_id is popped, or timeout.
 * @param msg_id   message id returned by the publish (must be > 0)
 * @param timeout_ms overall budget in ms
 * @param now_ms   monotonic uptime source (ms)
 * @param pop_ack  pops one acked message id, waiting up to wait_ms;
 *                 return 1 and fill *mid on success, 0 on wait timeout
 * @param ctx      opaque context passed through to pop_ack
 * @return 1 = matched, 0 = timed out (caller keeps the record pending)
 *
 * Popped ids that do not match are stale pubacks of older publishes and
 * are dropped (never counted as a confirmation for this message).
 */
int puback_match_wait(int msg_id, uint32_t timeout_ms,
                      uint64_t (*now_ms)(void),
                      int (*pop_ack)(int *mid, uint32_t wait_ms, void *ctx),
                      void *ctx);

/**
 * @brief Same contract, but mismatched ids are handed back via @p requeue_ack
 *        instead of being dropped (App 353, A review: the shared ack queue
 *        may carry a confirmation that belongs to ANOTHER concurrent upload
 *        task - it must stay available to its owner).
 *
 *        App 354 (A review P0-03/P0-04): after handing a mismatched id back,
 *        the caller sleeps @p sleep_ms(PUBACK_RESCAN_BACKOFF_MS) before the
 *        next pop, so two concurrent scanners (foreground capture, background
 *        flush) alternate instead of re-popping each other's acks in a tight
 *        CPU-bound loop.  A failed requeue is retried a bounded number of
 *        times; ownership is never transferred - the ack always stays
 *        poppable by its real owner.
 *
 * @param requeue_ack put one mismatched id back so its owner can still pop
 *                    it; return nonzero on success.  NULL = drop (legacy).
 * @param sleep_ms    cooperative backoff between rescans (bounded CPU);
 *                    NULL = no backoff (legacy single-scanner callers).
 */
int puback_match_keep(int msg_id, uint32_t timeout_ms,
                      uint64_t (*now_ms)(void),
                      int (*pop_ack)(int *mid, uint32_t wait_ms, void *ctx),
                      int (*requeue_ack)(int mid, void *ctx),
                      void (*sleep_ms)(uint32_t ms, void *ctx),
                      void *ctx);

/* Backoff between mismatch rescans (App 354 P0-03): long enough to let a
 * concurrent scanner drain its own ids, short enough to stay inside a
 * seconds-scale puback budget.  Retries bound a failing requeue so the
 * waiting stays bounded there too. */
#define PUBACK_RESCAN_BACKOFF_MS   (20u)
#define PUBACK_REQUEUE_RETRIES     (3u)

#ifdef __cplusplus
}
#endif

#endif /* PUBACK_MATCH_H */
