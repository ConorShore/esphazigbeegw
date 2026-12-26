// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * rcp_radio.h - the boundary between the host protocol (spinel) and a radio.
 *
 * Implementations: firmware/components/sdr_radio (hardware) and tests/host/rcp_sim (simulated
 * air). User: spinel_rcp. This header only defines types; it has no code.
 *
 * THREADING (the whole contract):
 *   - Every op and every callback runs on ONE thread, the "host task" (core 0 on target).
 *     Neither side needs a lock at this boundary.
 *   - Callbacks are made ONLY from inside ops->process(). Never from core 1, an ISR, or another
 *     op. A callback MAY call any op except process() and reset().
 *   - The radio implementation hides core 1 behind lock-free queues. Configuration ops are
 *     SYNCHRONOUS: when they return RCP_OK the setting applies to every frame whose reception
 *     starts from now on. set_enabled, set_rx_on, set_channel, set_pan_id, set_short_addr,
 *     set_ext_addr, set_promiscuous and reset may block for the MAC transmission in progress
 *     (bounded by the limits in zb_mac_tx.h, under 0.5 s) but never wait for the rest of the TX
 *     queue. ALL OTHER ops never block: hosts rewrite the source-match tables around every
 *     indirect frame, and that must not stall reception or the UART.
 *   - submit_tx and energy_scan are ASYNCHRONOUS and return at once.
 *
 * Addresses: a PAN id or short address is a plain uint16_t. An EUI-64 is a uint64_t holding the
 * value as printed: 00:12:4B:00:01:02:03:04 is 0x00124B0001020304. Spinel carries it most
 * significant octet first, 802.15.4 frames least significant octet first.
 *
 * Time: "us" clocks are the radio clock, a monotonic uint64_t from boot, or its low 32 bits.
 */
#ifndef RCP_RADIO_H
#define RCP_RADIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "zb_phy.h"

/** Result of an op. spinel maps these to Spinel status codes, see docs/INTERFACES.md. */
typedef enum {
    RCP_OK = 0,
    RCP_ERR_INVALID_ARG,
    RCP_ERR_INVALID_STATE, /**< E.g. radio disabled, or a scan is already running. */
    RCP_ERR_NO_MEM,        /**< TX queue or address table full. Nothing was changed. */
    RCP_ERR_BUSY,
    RCP_ERR_NOT_FOUND,
    RCP_ERR_UNSUPPORTED,
    RCP_ERR_TIMEOUT, /**< The radio core did not answer. */
    RCP_ERR_FAILED
} rcp_err_t;

/** Outcome of a transmit request. */
typedef enum {
    RCP_TX_OK = 0,      /**< Sent, and acknowledged if an ACK was requested. */
    RCP_TX_NO_ACK,      /**< All attempts sent, the last one got no ACK. */
    RCP_TX_CCA_FAILURE, /**< The last attempt found the channel busy. */
    RCP_TX_ABORTED,     /**< Dropped: radio disabled, or a timed frame too far ahead. */
    RCP_TX_FAILED       /**< Radio fault (DAC underrun, retune failure). */
} rcp_tx_status_t;

/** Why the RCP (re)started. Values equal the Spinel LAST_STATUS reset codes. */
typedef enum {
    RCP_RESET_POWER_ON = 112,
    RCP_RESET_EXTERNAL = 113,
    RCP_RESET_SOFTWARE = 114,
    RCP_RESET_FAULT = 115,
    RCP_RESET_CRASH = 116,
    RCP_RESET_ASSERT = 117,
    RCP_RESET_OTHER = 118,
    RCP_RESET_UNKNOWN = 119,
    RCP_RESET_WATCHDOG = 120
} rcp_reset_reason_t;

/** Address filter mode. Values equal the Spinel MAC_PROMISCUOUS_MODE values. */
typedef enum {
    RCP_PROMISC_OFF = 0,
    RCP_PROMISC_NETWORK = 1, /**< Treated exactly like FULL, as OpenThread's RCP does. */
    RCP_PROMISC_FULL = 2     /**< Everything with a good FCS goes up; we never send an ACK. */
} rcp_promisc_t;

/** Change to a source-match table. */
typedef enum {
    RCP_SRC_MATCH_REPLACE, /**< The list becomes the table; n == 0 empties it. */
    RCP_SRC_MATCH_ADD,     /**< Present entries are ignored. */
    RCP_SRC_MATCH_REMOVE   /**< Missing entry: RCP_ERR_NOT_FOUND, table unchanged. */
} rcp_src_match_op_t;

/** Frames accepted but not yet reported by tx_done. The USER of the ops (spinel) enforces this
 *  limit, since only it sees both ends; zb_txq_push limits only frames not yet finished. */
#define RCP_TX_QUEUE_LEN 14u
#define RCP_RX_QUEUE_LEN 16u     /**< Slots of the core 1 -> core 0 receive ring. */
#define RCP_SRC_MATCH_MAX 64u    /**< Entries per table (short, extended). */
#define RCP_TX_MAX_RETRIES 7u    /**< Host values above this are clamped by spinel. */
#define RCP_TX_MAX_BACKOFFS 5u   /**< Likewise. */
#define RCP_TX_POWER_DEFAULT 127 /**< tx_power_dbm: "use the PHY_TX_POWER setting". */

/** A frame to send. submit_tx copies it. */
typedef struct {
    uint8_t psdu[ZB_PSDU_MAX]; /**< Including two FCS octets, which submit_tx recomputes. */
    uint8_t len;               /**< ZB_PSDU_MIN..ZB_PSDU_MAX. */
    uint8_t tid;               /**< Opaque; returned in the result. Spinel TID 0..15. */
    uint8_t channel;           /**< 11..26. */
    uint8_t rx_channel_after;  /**< Channel to listen on afterwards; normally == channel. */
    uint8_t channel_epoch;     /**< For the radio only; callers leave it 0. submit_tx stores the
                                    number of set_channel calls so far. If it differs from the
                                    current number when the frame is done, set_channel was called
                                    after submission and wins: ignore rx_channel_after. */
    bool csma;                 /**< Unslotted CSMA-CA before every attempt. */
    uint8_t max_backoffs;      /**< Extra backoffs after the first CCA, 0..5. Used if csma. */
    uint8_t max_retries;       /**< Extra attempts after the first, 0..7. */
    bool timed;                /**< Obey sfd_at_us. */
    uint32_t sfd_at_us;        /**< Low 32 bits of the radio time at which the END OF THE SFD is to
                                    be on air. Already past: send at once. More than
                                    ZB_TX_TIMED_MAX_US ahead: ABORTED (it would block the queue). */
    int8_t tx_power_dbm;       /**< Or RCP_TX_POWER_DEFAULT. */
} rcp_tx_request_t;

/** Report about one submitted frame. */
typedef struct {
    uint8_t tid;
    rcp_tx_status_t status;
    uint8_t attempts;      /**< Times the frame actually went on air. */
    bool acked;            /**< An ACK was received; the ack_ fields are valid. */
    uint8_t ack_seq;
    bool ack_fp;           /**< Frame-pending bit of that ACK. */
    int8_t ack_rssi_dbm;
    uint8_t ack_lqi;
    uint8_t channel;
    uint64_t timestamp_us; /**< End of SFD of the ACK, or of our last attempt if not acked. */
} rcp_tx_result_t;

#define RCP_RX_FLAG_ACKED_FP 0x0010u /**< We ACKed this frame with frame pending = 1. */

/** A received frame. The FCS has been checked and is good. */
typedef struct {
    uint64_t timestamp_us; /**< Radio time at the end of the SFD. */
    uint16_t flags;        /**< RCP_RX_FLAG_*; same bits as the Spinel metadata flags. */
    int8_t rssi_dbm;
    uint8_t lqi;
    uint8_t channel;
    uint8_t len;
    uint8_t psdu[ZB_PSDU_MAX];
} rcp_rx_frame_t;

/** Fixed properties of the radio. */
typedef struct {
    uint64_t hwaddr;           /**< Factory EUI-64 of the board. */
    int8_t rx_sensitivity_dbm;
    int8_t tx_power_min_dbm;
    int8_t tx_power_max_dbm;
    int8_t tx_power_default_dbm;
    int8_t cca_threshold_default_dbm;
} rcp_radio_info_t;

/** Counters since boot. Units are events unless noted. New fields go at the end only. */
typedef struct {
    uint32_t rx_good;         /**< Frames with a good FCS, any destination. */
    uint32_t rx_bad_fcs;
    uint32_t rx_filtered;     /**< Good FCS but rejected by the address filter. */
    uint32_t rx_dropped;      /**< Accepted but lost: receive ring full. Never ACKed. */
    uint32_t ack_sent;
    uint32_t ack_late;        /**< Sent, but started over 10 us after the 192 us target. */
    uint32_t ack_suppressed;  /**< Owed but not sent (too late or radio fault). */
    int32_t ack_slack_min_us; /**< Smallest margin before the target; negative = late. INT32_MAX
                                   until the first ACK. */
    uint32_t tx_attempts;
    uint32_t tx_ok;
    uint32_t tx_no_ack;
    uint32_t tx_cca_failure;
    uint32_t cca_busy;
    uint32_t rx_overruns;     /**< Receive blocks lost because processing fell behind. */
    uint32_t block_cycles_max;/**< Worst processing cost of one 64 us block, CPU cycles. */
} rcp_radio_stats_t;
#define RCP_RADIO_STATS_WORDS (sizeof(rcp_radio_stats_t) / 4u)

/** Upward callbacks, made only from inside ops->process(). Pointers are valid for the call. */
typedef struct {
    /** A frame passed the filter. Order of reception is kept. */
    void (*rx_frame)(void *ctx, const rcp_rx_frame_t *frame);
    /** A submitted frame is finished. Exactly once per accepted submit_tx, in submission
     *  order, except that reset() discards the reports still outstanding. */
    void (*tx_done)(void *ctx, const rcp_tx_result_t *result);
    /** Energy scan of one channel finished; the radio is back on its listening channel. The callee
     *  may start the next energy_scan from here. */
    void (*energy_scan_done)(void *ctx, uint8_t channel, int8_t max_rssi_dbm);
    /** The radio restarted by itself and is back at its defaults. Not called for reset().
     *  Frames it lost have been reported before with RCP_TX_FAILED. The callee re-applies the
     *  configuration by calling ops from within this callback. */
    void (*radio_reset)(void *ctx, rcp_reset_reason_t reason);
} rcp_radio_callbacks_t;

/** Operations. All pointers are non-NULL. radio is the implementation's own context. */
typedef struct {
    /** Set the callbacks. Called once, before any other op. */
    void (*attach)(void *radio, const rcp_radio_callbacks_t *cb, void *cb_ctx);

    /** Return to the power-up configuration (docs/INTERFACES.md, "Defaults"): radio disabled,
     *  TX queue, receive ring and scan discarded without callbacks, source match disabled and
     *  both tables empty. When it returns, no callback will ever refer to earlier work. */
    rcp_err_t (*reset)(void *radio);

    void (*get_info)(void *radio, rcp_radio_info_t *out);
    void (*get_stats)(void *radio, rcp_radio_stats_t *out);

    /** Radio power. Disabling stops reception, ends a scan (no result) and finishes every
     *  queued frame with RCP_TX_ABORTED; those tx_done come from the next process(). */
    rcp_err_t (*set_enabled)(void *radio, bool on);

    /** Whether to receive, filter and ACK while not transmitting. Off: deaf except for the ACK
     *  of our own transmissions. Allowed while disabled; takes effect when enabled. */
    rcp_err_t (*set_rx_on)(void *radio, bool on);

    /** During an energy scan: INVALID_STATE. */
    rcp_err_t (*set_channel)(void *radio, uint8_t channel);
    rcp_err_t (*set_pan_id)(void *radio, uint16_t pan_id);
    rcp_err_t (*set_short_addr)(void *radio, uint16_t addr);
    rcp_err_t (*set_ext_addr)(void *radio, uint64_t addr);
    rcp_err_t (*set_promiscuous)(void *radio, rcp_promisc_t mode);

    /** Request a level. *actual receives the level in use: the nearest supported level not
     *  above dbm, or the lowest one. Never fails for being out of range. */
    rcp_err_t (*set_tx_power)(void *radio, int8_t dbm, int8_t *actual);
    /** CCA reports busy above dbm. ZB_DBM_INVALID (-128) turns the energy test off. */
    rcp_err_t (*set_cca_threshold)(void *radio, int8_t dbm);

    /** Frame-pending policy, see zb_srcmatch.h. Table changes are atomic with respect to
     *  received Data Requests: an ACK sees the old table or the new one, never a mixture.
     *  More than RCP_SRC_MATCH_MAX resulting entries: RCP_ERR_NO_MEM, table unchanged. */
    rcp_err_t (*src_match_enable)(void *radio, bool on);
    rcp_err_t (*src_match_short)(void *radio, rcp_src_match_op_t op, const uint16_t *list,
                                 size_t n);
    rcp_err_t (*src_match_ext)(void *radio, rcp_src_match_op_t op, const uint64_t *list,
                               size_t n);

    /** Queue a frame; strict FIFO (reordering would break NWK frame counters). Copies *req.
     *  Not enabled: INVALID_STATE. Queue full: NO_MEM. Bad length or channel: INVALID_ARG.
     *  On any error there is no tx_done. */
    rcp_err_t (*submit_tx)(void *radio, const rcp_tx_request_t *req);

    /** Measure the maximum RSSI on a channel for duration_ms (1..65535). Starts as soon as the
     *  frame being transmitted (if any) is finished; frames queued before or during the scan are
     *  held until it ends. (Draining the queue first could take 14 x 0.43 s, or 14 x 0.50 s with
     *  the longest retry gap, and break the host's limit of period + 2 s.) Reception and ACKs stop
     *  meanwhile. One scan at a time
     *  (INVALID_STATE). Not enabled: INVALID_STATE. */
    rcp_err_t (*energy_scan)(void *radio, uint8_t channel, uint16_t duration_ms);

    /** Energy on the current channel over about 128 us, newest available. INVALID_STATE with
     *  *dbm = -128 when the receiver is not running. */
    rcp_err_t (*get_rssi)(void *radio, int8_t *dbm);

    /** Deliver pending callbacks. Call at least every millisecond, or when woken. Bounded: at
     *  most RCP_RX_QUEUE_LEN frames plus RCP_TX_QUEUE_LEN results per call. */
    void (*process)(void *radio);

    /** Restart the whole device (RESET with PLATFORM). Does not return on target; the
     *  simulator performs reset() and returns, and spinel then announces RESET_SOFTWARE. */
    void (*platform_reset)(void *radio);
} rcp_radio_ops_t;

/** A radio: operations plus their context. */
typedef struct {
    const rcp_radio_ops_t *ops;
    void *ctx;
} rcp_radio_t;

#endif /* RCP_RADIO_H */
