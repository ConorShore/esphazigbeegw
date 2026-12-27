// SPDX-License-Identifier: AGPL-3.0-or-later
/* Transmit queue and CSMA-CA / ACK-wait / retry state machine. Contract: zb_mac_tx.h. */
#include "zb_mac_tx.h"

#include <string.h>

_Static_assert((ZB_TXQ_SLOTS & (ZB_TXQ_SLOTS - 1u)) == 0 && ZB_TXQ_SLOTS >= RCP_TX_QUEUE_LEN,
               "ZB_TXQ_SLOTS must be a power of two and hold RCP_TX_QUEUE_LEN");

/* ---- part 1: queue ---------------------------------------------------------------------- */

void zb_txq_init(zb_txq_t *q) { zb_spsc_init(&q->ring, ZB_TXQ_SLOTS); }

static bool channel_ok(uint8_t ch) { return ch >= ZB_CHANNEL_MIN && ch <= ZB_CHANNEL_MAX; }

rcp_err_t zb_txq_push(zb_txq_t *q, const rcp_tx_request_t *req)
{
    if (req->len < ZB_PSDU_MIN || req->len > ZB_PSDU_MAX || !channel_ok(req->channel) ||
        !channel_ok(req->rx_channel_after) || req->max_backoffs > RCP_TX_MAX_BACKOFFS ||
        req->max_retries > RCP_TX_MAX_RETRIES)
        return RCP_ERR_INVALID_ARG;

    uint32_t i;
    if (zb_spsc_count(&q->ring) >= RCP_TX_QUEUE_LEN || !zb_spsc_can_push(&q->ring, &i))
        return RCP_ERR_NO_MEM;
    q->slot[i] = *req;
    zb_psdu_set_fcs(q->slot[i].psdu, req->len);
    zb_spsc_push(&q->ring);
    return RCP_OK;
}

const rcp_tx_request_t *zb_txq_peek(zb_txq_t *q)
{
    uint32_t i;
    return zb_spsc_can_pop(&q->ring, &i) ? &q->slot[i] : NULL;
}

void zb_txq_pop(zb_txq_t *q)
{
    uint32_t i;
    if (zb_spsc_can_pop(&q->ring, &i))
        zb_spsc_pop(&q->ring);
}

/* ---- part 2: state machine --------------------------------------------------------------- */

#define FCF_ACK_REQUEST 0x20u

/* zb_mac_tx_t.stage: what a WAIT is for. The state itself is act.kind. */
enum {
    STAGE_IFS, /* then the first attempt */
    STAGE_SEND /* backoff, retry gap or start of a timed frame: then CCA or TRANSMIT */
};

/** a - b on the wrapping clock. */
static int32_t us_since(uint32_t a, uint32_t b) { return (int32_t)(a - b); }

static zb_mac_tx_action_t set_action(zb_mac_tx_t *tx, zb_mac_tx_do_t kind, uint32_t at_us)
{
    tx->act = (zb_mac_tx_action_t){.kind = kind, .at_us = at_us, .attempts = tx->attempts};
    return tx->act;
}

static zb_mac_tx_action_t wait_until(zb_mac_tx_t *tx, uint8_t stage, uint32_t at_us)
{
    tx->stage = stage;
    return set_action(tx, ZB_TX_DO_WAIT, at_us);
}

/** Report the end once; the machine itself becomes idle. */
static zb_mac_tx_action_t complete(zb_mac_tx_t *tx, rcp_tx_status_t status, bool acked, bool ack_fp)
{
    tx->act = (zb_mac_tx_action_t){.kind = ZB_TX_DO_IDLE};
    tx->req = NULL;
    return (zb_mac_tx_action_t){.kind = ZB_TX_DO_COMPLETE,
                                .status = status,
                                .acked = acked,
                                .ack_fp = ack_fp,
                                .attempts = tx->attempts};
}

/** Go on the air, after a look at the channel if the request wants one. */
static zb_mac_tx_action_t go(zb_mac_tx_t *tx)
{
    return set_action(tx, tx->req->csma ? ZB_TX_DO_CCA : ZB_TX_DO_TRANSMIT, 0);
}

/** gap: extra us before the backoff; one WAIT covers both. */
static zb_mac_tx_action_t backoff(zb_mac_tx_t *tx, uint32_t now, uint32_t gap)
{
    const uint32_t r = tx->rng(tx->rng_ctx) & ((1u << tx->be) - 1u);
    const uint32_t wait = gap + r * ZB_CSMA_UNIT_US;
    return wait ? wait_until(tx, STAGE_SEND, now + wait) : go(tx);
}

static zb_mac_tx_action_t attempt(zb_mac_tx_t *tx, uint32_t now, uint32_t gap)
{
    tx->nb = 0;
    tx->be = ZB_CSMA_MIN_BE;
    if (tx->req->csma)
        return backoff(tx, now, gap);
    return gap ? wait_until(tx, STAGE_SEND, now + gap) : go(tx);
}

static zb_mac_tx_action_t attempt_failed(zb_mac_tx_t *tx, rcp_tx_status_t status, uint32_t now)
{
    if (tx->retries >= tx->req->max_retries)
        return complete(tx, status, false, false);
    tx->retries++;
    return attempt(tx, now, status == RCP_TX_NO_ACK ? tx->retry_gap_us : 0u);
}

/** First attempt, once the interframe space is over. */
static zb_mac_tx_action_t first_attempt(zb_mac_tx_t *tx, uint32_t now)
{
    if (!tx->req->timed)
        return attempt(tx, now, 0);
    const uint32_t at = tx->req->sfd_at_us - ZB_SHR_US - ZB_TX_LEAD_US;
    return us_since(at, now) > 0 ? wait_until(tx, STAGE_SEND, at) : go(tx);
}

static zb_mac_tx_action_t on_wait_over(zb_mac_tx_t *tx, uint32_t now)
{
    return tx->stage == STAGE_IFS ? first_attempt(tx, now) : go(tx);
}

static zb_mac_tx_action_t on_cca(zb_mac_tx_t *tx, const zb_mac_tx_event_t *ev)
{
    const int8_t threshold = tx->cca_threshold_dbm;
    const bool busy = ev->carrier || (threshold != INT8_MIN && ev->energy_dbm > threshold);
    if (!busy)
        return set_action(tx, ZB_TX_DO_TRANSMIT, 0);
    tx->nb++;
    if (tx->be < ZB_CSMA_MAX_BE)
        tx->be++;
    const bool timed = tx->req->timed && tx->retries == 0; /* retries are not timed */
    if (timed || tx->nb > tx->req->max_backoffs)
        return attempt_failed(tx, RCP_TX_CCA_FAILURE, ev->now_us);
    return backoff(tx, ev->now_us, 0);
}

static zb_mac_tx_action_t on_tx_done(zb_mac_tx_t *tx, const zb_mac_tx_event_t *ev)
{
    if (!ev->ok)
        return attempt_failed(tx, RCP_TX_FAILED, ev->now_us);
    tx->attempts++;
    if (!(tx->req->psdu[0] & FCF_ACK_REQUEST))
        return complete(tx, RCP_TX_OK, false, false);
    return set_action(tx, ZB_TX_DO_LISTEN_ACK, ev->now_us + ZB_ACK_WAIT_US);
}

static zb_mac_tx_action_t on_ack(zb_mac_tx_t *tx, const zb_mac_tx_event_t *ev)
{
    if (ev->ack_seq != tx->req->psdu[2])
        return tx->act;
    tx->ifs_armed = true;
    tx->ifs_until_us =
        ev->now_us + (tx->req->len <= ZB_IFS_SHORT_MAX_LEN ? ZB_IFS_SHORT_US : ZB_IFS_LONG_US);
    return complete(tx, RCP_TX_OK, true, ev->ack_fp);
}

static zb_mac_tx_action_t on_tick(zb_mac_tx_t *tx, const zb_mac_tx_event_t *ev)
{
    if (tx->act.kind != ZB_TX_DO_WAIT && tx->act.kind != ZB_TX_DO_LISTEN_ACK)
        return tx->act;
    const int32_t late = us_since(ev->now_us, tx->act.at_us);
    if (late < 0)
        return tx->act;
    if (tx->act.kind == ZB_TX_DO_WAIT)
        return on_wait_over(tx, ev->now_us);
    if (ev->carrier && late < (int32_t)ZB_ACK_EXTEND_US)
        return tx->act;
    return attempt_failed(tx, RCP_TX_NO_ACK, ev->now_us);
}

void zb_mac_tx_init(zb_mac_tx_t *tx, int8_t cca_threshold_dbm, zb_rng_t rng, void *rng_ctx)
{
    memset(tx, 0, sizeof *tx);
    tx->cca_threshold_dbm = cca_threshold_dbm;
    tx->rng = rng;
    tx->rng_ctx = rng_ctx;
}

zb_mac_tx_action_t zb_mac_tx_start(zb_mac_tx_t *tx, const rcp_tx_request_t *req, uint32_t now_us)
{
    tx->req = req;
    tx->retries = 0;
    tx->attempts = 0;
    if (req->timed && us_since(req->sfd_at_us, now_us) > (int32_t)ZB_TX_TIMED_MAX_US)
        return complete(tx, RCP_TX_ABORTED, false, false);
    if (tx->ifs_armed) {
        const int32_t left = us_since(tx->ifs_until_us, now_us);
        if (left > 0 && left <= (int32_t)ZB_IFS_LONG_US)
            return wait_until(tx, STAGE_IFS, tx->ifs_until_us);
        tx->ifs_armed = false;
    }
    return first_attempt(tx, now_us);
}

zb_mac_tx_action_t zb_mac_tx_event(zb_mac_tx_t *tx, const zb_mac_tx_event_t *ev)
{
    const zb_mac_tx_do_t kind = tx->act.kind;
    if (kind == ZB_TX_DO_IDLE)
        return tx->act;
    switch (ev->kind) {
    case ZB_TX_EV_TICK:
        return on_tick(tx, ev);
    case ZB_TX_EV_CCA:
        return kind == ZB_TX_DO_CCA ? on_cca(tx, ev) : tx->act;
    case ZB_TX_EV_TX_DONE:
        return kind == ZB_TX_DO_TRANSMIT ? on_tx_done(tx, ev) : tx->act;
    case ZB_TX_EV_ACK:
        return kind == ZB_TX_DO_LISTEN_ACK ? on_ack(tx, ev) : tx->act;
    case ZB_TX_EV_ABORT:
        return complete(tx, RCP_TX_ABORTED, false, false);
    default: /* an event kind that does not exist: no change */
        break;
    }
    return tx->act;
}

zb_mac_tx_action_t zb_mac_tx_current(const zb_mac_tx_t *tx) { return tx->act; }
