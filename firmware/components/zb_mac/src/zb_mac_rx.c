// SPDX-License-Identifier: AGPL-3.0-or-later
/* Incremental MAC header parser, address filter, ACK decision. Contract: zb_mac_rx.h. */
#include "zb_mac_rx.h"

#include <string.h>

/* Bits of zb_mac_rx_t.match. */
#define MATCH_PAN_OWN 1u
#define MATCH_PAN_ALL 2u /* 0xFFFF */
#define MATCH_DST_OWN 4u
#define MATCH_DST_ALL 8u /* 0xFFFF, short addresses only */
#define MATCH_PAN (MATCH_PAN_OWN | MATCH_PAN_ALL)
#define MATCH_DST (MATCH_DST_OWN | MATCH_DST_ALL)

static uint8_t addr_size(uint8_t mode)
{
    return mode == ZB_MAC_ADDR_EXT ? 8 : mode == ZB_MAC_ADDR_SHORT ? 2 : 0;
}

static uint8_t octet_of(uint64_t value, unsigned index) { return (uint8_t)(value >> (8u * index)); }

/* ---- parser ----------------------------------------------------------------------------- */

/** Second FCF octet: everything about the layout is known from here on. */
static void parse_fcf_high(zb_mac_rx_t *rx, uint8_t octet)
{
    zb_mac_hdr_t *const h = &rx->hdr;
    h->dst_mode = (octet >> 2) & 3u;
    h->version = (octet >> 4) & 3u;
    h->src_mode = (octet >> 6) & 3u;
    h->have |= ZB_HAVE_FCF;

    const bool dst = h->dst_mode != ZB_MAC_ADDR_NONE;
    const bool src = h->src_mode != ZB_MAC_ADDR_NONE;
    h->dst_pan_present = dst;
    h->src_pan_present = src && !h->pan_compression;
    if (h->version == 2) {
        const bool both_ext = h->dst_mode == ZB_MAC_ADDR_EXT && h->src_mode == ZB_MAC_ADDR_EXT;
        if (both_ext)
            h->src_pan_present = false;
        if (both_ext || (dst && !src))
            h->dst_pan_present = !h->pan_compression;
        else if (!dst && !src)
            h->dst_pan_present = h->pan_compression;
    }

    const bool seq = !(h->version == 2 && (octet & 1u));
    rx->dst_pan_at = seq ? 3 : 2;
    rx->dst_at = (uint8_t)(rx->dst_pan_at + (h->dst_pan_present ? 2 : 0));
    rx->src_pan_at = (uint8_t)(rx->dst_at + addr_size(h->dst_mode));
    rx->src_at = (uint8_t)(rx->src_pan_at + (h->src_pan_present ? 2 : 0));
    h->hdr_len = (uint8_t)(rx->src_at + addr_size(h->src_mode));

    if (h->type > ZB_MAC_TYPE_COMMAND || h->version == 3 || h->dst_mode == 1 || h->src_mode == 1 ||
        h->hdr_len + ZB_FCS_LEN > rx->len) {
        h->have |= ZB_HAVE_ERROR;
        return;
    }
    /* For a secured version 1 command, cmd_at first points to its security control octet. */
    const bool readable = h->version == 1 || (h->version == 0 && !h->security);
    if (h->type == ZB_MAC_TYPE_COMMAND && readable && h->hdr_len + ZB_FCS_LEN < rx->len)
        rx->cmd_at = h->hdr_len;
}

/** Octet at position p >= 2, up to the end of the addresses. */
static void parse_field(zb_mac_rx_t *rx, uint8_t p, uint8_t octet)
{
    zb_mac_hdr_t *const h = &rx->hdr;
    if (p < rx->dst_pan_at) {
        h->seq = octet;
        h->have |= ZB_HAVE_SEQ;
    } else if (p < rx->dst_at) {
        h->dst_pan = (uint16_t)(p == rx->dst_pan_at ? octet : h->dst_pan | octet << 8);
        if (!h->src_pan_present)
            h->src_pan = h->dst_pan;
    } else if (p < rx->src_pan_at) {
        if (h->dst_mode == ZB_MAC_ADDR_SHORT)
            h->dst_short |= (uint16_t)(octet << (8 * (p - rx->dst_at)));
        else
            h->dst_ext |= (uint64_t)octet << (8 * (p - rx->dst_at));
    } else if (p < rx->src_at) {
        h->src_pan = (uint16_t)(p == rx->src_pan_at ? octet : h->src_pan | octet << 8);
    } else if (h->src_mode == ZB_MAC_ADDR_SHORT) {
        h->src_short |= (uint16_t)(octet << (8 * (p - rx->src_at)));
    } else {
        h->src_ext |= (uint64_t)octet << (8 * (p - rx->src_at));
    }
}

/** Octet at position cmd_at: the command identifier, or the security control octet before it. */
static void parse_command(zb_mac_rx_t *rx, uint8_t octet)
{
    zb_mac_hdr_t *const h = &rx->hdr;
    if (h->security && h->aux_len == 0) {
        const uint8_t key_id_mode = (octet >> 3) & 3u;
        h->aux_len = (uint8_t)(5u + (key_id_mode ? 4u * key_id_mode - 3u : 0u));
        const unsigned at = (unsigned)h->hdr_len + h->aux_len;
        rx->cmd_at = at + ZB_FCS_LEN < rx->len ? (uint8_t)at : 0;
    } else {
        h->cmd = octet;
        h->have |= ZB_HAVE_CMD;
    }
}

/** Consume one octet; returns its position, or -1 if it is not part of the header and body. */
static int parse_octet(zb_mac_rx_t *rx, uint8_t octet)
{
    zb_mac_hdr_t *const h = &rx->hdr;
    const uint8_t p = rx->pos;
    if (p + ZB_FCS_LEN >= rx->len)
        return -1;
    rx->pos++;
    if (p == 0) {
        h->type = octet & 7u;
        h->security = octet & 0x08u;
        h->frame_pending = octet & 0x10u;
        h->ack_request = octet & 0x20u;
        h->pan_compression = octet & 0x40u;
        return p;
    }
    if (h->have & ZB_HAVE_ERROR)
        return p;
    if (p == 1)
        parse_fcf_high(rx, octet);
    else if (p < h->hdr_len)
        parse_field(rx, p, octet);
    else if (p == rx->cmd_at)
        parse_command(rx, octet);
    else
        return p;

    if (!(h->have & ZB_HAVE_ERROR)) {
        /* Position 1 completes fields that are absent; the sequence number may still follow. */
        const uint8_t next = p == 1 ? rx->dst_pan_at : rx->pos;
        if (next >= rx->src_pan_at)
            h->have |= ZB_HAVE_DST;
        if (next >= h->hdr_len)
            h->have |= ZB_HAVE_SRC;
    }
    return p;
}

static void parse_begin(zb_mac_rx_t *rx, uint8_t len)
{
    memset(rx, 0, sizeof *rx);
    rx->len = len;
    rx->hdr.dst_pan = ZB_MAC_BROADCAST;
    rx->hdr.src_pan = ZB_MAC_BROADCAST;
    if (len < 2u + ZB_FCS_LEN) /* not even an FCF */
        rx->hdr.have = ZB_HAVE_ERROR;
}

bool zb_mac_parse(zb_mac_hdr_t *hdr, const uint8_t *psdu, uint8_t len)
{
    zb_mac_rx_t rx;
    parse_begin(&rx, len);
    for (uint8_t i = 0; i + ZB_FCS_LEN < len; i++) {
        (void)parse_octet(&rx, psdu[i]);
        if (rx.hdr.have & (ZB_HAVE_ERROR | ZB_HAVE_CMD))
            break;
    }
    *hdr = rx.hdr;
    return !(rx.hdr.have & ZB_HAVE_ERROR);
}

/* ---- filter and ACK decision ------------------------------------------------------------ */

/** No ACK for this frame, hence no pending bit either. */
static void no_ack(zb_mac_verdict_t *v)
{
    v->ack = ZB_DECISION_NO;
    v->fp = false;
    v->fp_final = true;
}

static void reject(zb_mac_verdict_t *v)
{
    v->accept = ZB_DECISION_NO;
    no_ack(v);
}

/** Position 0: receiver settings, frame type and ACK-request bit. */
static void judge_type(zb_mac_rx_t *rx)
{
    const zb_mac_hdr_t *const h = &rx->hdr;
    zb_mac_verdict_t *const v = &rx->v;
    if (!rx->cfg->rx_on) {
        reject(v);
    } else if (rx->cfg->promisc != RCP_PROMISC_OFF) {
        v->accept = ZB_DECISION_YES;
        no_ack(v);
    } else if ((h->have & ZB_HAVE_ERROR) || h->type == ZB_MAC_TYPE_ACK ||
               h->type > ZB_MAC_TYPE_COMMAND) {
        reject(v);
    } else if (h->type == ZB_MAC_TYPE_BEACON || !h->ack_request) {
        no_ack(v);
    } else if (h->type == ZB_MAC_TYPE_COMMAND) {
        v->fp = true;
    } else {
        v->fp_final = true;
    }
}

/** Position 1: layout known. */
static void judge_layout(zb_mac_rx_t *rx)
{
    const zb_mac_rx_cfg_t *const cfg = rx->cfg;
    const zb_mac_hdr_t *const h = &rx->hdr;
    zb_mac_verdict_t *const v = &rx->v;
    if (h->have & ZB_HAVE_ERROR) {
        reject(v);
        return;
    }
    if (h->type == ZB_MAC_TYPE_BEACON) {
        v->accept = ZB_DECISION_YES;
        return;
    }
    rx->match = MATCH_PAN;
    if (h->dst_mode == ZB_MAC_ADDR_NONE) {
        if (!h->src_pan_present)
            reject(v);
    } else if (h->dst_mode == ZB_MAC_ADDR_SHORT) {
        rx->match |= MATCH_DST_ALL;
        if (cfg->short_addr < 0xFFFEu)
            rx->match |= MATCH_DST_OWN;
    } else if (cfg->ext_addr != 0) {
        rx->match |= MATCH_DST_OWN;
    } else {
        reject(v);
    }
    if (h->version > 1 || !(rx->match & MATCH_DST_OWN))
        no_ack(v);
}

/** Positions 2 and up: compare PAN ids and destination octet by octet. */
static void judge_address(zb_mac_rx_t *rx, uint8_t p, uint8_t octet)
{
    const zb_mac_rx_cfg_t *const cfg = rx->cfg;
    const zb_mac_hdr_t *const h = &rx->hdr;
    zb_mac_verdict_t *const v = &rx->v;
    if (p < rx->dst_pan_at || p >= rx->src_at)
        return;
    if (p < rx->dst_at) {
        if (octet != octet_of(cfg->pan_id, (unsigned)(p - rx->dst_pan_at)))
            rx->match &= (uint8_t)~MATCH_PAN_OWN;
        if (octet != 0xFFu)
            rx->match &= (uint8_t)~MATCH_PAN_ALL;
        if (!(rx->match & MATCH_PAN))
            reject(v);
    } else if (p < rx->src_pan_at) {
        const uint64_t own = h->dst_mode == ZB_MAC_ADDR_SHORT ? cfg->short_addr : cfg->ext_addr;
        if (octet != octet_of(own, (unsigned)(p - rx->dst_at)))
            rx->match &= (uint8_t)~MATCH_DST_OWN;
        if (octet != 0xFFu)
            rx->match &= (uint8_t)~MATCH_DST_ALL;
        if (!(rx->match & MATCH_DST)) {
            reject(v);
        } else if (!(rx->match & MATCH_DST_OWN)) {
            no_ack(v);
        }
        if (v->accept == ZB_DECISION_PENDING && p + 1 == rx->src_pan_at) {
            v->accept = ZB_DECISION_YES;
            if (v->ack == ZB_DECISION_PENDING)
                v->ack = ZB_DECISION_YES;
        }
    } else if (h->dst_mode == ZB_MAC_ADDR_NONE) {
        if (octet != octet_of(cfg->pan_id, (unsigned)(p - rx->src_pan_at)))
            reject(v);
        else if (p + 1 == rx->src_at)
            v->accept = ZB_DECISION_YES;
    }
}

/** Frame-pending bit, while an ACK is still possible. new_have: have bits set by this octet. */
static void judge_pending(zb_mac_rx_t *rx, uint8_t new_have)
{
    const zb_mac_hdr_t *const h = &rx->hdr;
    zb_mac_verdict_t *const v = &rx->v;
    if (v->fp_final || !(h->have & ZB_HAVE_FCF))
        return;
    if (h->have & ZB_HAVE_CMD) {
        v->fp = v->fp && h->cmd == ZB_MAC_CMD_DATA_REQUEST;
        v->fp_final = true;
    } else if (rx->cmd_at == 0) { /* identifier not readable */
        v->fp = false;
        v->fp_final = true;
    } else if (new_have & ZB_HAVE_SRC) {
        zb_srcmatch_t *const m = rx->cfg->srcmatch;
        v->fp = h->src_mode == ZB_MAC_ADDR_SHORT ? zb_srcmatch_pending_short(m, h->src_short)
                : h->src_mode == ZB_MAC_ADDR_EXT ? zb_srcmatch_pending_ext(m, h->src_ext)
                                                 : zb_srcmatch_pending_none(m);
    }
}

void zb_mac_rx_begin(zb_mac_rx_t *rx, const zb_mac_rx_cfg_t *cfg, uint8_t psdu_len)
{
    parse_begin(rx, psdu_len);
    rx->cfg = cfg;
}

bool zb_mac_rx_byte(zb_mac_rx_t *rx, uint8_t octet)
{
    zb_mac_verdict_t *const v = &rx->v;
    const zb_mac_verdict_t old = *v;
    const uint8_t had = rx->hdr.have;

    const int p = parse_octet(rx, octet);
    if (p < 0)
        return false;
    if (p == 0)
        judge_type(rx);
    else if (v->accept == ZB_DECISION_PENDING && p == 1)
        judge_layout(rx);
    else if (v->accept == ZB_DECISION_PENDING)
        judge_address(rx, (uint8_t)p, octet);
    judge_pending(rx, rx->hdr.have & (uint8_t)~had);
    if (rx->hdr.type == ZB_MAC_TYPE_ACK && rx->len == ZB_ACK_LEN && (rx->hdr.have & ZB_HAVE_SEQ))
        v->is_ack = true;

    return v->accept != old.accept || v->ack != old.ack || v->fp != old.fp ||
           v->fp_final != old.fp_final || v->is_ack != old.is_ack;
}

const zb_mac_verdict_t *zb_mac_rx_end(zb_mac_rx_t *rx, bool fcs_ok)
{
    zb_mac_verdict_t *const v = &rx->v;
    if (!fcs_ok) {
        reject(v);
        v->is_ack = false;
        return v;
    }
    /* Only frames too short to hold an FCF are still undecided here. */
    if (v->accept == ZB_DECISION_PENDING)
        v->accept = rx->cfg->rx_on && rx->cfg->promisc != RCP_PROMISC_OFF ? ZB_DECISION_YES
                                                                          : ZB_DECISION_NO;
    if (v->ack != ZB_DECISION_YES)
        no_ack(v);
    if (!v->fp_final) {
        v->fp = false;
        v->fp_final = true;
    }
    return v;
}

void zb_mac_build_ack(uint8_t out[ZB_ACK_LEN], uint8_t seq, bool frame_pending)
{
    out[0] = frame_pending ? 0x12 : 0x02;
    out[1] = 0;
    out[2] = seq;
    zb_psdu_set_fcs(out, ZB_ACK_LEN);
}
