// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * spinel_rcp.h - the RCP personality: Spinel commands and properties on top of rcp_radio_t.
 *
 * Runs entirely on the host task (core 0). Not reentrant: one thread per instance, and no
 * function may be called from inside the transport write callback. All state is in spinel_rcp_t.
 * Stack: at most 1.5 KiB per call chain, enough for one uint64_t[128] address list.
 *
 *   bytes in  -> spinel_rcp_rx() -> HDLC decode -> dispatch -> radio->ops
 *   radio events -> (inside spinel_rcp_poll) callbacks -> frame -> HDLC encode -> write()
 *
 * REPLY RULES (normative; the byte-exact property table is in docs/INTERFACES.md)
 *   - Every reply is PROP_VALUE_IS, IID 0, with the TID of the command. Unsolicited frames use
 *     TID 0. Commands with TID 0 are executed but never answered.
 *   - Successful SET: IS(property, value now in effect), except the two address tables, which
 *     answer IS(LAST_STATUS, OK), as does every INSERT and REMOVE.
 *   - Any failure: IS(LAST_STATUS, code). Unknown property, or an access the table does not
 *     list: PROP_NOT_FOUND, at once. Truncated value: PARSE_ERROR. Extra octets are ignored.
 *   - NOOP: LAST_STATUS OK. Unknown command: INVALID_COMMAND. IID other than 0: INVALID_INTERFACE,
 *     echoing the received header. Header flag not 0b10, or an empty frame: ignored.
 *   - GET LAST_STATUS returns the last status emitted (initially the start-up reason).
 *   - RESET with no argument or STACK: discard all state, ops->reset(), then emit exactly the
 *     frame 80 06 00 70 (LAST_STATUS, RESET_POWER_ON, TID 0) and nothing for older TIDs. No
 *     reboot. PLATFORM: ops->platform_reset(); if it returns, act as for STACK but announce 114.
 *     BOOTLOADER or anything else: INVALID_ARGUMENT.
 *
 * STREAM_RAW set (transmit):
 *   d(PSDU incl. FCS) C(channel) then optional, positional: C(max backoffs) C(max retries)
 *   b(csma) b(header updated) b(is retransmission) b(security processed) L(tx delay)
 *   L(tx delay base) C(rx channel after) c(tx power). Missing ones default to 4, 3, true, false,
 *   false, false, 0, 0, channel, "PHY_TX_POWER". A partly present field counts as missing.
 *   Retries and backoffs are clamped to RCP_TX_MAX_*. A non-zero tx delay makes the frame timed:
 *   sfd_at_us = base + delay. The flags header updated, is retransmission and security processed
 *   have no effect on what is sent.
 *   There is NO immediate reply. On completion, and only then, one frame with the request's TID:
 *     IS LAST_STATUS i(status) b(ack frame pending) b(header updated, as given; false if the
 *     frame has MAC security) and, only for OK, the ACK as a receive record (below): the 5-octet
 *     ACK PSDU if there was one, else length 0 and rssi, lqi, channel, timestamp 0.
 *   status: OK -> 0, NO_ACK -> 17, CCA_FAILURE -> 18, ABORTED -> 14, FAILED -> 1.
 *   Rejected at once: radio disabled INVALID_STATE; RCP_TX_QUEUE_LEN (14) requests already
 *   unanswered NOMEM (counted here, before submit_tx, because finished frames whose report is
 *   still on its way no longer occupy the radio's queue); length outside 5..127, bad channel or bad
 *   rx channel after INVALID_ARGUMENT; no channel PARSE_ERROR. Outstanding ones are answered in
 *   order. An ACK PSDU is rebuilt as { 02 | fp << 4, 00, seq, FCS } from the result.
 *
 * STREAM_RAW emit (receive), TID 0:
 *   d(PSDU incl. FCS) c(rssi) c(-128) S(flags) t(C channel, C lqi, X timestamp_us)
 *   t(i 0) t(C 0, L 0)                 t = struct with u16 LE length: 10, 1, 5
 *   Emitted only while PHY_ENABLED and MAC_RAW_STREAM_ENABLED are both true.
 */
#ifndef SPINEL_RCP_H
#define SPINEL_RCP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rcp_radio.h"
#include "spinel_hdlc.h"
#include "spinel_proto.h"

/** Longest accepted Spinel frame. Room for 128 EUI-64 entries, so that an oversized table is
 *  answered with NOMEM instead of being lost as an oversized frame. */
#define SPINEL_RX_FRAME_MAX 1040u
/** Longest emitted Spinel frame: stream record 162, or stats. */
#define SPINEL_TX_FRAME_MAX 256u
#define SPINEL_VERSION_MAX 64u /**< NCP_VERSION including NUL; longer strings are cut. */

/**
 * Byte sink for complete encoded HDLC frames, and for the two raw octets of spinel_rcp_start
 * (solicited). Must not block. All or nothing: returns false if
 * the frame does not fit, and then none of it is sent.
 * @param solicited true for replies, transmit results, scan results and reset announcements;
 *        false for received frames and debug text. A buffered transport must refuse an
 *        unsolicited frame that would leave less than 1024 octets free, so that a flood of
 *        received frames cannot cost the host a reply. data is valid only during the call.
 */
typedef bool (*spinel_write_t)(void *ctx, const uint8_t *data, size_t len, bool solicited);

/** Host-visible configuration: what the RCP must restore after an unexpected reset. Plain data
 *  without pointers, so target code can keep it in RTC memory (with its own magic and CRC). */
typedef struct {
    bool phy_enabled;
    bool raw_stream;
    bool rx_on_when_idle;
    uint8_t promiscuous; /**< rcp_promisc_t. */
    uint8_t channel;
    int8_t tx_power_dbm;
    int8_t cca_threshold_dbm;
    uint16_t pan_id;
    uint16_t short_addr;
    uint64_t ext_addr;
} spinel_rcp_config_t;

/** Counters since init; wrap freely. New fields go at the end only. All uint32_t. */
typedef struct {
    uint32_t hdlc_frames;
    uint32_t hdlc_errors;
    uint32_t commands;
    uint32_t rx_sent;        /**< Received frames passed to the host. */
    uint32_t rx_dropped;     /**< Refused by the transport. */
    uint32_t replies_lost;   /**< Solicited frames refused by the transport. Must stay 0. */
    uint32_t tx_accepted;
    uint32_t tx_rejected;
} spinel_rcp_stats_t;
#define SPINEL_RCP_STATS_WORDS (sizeof(spinel_rcp_stats_t) / 4u)

/** One RCP instance, about 2 KiB. Private; use the functions. */
typedef struct {
    rcp_radio_t radio;
    rcp_radio_info_t info;
    spinel_write_t write;
    void *write_ctx;
    char version[SPINEL_VERSION_MAX];
    spinel_rcp_config_t cfg;
    bool src_match_enabled;
    uint32_t last_status;
    /** Energy scan: channels still to do (bit n = channel n), the one in progress, period. */
    uint32_t scan_mask;
    uint32_t scan_todo;
    uint8_t scan_channel; /**< 0 = idle. */
    uint16_t scan_period_ms;
    /** STREAM_RAW "header updated" flags of outstanding transmits, oldest first. */
    uint8_t tx_head;
    uint8_t tx_count;
    bool tx_header_updated[16];
    spinel_rcp_stats_t stats;
    hdlc_decoder_t decoder;
    uint8_t rx_buf[SPINEL_RX_FRAME_MAX + 2u];
    uint8_t tx_frame[SPINEL_TX_FRAME_MAX];
    uint8_t tx_wire[HDLC_ENCODED_MAX(SPINEL_TX_FRAME_MAX)];
} spinel_rcp_t;

/**
 * Initialise, attach to the radio and ops->reset() it. Emits nothing.
 * @param radio copied; its ctx must outlive rcp
 * @param version NCP_VERSION text, copied; e.g. "ESPHAZIGBEEGW/0.1.0; ESP32S3; Dec 25 2026"
 */
void spinel_rcp_init(spinel_rcp_t *rcp, const rcp_radio_t *radio, spinel_write_t write,
                     void *write_ctx, const char *version);

/**
 * Announce a (re)start: writes the raw octets 0x11 0x7E (release a host stopped by a stray XOFF,
 * flush its decoder), then IS(LAST_STATUS, reason) with TID 0. Call once after init, when the
 * transport is up, after spinel_rcp_restore() if a configuration is to be restored.
 */
void spinel_rcp_start(spinel_rcp_t *rcp, rcp_reset_reason_t reason);

/** Feed received bytes in any chunking. Handles every complete frame before returning. May block
 *  for as long as a synchronous radio op does (under 0.5 s); the UART must buffer meanwhile. */
void spinel_rcp_rx(spinel_rcp_t *rcp, const uint8_t *data, size_t len);

/** Run ops->process() once, which sends all pending radio events to the host. */
void spinel_rcp_poll(spinel_rcp_t *rcp);

/** Copy the current configuration. Cheap; meant to be called after each spinel_rcp_rx so that a
 *  changed configuration can be saved outside flash. */
void spinel_rcp_get_config(const spinel_rcp_t *rcp, spinel_rcp_config_t *out);

/**
 * Apply a saved configuration to the radio, without output. For an unexpected reset only, never
 * after RESET(STACK). Source match is deliberately NOT restored: it stays disabled, so ACKs to
 * Data Requests carry pending = 1 until the host writes its tables again, which is always safe.
 * @return false if cfg is out of range or an op failed; the defaults are then in effect
 */
bool spinel_rcp_restore(spinel_rcp_t *rcp, const spinel_rcp_config_t *cfg);

/** Send text as STREAM_DEBUG (unsolicited, may be dropped). Cut to fit one frame. */
void spinel_rcp_debug(spinel_rcp_t *rcp, const char *text);

void spinel_rcp_get_stats(const spinel_rcp_t *rcp, spinel_rcp_stats_t *out);

#endif /* SPINEL_RCP_H */
