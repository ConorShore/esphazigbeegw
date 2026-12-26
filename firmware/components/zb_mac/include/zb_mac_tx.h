// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_mac_tx.h - transmit queue and the unslotted CSMA-CA / ACK-wait / retry state machine.
 *
 * PART 1: zb_txq_t, a FIFO of up to 14 frames from the host task (producer) to the radio loop
 * (consumer).
 *
 * PART 2: zb_mac_tx_t, one transmission. It does no I/O: the driver feeds it events carrying
 * the time and measurements, and it answers with the ONE action to do next. Same events and same
 * random numbers give the same actions.
 *
 *     act = zb_mac_tx_start(&tx, req, now);
 *     loop: do act; when it is finished (or time has passed) act = zb_mac_tx_event(&tx, &ev);
 *
 * Driver duties per action (sdr_radio and rcp_sim):
 *   WAIT        keep receiving (and ACKing) until at_us, then send TICK. Earlier TICKs are
 *               harmless and return the same action.
 *   CCA         if a frame is being received, do not wait for it: send CCA with carrier = true.
 *               Otherwise wait until no ACK of ours is owed or on air, the first DAC bank of the
 *               frame is staged (an ACK sent during WAIT destroys it, see docs/INTERFACES.md 4.2)
 *               and the receiver has run for ZB_CCA_US since our last transmission; then report
 *               the energy of the most recent ZB_CCA_US (receive blocks already measured; no new
 *               measurement is needed) with carrier = false. A frame that starts while waiting is
 *               the first case.
 *   TRANSMIT    send req->psdu now, starting within 192 us of the CCA event. If
 *               req->timed and act.attempts == 0, start so that the SFD ends at req->sfd_at_us, or
 *               at once if that is past. Never start while an ACK of ours is owed: send that ACK,
 *               stage the frame again, then transmit. Any other frame that has begun to arrive is
 *               given up. Afterwards return to receive at once and send TX_DONE with now_us = air
 *               time of the frame's end.
 *   LISTEN_ACK  receive, whatever cfg.rx_on says. Send ACK for each immediate ACK with a good FCS,
 *               and a TICK with carrier = zb_demod_in_frame() after every receive block. Other
 *               frames are handled as usual.
 *   COMPLETE    report status, pop the queue. The machine is idle again.
 *
 * Time is the low 32 bits of the radio clock in us, compared with signed differences.
 *
 * TRANSITIONS (normative). NB = backoffs so far in this attempt, BE = backoff exponent.
 *   start:          IFS: if less than the IFS has passed since the previous acked transmission
 *                   ended, i.e. since the end of its ACK (640 us, or 192 us if that PSDU was <= 18 octets), first WAIT for it.
 *                   timed: more than ZB_TX_TIMED_MAX_US ahead of now: COMPLETE ABORTED at once.
 *                   Else first WAIT until sfd_at_us - ZB_SHR_US - ZB_TX_LEAD_US (no WAIT if past),
 *                   then csma ? one CCA without backoff : TRANSMIT. The lead lets the driver switch
 *                   the front end before chip 0 is due; the CCA looks back, so it needs no time.
 *                   Otherwise "attempt".
 *   attempt:        gap = retry_gap_us if the attempt before it ended with NO_ACK, else 0 (first
 *                   attempt, retry after CCA_FAILURE or FAILED). NB = 0, BE = 3.
 *                   csma ? "backoff", the first one with gap : WAIT until now + gap, then TRANSMIT
 *                   (gap == 0: TRANSMIT directly).
 *   backoff:        r = rng() & (2^BE - 1), exactly one rng() call. WAIT until now + r * 320, or
 *                   now + gap + r * 320 for the first backoff after a missing ACK, then CCA; if that
 *                   is now, answer CCA directly. Gap and backoff are ONE WAIT.
 *   CCA event:      busy = carrier || (threshold != -128 && energy_dbm > threshold).
 *                   Clear: TRANSMIT. Busy: NB++, BE = min(BE + 1, 5); NB > max_backoffs (or timed)
 *                   ? "attempt failed" with CCA_FAILURE : "backoff".
 *   TX_DONE event:  ok == false: "attempt failed" with FAILED. No ACK requested in the PSDU's
 *                   FCF: COMPLETE OK. Else LISTEN_ACK until now + 864.
 *   ACK event:      seq equal to PSDU octet 2: COMPLETE OK, acked. Else ignored.
 *   LISTEN_ACK at its deadline: if carrier, keep listening up to 400 us longer (the ACK may be in
 *                   flight or still in the demodulator). Then "attempt failed" with NO_ACK.
 *   attempt failed: if retries used < max_retries: retries++, back to "attempt" (as OpenThread, a
 *                   CCA failure uses up a retry too; a timed frame retries untimed).
 *                   Else COMPLETE with the status of this last attempt.
 *   ABORT event:    COMPLETE with ABORTED, from any state. Not while the DAC is playing.
 *   An event that does not fit the state is ignored: the current action is returned again.
 *   The PSDU, including its sequence number, is identical in every attempt.
 *
 * The standard has no retry gap: retry_gap_us == 0, the value after init, is its behaviour. The gap is
 * for peers that stay deaf or busy for a few ms (docs/measurements/M8-missed-acks.md).
 *
 * Worst case (7 retries, 5 backoffs, longest frame): 8 * (46.7 + 0.8 + 4.3 + 1.3) ms = 0.43 s without
 * a retry gap, plus 7 * retry_gap_us: 0.50 s (489.5 ms by this sum) with ZB_RETRY_GAP_MAX_US.
 */
#ifndef ZB_MAC_TX_H
#define ZB_MAC_TX_H

#include <stdbool.h>
#include <stdint.h>

#include "rcp_radio.h"
#include "zb_spsc.h"

/* ---- part 1: queue ---------------------------------------------------------------------- */

#define ZB_TXQ_SLOTS 16u /**< Power of two above RCP_TX_QUEUE_LEN; two stay unused. */

typedef struct {
    zb_spsc_t ring;
    rcp_tx_request_t slot[ZB_TXQ_SLOTS];
} zb_txq_t;

void zb_txq_init(zb_txq_t *q);

/**
 * Producer: validate, copy and recompute the FCS of the copy. INVALID_ARG if len, either
 * channel, max_backoffs or max_retries is out of range (max_backoffs is checked even without
 * csma); NO_MEM if RCP_TX_QUEUE_LEN frames are
 * queued (a frame being sent still counts until it is popped).
 */
rcp_err_t zb_txq_push(zb_txq_t *q, const rcp_tx_request_t *req);

/** Consumer: the oldest frame, or NULL. Stays valid and in the queue until zb_txq_pop. The queue is
 *  emptied (reset, disable) by its consumer too, on command from the host task. */
const rcp_tx_request_t *zb_txq_peek(zb_txq_t *q);

/** Consumer: remove the oldest frame. No effect when empty. */
void zb_txq_pop(zb_txq_t *q);

/* ---- part 2: state machine --------------------------------------------------------------- */

#define ZB_CSMA_MIN_BE 3u
#define ZB_CSMA_MAX_BE 5u
#define ZB_CSMA_UNIT_US 320u    /**< aUnitBackoffPeriod, 20 symbols. */
#define ZB_ACK_WAIT_US 864u     /**< macAckWaitDuration, 54 symbols. */
#define ZB_ACK_EXTEND_US 400u   /**< Extra wait while a frame is arriving. */
#define ZB_TX_LEAD_US 192u      /**< Timed frames: TRANSMIT is returned this long before chip 0. */
#define ZB_TX_TIMED_MAX_US 1000000u /**< Longest wait for a timed frame. */
#define ZB_RETRY_GAP_MAX_US 10000u  /**< Keeps the worst case below 0.5 s. */
#define ZB_IFS_LONG_US 640u
#define ZB_IFS_SHORT_US 192u
#define ZB_IFS_SHORT_MAX_LEN 18u

/** Random source: 32 uniformly distributed bits. On target it must not touch flash. */
typedef uint32_t (*zb_rng_t)(void *ctx);

typedef enum {
    ZB_TX_DO_IDLE = 0, /**< Nothing in progress. */
    ZB_TX_DO_WAIT,
    ZB_TX_DO_CCA,
    ZB_TX_DO_TRANSMIT,
    ZB_TX_DO_LISTEN_ACK,
    ZB_TX_DO_COMPLETE
} zb_mac_tx_do_t;

typedef struct {
    zb_mac_tx_do_t kind;
    uint32_t at_us;         /**< WAIT: when to go on. LISTEN_ACK: normal deadline. */
    rcp_tx_status_t status; /**< COMPLETE. */
    bool acked;             /**< COMPLETE: an ACK ended it; ack_fp is valid. */
    bool ack_fp;
    uint8_t attempts;       /**< Any kind: TX_DONE events with ok seen so far for this frame. */
} zb_mac_tx_action_t;

typedef enum {
    ZB_TX_EV_TICK,    /**< now_us, carrier */
    ZB_TX_EV_CCA,     /**< now_us, carrier, energy_dbm */
    ZB_TX_EV_TX_DONE, /**< now_us = end of frame on air, ok */
    ZB_TX_EV_ACK,     /**< now_us = end of the ACK, ack_seq, ack_fp */
    ZB_TX_EV_ABORT    /**< now_us */
} zb_mac_tx_ev_kind_t;

typedef struct {
    zb_mac_tx_ev_kind_t kind;
    uint32_t now_us;
    bool carrier;
    int8_t energy_dbm;
    bool ok;
    uint8_t ack_seq;
    bool ack_fp;
} zb_mac_tx_event_t;

/** One transmitter. Radio thread only. Private, apart from cca_threshold_dbm and retry_gap_us. */
typedef struct {
    int8_t cca_threshold_dbm; /**< May be changed any time; read at each CCA event. */
    uint16_t retry_gap_us;    /**< Extra wait after a missing ACK, 0..ZB_RETRY_GAP_MAX_US. 0 after init.
                                   Radio thread only; read when an attempt ends with NO_ACK. */
    zb_rng_t rng;
    void *rng_ctx;
    const rcp_tx_request_t *req;
    zb_mac_tx_action_t act;
    uint8_t nb;
    uint8_t be;
    uint8_t retries;
    uint8_t attempts;
    uint8_t stage;
    bool ifs_armed;        /**< ifs_until_us has been set. */
    uint32_t ifs_until_us; /**< Applies only if 0 < (ifs_until_us - now) <= ZB_IFS_LONG_US. */
} zb_mac_tx_t;

void zb_mac_tx_init(zb_mac_tx_t *tx, int8_t cca_threshold_dbm, zb_rng_t rng, void *rng_ctx);

/** Begin sending *req, which must stay valid until COMPLETE. Only when idle.
 *  Retuning to req->channel is the driver's job and must be finished before this call. */
zb_mac_tx_action_t zb_mac_tx_start(zb_mac_tx_t *tx, const rcp_tx_request_t *req, uint32_t now_us);

/** Feed one event, get the next action. When idle returns ZB_TX_DO_IDLE. */
zb_mac_tx_action_t zb_mac_tx_event(zb_mac_tx_t *tx, const zb_mac_tx_event_t *ev);

/** Current action again, without an event. COMPLETE is returned only once, by the call that caused
 *  it; from then on this is IDLE. */
zb_mac_tx_action_t zb_mac_tx_current(const zb_mac_tx_t *tx);

#endif /* ZB_MAC_TX_H */
