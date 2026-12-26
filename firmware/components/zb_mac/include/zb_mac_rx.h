// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_mac_rx.h - incremental MAC header parser, address filter, ACK decision, ACK builder.
 *
 * Driven by demodulator events on the radio thread (core 1):
 *   PHR   -> zb_mac_rx_begin
 *   BYTE  -> zb_mac_rx_byte          (may settle filter and ack decisions early)
 *   END   -> zb_mac_rx_end           (always settles them)
 *   ABORT -> forget the frame
 * Decisions made before END are for PREPARATION only (staging the ACK). Nothing may be sent or
 * passed up before zb_mac_rx_end has said so, because only then is the FCS known.
 *
 * FILTER (normative). Frame types: 0 beacon, 1 data, 2 ACK, 3 MAC command.
 *   0. cfg.rx_on false -> reject everything (ACKs are still reported through is_ack).
 *   1. Promiscuous (any mode but OFF) -> accept every frame, even unparsable; never ACK. is_ack is
 *      still reported, so that our own transmissions work.
 *   2. ACK -> reject; the caller hands it to the transmitter via is_ack.
 *      Types 4..7, frame version 3, reserved address mode 1, header longer than the PSDU -> reject.
 *      The last one is known at octet 1 already (address modes and PSDU length: FCF + sequence +
 *      addressing + FCS must fit), so an early accept or ack decision never has to be taken back.
 *   3. Beacon -> accept, whatever its addresses (it has no destination).
 *   4. Data/command with a destination: PAN must be cfg.pan_id or 0xFFFF, and the address must
 *      be 0xFFFF, or cfg.short_addr (only if that is below 0xFFFE), or cfg.ext_addr (only if
 *      that is non-zero). Else reject. A cfg.pan_id of 0xFFFF matches only 0xFFFF.
 *   5. Data/command without destination: accept only if there is a source PAN and it equals
 *      cfg.pan_id (we are the PAN coordinator).
 *
 * ACK (normative). An ACK is owed if and only if ALL hold: FCS good; not promiscuous; accepted
 *   by the filter; type data or command; ACK-request bit set; frame version 0 or 1; destination
 *   is our short or extended address (not 0xFFFF, not absent). A destination PAN of 0xFFFF with
 *   our own address is still a unicast and is ACKed (used by touchlink).
 *   The frame-pending bit of the ACK is 0 unless the frame is a MAC command whose identifier is
 *   readable (see SECURITY) and 0x04 (Data Request); then it is the zb_srcmatch answer for its
 *   source.
 *
 * HEADER LAYOUT (normative). FCF, little endian: bits 0-2 type, 3 security, 4 frame pending, 5 ACK
 *   request, 6 PAN ID Compression, 8 sequence number suppression and 9 IE present (both only in
 *   version 2, ignored otherwise), 10-11 destination mode, 12-13 version, 14-15 source mode.
 *   Then: sequence (1), destination PAN (2), destination (0/2/8), source PAN (2), source (0/2/8),
 *   auxiliary security header, command identifier or payload, FCS (2). All little endian.
 *
 *   PAN ids, version 0/1: destination PAN present if a destination is; source PAN present if a
 *   source is and PAN ID Compression is 0.
 *   PAN ids, version 2 (as OpenThread's mac_frame.cpp, IEEE 802.15.4-2015 Table 7-2):
 *     destination  source   compression  destination PAN  source PAN
 *     none         none     0 / 1        no / yes         no
 *     present      none     0 / 1        yes / no         no
 *     none         present  0 / 1        no               yes / no
 *     extended     extended 0 / 1        yes / no         no
 *     any other pair        0 / 1        yes              yes / no
 *   dst_pan_present and src_pan_present report what is really in the frame. If the source PAN is
 *   absent but the destination PAN is present, src_pan takes the value of dst_pan; if neither is
 *   present both are 0xFFFF. A version 2 frame with a destination address but no destination PAN
 *   passes the PAN test of rule 4.
 *
 *   Version 2 frames are parsed for filtering but never ACKed: they would need an Enh-Ack, which
 *   Zigbee does not use. Their command identifier is not looked for (it may follow IEs).
 *
 * SECURITY. Zigbee does not use MAC security, but such frames are on the air (Thread) and must be
 *   filtered and, if addressed to us, ACKed like others. The identifier of a secured version 1
 *   command is in clear, after the auxiliary header: security control (1), frame counter (4), key
 *   identifier (0, 1, 5 or 9 for bits 3-4 of the control octet = 0, 1, 2, 3); aux_len is its
 *   size. Secured version 0 and 2 commands: identifier not readable, ZB_HAVE_CMD stays clear.
 *   An auxiliary header or identifier that does not fit in the PSDU also only leaves
 *   ZB_HAVE_CMD clear; it does not reject the frame.
 */
#ifndef ZB_MAC_RX_H
#define ZB_MAC_RX_H

#include <stdbool.h>
#include <stdint.h>

#include "rcp_radio.h"
#include "zb_phy.h"
#include "zb_srcmatch.h"

#define ZB_MAC_TYPE_BEACON 0u
#define ZB_MAC_TYPE_DATA 1u
#define ZB_MAC_TYPE_ACK 2u
#define ZB_MAC_TYPE_COMMAND 3u

#define ZB_MAC_CMD_DATA_REQUEST 0x04u
#define ZB_MAC_CMD_BEACON_REQUEST 0x07u

#define ZB_MAC_ADDR_NONE 0u
#define ZB_MAC_ADDR_SHORT 2u
#define ZB_MAC_ADDR_EXT 3u

#define ZB_MAC_BROADCAST 0xFFFFu
#define ZB_ACK_LEN 5u /**< Immediate ACK PSDU: FCF(2) seq(1) FCS(2). */

/**
 * Receive settings, owned by the radio thread. Change it only between frames (not between
 * zb_mac_rx_begin and zb_mac_rx_end); core 0 sends changes over as commands.
 */
typedef struct {
    bool rx_on;
    rcp_promisc_t promisc;
    uint16_t pan_id;
    uint16_t short_addr;
    uint64_t ext_addr;
    zb_srcmatch_t *srcmatch; /**< Not NULL. This side is its reader. */
} zb_mac_rx_cfg_t;

/** Parsed header. A field is meaningful only when its have bit is set. */
enum {
    ZB_HAVE_FCF = 1u << 0,    /**< type .. src_mode */
    ZB_HAVE_SEQ = 1u << 1,
    ZB_HAVE_DST = 1u << 2,    /**< Destination fields complete (or known to be absent). */
    ZB_HAVE_SRC = 1u << 3,    /**< Source fields complete (or known to be absent). hdr_len.
                                   Never before ZB_HAVE_DST, because src_pan may come from there. */
    ZB_HAVE_CMD = 1u << 4,    /**< cmd, and aux_len for a secured command. */
    ZB_HAVE_ERROR = 1u << 7   /**< Header is malformed or unsupported; parsing stopped. */
};
typedef struct {
    uint8_t have;
    uint8_t type;
    uint8_t version;
    bool security;
    bool frame_pending;
    bool ack_request;
    bool pan_compression;
    bool dst_pan_present;
    bool src_pan_present;
    uint8_t dst_mode; /**< ZB_MAC_ADDR_* */
    uint8_t src_mode;
    uint8_t seq;
    uint16_t dst_pan;
    uint16_t src_pan;
    uint16_t dst_short;
    uint16_t src_short;
    uint64_t dst_ext;
    uint64_t src_ext;
    uint8_t hdr_len; /**< Octets of FCF..source address (no security header). */
    uint8_t aux_len; /**< Auxiliary security header of a secured version 1 command, else 0. */
    uint8_t cmd;
} zb_mac_hdr_t;

typedef enum {
    ZB_DECISION_PENDING = 0, /**< More octets needed. */
    ZB_DECISION_NO,
    ZB_DECISION_YES
} zb_decision_t;

typedef struct {
    zb_decision_t accept; /**< Pass to the host? */
    /** Send an ACK? Settles once the destination address is complete; YES implies seq known. */
    zb_decision_t ack;
    /**
     * Frame-pending bit of that ACK. fp_final tells whether it can still change. While not
     * final it is the best guess, and always false for other types. For MAC commands: 1 until the
     * source address is complete, from then on the zb_srcmatch answer for that source, on the
     * assumption that the command is a Data Request. So for a Data Request the guess is already
     * right one octet before the identifier, 96 us of air time before the frame ends.
     * Once ack is NO there is no such ACK: fp is then false and final, and no lookup is made.
     */
    bool fp;
    bool fp_final;
    bool is_ack;  /**< Frame is an immediate ACK (type 2, len 5): see hdr.seq, frame_pending. */
} zb_mac_verdict_t;

/** One frame being received. Fields other than hdr and v are private. */
typedef struct {
    const zb_mac_rx_cfg_t *cfg;
    zb_mac_hdr_t hdr;
    zb_mac_verdict_t v;
    uint8_t len;  /**< PSDU length from the PHR. */
    uint8_t pos;  /**< Octets consumed. */
    /* Octet positions, known once the FCF is complete. */
    uint8_t dst_pan_at;
    uint8_t dst_at;
    uint8_t src_pan_at;
    uint8_t src_at;
    uint8_t cmd_at; /**< Command identifier; 0 = not known or not readable. */
    uint8_t match;  /**< Which of our addresses still agree with the octets so far. */
} zb_mac_rx_t;

/** Start a frame. cfg must stay valid and constant until zb_mac_rx_end. */
void zb_mac_rx_begin(zb_mac_rx_t *rx, const zb_mac_rx_cfg_t *cfg, uint8_t psdu_len);

/**
 * Next PSDU octet, in order, from octet 0. The two FCS octets may be passed too and are
 * ignored. HOT: under 2 us per call, plus one source-match lookup per frame (done when the source
 * address of a command completes; not repeated at the identifier).
 * Decisions must settle at the earliest octet that determines them; in particular:
 *   accept = NO, ack = NO  as soon as any rule above excludes the frame (e.g. at the
 *                          destination PAN);
 *   ack = YES              at the last destination octet (index 6 short, 12 extended);
 *   fp_final               at the FCF for data frames, at the command identifier for commands.
 * "Earliest" is meant per octet: what the frame type or the ACK-request bit excludes settles at
 * octet 0, and a PAN id or address that is not ours at its first octet that differs.
 * @return true if any field of rx->v changed with this octet
 */
bool zb_mac_rx_byte(zb_mac_rx_t *rx, uint8_t octet);

/**
 * End of frame. Settles everything: afterwards accept and ack are YES or NO and fp_final is
 * true. With fcs_ok == false both are NO and is_ack is false.
 */
const zb_mac_verdict_t *zb_mac_rx_end(zb_mac_rx_t *rx, bool fcs_ok);

/** Build an immediate ACK including its FCS: { 0x02 | fp << 4, 0x00, seq, fcs_lo, fcs_hi }. */
void zb_mac_build_ack(uint8_t out[ZB_ACK_LEN], uint8_t seq, bool frame_pending);

/** Convenience for tests, TX and the simulator: parse a complete PSDU's header. No filtering.
 *  @return true if the header is well formed; hdr->have lists what is valid either way */
bool zb_mac_parse(zb_mac_hdr_t *hdr, const uint8_t *psdu, uint8_t len);

#endif /* ZB_MAC_RX_H */
