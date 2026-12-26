// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * mac_model.h - whole-frame reference model of the rules in zb_mac_rx.h, for the tests only.
 * Written from the header text with a cursor over the complete frame, deliberately unlike the
 * incremental implementation, so that the two can be compared on arbitrary octets.
 */
#ifndef MAC_MODEL_H
#define MAC_MODEL_H

#include "zb_mac_rx.h"

typedef struct {
    bool well_formed;
    bool accept, ack, fp, is_ack; /**< Final verdict for a good FCS. */
    bool has_seq, has_cmd;
    uint8_t dst_end, src_end; /**< Octets up to the end of the destination / source fields. */
    uint8_t cmd_at;
    zb_mac_hdr_t hdr;         /**< All fields but have. */
} mac_model_t;

/** Which PAN ids a version 2 frame has: row = dst none/short/ext * 3 + src none/short/ext. */
typedef struct {
    bool dst, src;
} mac_pans_t;
mac_pans_t mac_model_pans(unsigned version, unsigned dst_mode, unsigned src_mode, bool compression);

/** srcmatch is only used through the zb_srcmatch_pending_* functions. */
void mac_model(mac_model_t *m, const zb_mac_rx_cfg_t *cfg, const uint8_t *psdu, uint8_t len);

/** Address fields for mac_build. */
typedef struct {
    uint16_t dst_pan, src_pan, dst_short, src_short;
    uint64_t dst_ext, src_ext;
} mac_addrs_t;

/** Write FCF, sequence number and addresses; returns the header length. */
unsigned mac_build(uint8_t *out, uint16_t fcf, uint8_t seq, const mac_addrs_t *a);

#endif
