// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Radio frames into the receive path of zb_mac: frame check, header parser, address filter, acknowledgement
 * decision, source match, ACK builder. This is what anybody within radio range reaches without pairing.
 *
 * Input: one octet of receiver settings, one of source-match settings, then frames, one after the other:
 *   length octet (as in the PHR; 0..127, the rest is reduced), control octet, PSDU octets.
 *   control: bit 0 write a good FCS, bit 1 the frame ends early (ABORT) after the octets in the next octet
 *
 * Checks: the sanitizers; the rules of zb_mac_rx.h that hold for every frame (a decision that is made is never
 * taken back); and the verdict and header against the whole-frame model of the unit tests, zb_mac/mac_model.c.
 */
#include "fuzz.h"
#include "mac_model.h"
#include "zb_mac_rx.h"

#define PAN 0x1062u
#define EXT UINT64_C(0x00124B0001020304)
#define CHILD UINT64_C(0x00158D0003A1B2C3)

static bool same(const zb_mac_verdict_t *a, const zb_mac_verdict_t *b)
{
    return a->accept == b->accept && a->ack == b->ack && a->fp == b->fp &&
           a->fp_final == b->fp_final && a->is_ack == b->is_ack;
}

static void check_header(const zb_mac_hdr_t *h, const zb_mac_hdr_t *want)
{
    FUZZ_CHECK(h->type == want->type && h->version == want->version);
    FUZZ_CHECK(h->security == want->security && h->ack_request == want->ack_request);
    FUZZ_CHECK(h->frame_pending == want->frame_pending);
    FUZZ_CHECK(h->dst_mode == want->dst_mode && h->src_mode == want->src_mode);
    FUZZ_CHECK(h->dst_pan == want->dst_pan && h->src_pan == want->src_pan);
    FUZZ_CHECK(h->dst_short == want->dst_short && h->src_short == want->src_short);
    FUZZ_CHECK(h->dst_ext == want->dst_ext && h->src_ext == want->src_ext);
    FUZZ_CHECK(h->hdr_len == want->hdr_len);
}

static void one_frame(const zb_mac_rx_cfg_t *cfg, const uint8_t *psdu, uint8_t len, unsigned stop)
{
    zb_mac_rx_t rx;
    memset(&rx, 0xA5, sizeof rx); /* the frame before must not matter */
    zb_mac_rx_begin(&rx, cfg, len);
    for (unsigned i = 0; i < len && i < stop; i++) {
        const zb_mac_verdict_t old = rx.v;
        const bool changed = zb_mac_rx_byte(&rx, psdu[i]);
        FUZZ_CHECK(changed != same(&old, &rx.v));
        FUZZ_CHECK(old.accept == ZB_DECISION_PENDING || old.accept == rx.v.accept);
        FUZZ_CHECK(old.ack == ZB_DECISION_PENDING || old.ack == rx.v.ack);
        FUZZ_CHECK(!old.fp_final || (rx.v.fp_final && old.fp == rx.v.fp));
        if (rx.v.ack == ZB_DECISION_YES)
            FUZZ_CHECK((rx.hdr.have & ZB_HAVE_SEQ) && rx.v.accept == ZB_DECISION_YES);
        if (rx.v.ack == ZB_DECISION_NO)
            FUZZ_CHECK(!rx.v.fp && rx.v.fp_final);
    }
    if (stop < len)
        return; /* ABORT: the caller forgets the frame */

    const bool fcs_ok = zb_fcs16(psdu, len) == 0;
    const zb_mac_verdict_t before = rx.v;
    const zb_mac_verdict_t v = *zb_mac_rx_end(&rx, fcs_ok);
    if (!fcs_ok) {
        FUZZ_CHECK(v.accept == ZB_DECISION_NO && v.ack == ZB_DECISION_NO && !v.is_ack && !v.fp);
        return;
    }
    if (len >= 4)
        FUZZ_CHECK(same(&before, &v)); /* END only confirms */

    mac_model_t m;
    mac_model(&m, cfg, psdu, len);
    FUZZ_CHECK((v.accept == ZB_DECISION_YES) == m.accept && v.accept != ZB_DECISION_PENDING);
    FUZZ_CHECK((v.ack == ZB_DECISION_YES) == m.ack && v.ack != ZB_DECISION_PENDING);
    FUZZ_CHECK(v.fp == m.fp && v.fp_final && v.is_ack == m.is_ack);
    if (m.well_formed)
        check_header(&rx.hdr, &m.hdr);

    zb_mac_hdr_t h;
    FUZZ_CHECK(zb_mac_parse(&h, psdu, len) == m.well_formed);
    if (m.well_formed) {
        check_header(&h, &m.hdr);
        FUZZ_CHECK(((h.have & ZB_HAVE_CMD) != 0) == m.has_cmd);
        FUZZ_CHECK(!m.has_cmd || (h.cmd == m.hdr.cmd && h.aux_len == m.hdr.aux_len));
    }
    if (v.ack == ZB_DECISION_YES) {
        uint8_t *ack = fuzz_alloc(ZB_ACK_LEN);
        zb_mac_build_ack(ack, rx.hdr.seq, v.fp);
        FUZZ_CHECK(zb_fcs16(ack, ZB_ACK_LEN) == 0 && ack[2] == psdu[2]);
        free(ack);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static zb_srcmatch_t match;
    fuzz_in_t in = {data, size};
    const uint8_t set = fuzz_u8(&in), table = fuzz_u8(&in);
    zb_srcmatch_init(&match);
    const zb_mac_rx_cfg_t cfg = {
        .rx_on = !(set & 1u),
        .promisc = (rcp_promisc_t)((set >> 1 & 3u) % 3u),
        .pan_id = set & 8u ? 0xFFFFu : PAN,
        .short_addr = set & 16u ? 0xFFFEu : set & 32u ? 0xFFFFu : 0x0000u,
        .ext_addr = set & 64u ? 0 : EXT,
        .srcmatch = &match,
    };
    /* Tables with the child of the seeds in them, in the middle of others, up to full. */
    const size_t others = (table >> 2) % RCP_SRC_MATCH_MAX;
    uint16_t shorts[RCP_SRC_MATCH_MAX];
    uint64_t exts[RCP_SRC_MATCH_MAX];
    for (size_t i = 0; i <= others; i++) {
        shorts[i] = i == others / 2 ? 0x1234u : (uint16_t)(0x2000u + i);
        exts[i] = i == others / 2 ? CHILD : EXT + 1u + i;
    }
    zb_srcmatch_enable(&match, table & 1u);
    if (table & 2u) {
        FUZZ_CHECK(zb_srcmatch_update_short(&match, RCP_SRC_MATCH_REPLACE, shorts, others + 1) == RCP_OK);
        FUZZ_CHECK(zb_srcmatch_update_ext(&match, RCP_SRC_MATCH_REPLACE, exts, others + 1) == RCP_OK);
        /* One more address fits unless the table is full. The model asks the same tables. */
        const uint16_t one_short = 0x1FFFu;
        const uint64_t one_ext = EXT + 0x1000u;
        const rcp_err_t want = others + 1 == RCP_SRC_MATCH_MAX ? RCP_ERR_NO_MEM : RCP_OK;
        FUZZ_CHECK(zb_srcmatch_update_short(&match, RCP_SRC_MATCH_ADD, &one_short, 1) == want);
        FUZZ_CHECK(zb_srcmatch_update_ext(&match, RCP_SRC_MATCH_ADD, &one_ext, 1) == want);
    }

    while (in.left) {
        const uint8_t len = fuzz_u8(&in) & 0x7Fu, control = fuzz_u8(&in);
        const unsigned stop = control & 2u ? fuzz_u8(&in) : 255u;
        uint8_t *psdu = fuzz_alloc(len);
        fuzz_bytes(&in, psdu, len);
        if ((control & 1u) && len >= ZB_FCS_LEN)
            zb_psdu_set_fcs(psdu, len);
        one_frame(&cfg, psdu, len, stop);
        free(psdu);
    }
    return 0;
}
