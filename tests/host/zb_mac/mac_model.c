// SPDX-License-Identifier: AGPL-3.0-or-later
#include "mac_model.h"

#include <string.h>

mac_pans_t mac_model_pans(unsigned version, unsigned dst_mode, unsigned src_mode, bool compression)
{
    /* IEEE 802.15.4-2015 Table 7-2, as {dst PAN, src PAN} for compression 0 and 1. */
    static const mac_pans_t v2[3][3][2] = {
        /* dst none  */ {{{0, 0}, {1, 0}}, {{0, 1}, {0, 0}}, {{0, 1}, {0, 0}}},
        /* dst short */ {{{1, 0}, {0, 0}}, {{1, 1}, {1, 0}}, {{1, 1}, {1, 0}}},
        /* dst ext   */ {{{1, 0}, {0, 0}}, {{1, 1}, {1, 0}}, {{1, 0}, {0, 0}}},
    };
    if (version == 2)
        return v2[dst_mode ? dst_mode - 1 : 0][src_mode ? src_mode - 1 : 0][compression];
    return (mac_pans_t){dst_mode != 0, src_mode != 0 && !compression};
}

typedef struct {
    const uint8_t *p;
    unsigned at, end;
} cursor_t;

static uint64_t take(cursor_t *c, unsigned n)
{
    uint64_t x = 0;
    for (unsigned i = 0; i < n && c->at + i < c->end; i++)
        x |= (uint64_t)c->p[c->at + i] << (8 * i);
    c->at += n;
    return x;
}

static unsigned size_of(unsigned mode) { return mode == 3 ? 8 : mode == 2 ? 2 : 0; }

void mac_model(mac_model_t *m, const zb_mac_rx_cfg_t *cfg, const uint8_t *psdu, uint8_t len)
{
    memset(m, 0, sizeof *m);
    const bool promisc = cfg->promisc != RCP_PROMISC_OFF;
    m->accept = cfg->rx_on && promisc;
    if (len < 4)
        return;

    cursor_t c = {psdu, 0, len - 2u};
    const unsigned fcf = (unsigned)take(&c, 2);
    zb_mac_hdr_t *const h = &m->hdr;
    h->type = fcf & 7;
    h->security = (fcf >> 3) & 1;
    h->frame_pending = (fcf >> 4) & 1;
    h->ack_request = (fcf >> 5) & 1;
    h->pan_compression = (fcf >> 6) & 1;
    h->dst_mode = (fcf >> 10) & 3;
    h->version = (fcf >> 12) & 3;
    h->src_mode = (fcf >> 14) & 3;
    if (h->type > 3 || h->version == 3 || h->dst_mode == 1 || h->src_mode == 1)
        return;

    const mac_pans_t pans =
        mac_model_pans(h->version, h->dst_mode, h->src_mode, h->pan_compression);
    h->dst_pan_present = pans.dst;
    h->src_pan_present = pans.src;
    m->has_seq = !(h->version == 2 && (fcf & 0x100));
    if (m->has_seq)
        h->seq = (uint8_t)take(&c, 1);
    h->dst_pan = pans.dst ? (uint16_t)take(&c, 2) : 0xFFFF;
    const uint64_t dst = take(&c, size_of(h->dst_mode));
    if (h->dst_mode == 2)
        h->dst_short = (uint16_t)dst;
    else
        h->dst_ext = dst;
    m->dst_end = (uint8_t)c.at;
    h->src_pan = pans.src ? (uint16_t)take(&c, 2) : h->dst_pan;
    const uint64_t src = take(&c, size_of(h->src_mode));
    if (h->src_mode == 2)
        h->src_short = (uint16_t)src;
    else
        h->src_ext = src;
    m->src_end = h->hdr_len = (uint8_t)c.at;
    if (c.at > c.end)
        return;
    m->well_formed = true;
    m->is_ack = h->type == 2 && len == 5 && m->has_seq;

    if (h->type == 3 && (h->version == 1 || (h->version == 0 && !h->security))) {
        unsigned aux = 0;
        if (h->security) {
            const unsigned mode = ((unsigned)take(&c, 1) >> 3) & 3;
            aux = mode == 0 ? 5 : mode == 1 ? 6 : mode == 2 ? 10 : 14;
            c.at += aux - 1;
        }
        if (c.at < c.end) {
            m->has_cmd = true;
            m->cmd_at = (uint8_t)c.at;
            h->aux_len = (uint8_t)aux;
            h->cmd = psdu[c.at];
        }
    }

    if (!cfg->rx_on || promisc || h->type == 2)
        return;
    bool unicast = false;
    if (h->type == 0) {
        m->accept = true;
    } else if (h->dst_mode == 0) {
        m->accept = pans.src && h->src_pan == cfg->pan_id;
    } else {
        const bool pan_ok = !pans.dst || h->dst_pan == cfg->pan_id || h->dst_pan == 0xFFFF;
        unicast = h->dst_mode == 2 ? h->dst_short == cfg->short_addr && cfg->short_addr < 0xFFFE
                                   : h->dst_ext == cfg->ext_addr && cfg->ext_addr != 0;
        m->accept = pan_ok && (unicast || (h->dst_mode == 2 && h->dst_short == 0xFFFF));
    }
    m->ack = m->accept && unicast && h->ack_request && h->version < 2;
    if (m->ack && m->has_cmd && h->cmd == 4)
        m->fp = h->src_mode == 2   ? zb_srcmatch_pending_short(cfg->srcmatch, h->src_short)
                : h->src_mode == 3 ? zb_srcmatch_pending_ext(cfg->srcmatch, h->src_ext)
                                   : zb_srcmatch_pending_none(cfg->srcmatch);
}

static unsigned put(uint8_t *out, uint64_t x, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        out[i] = (uint8_t)(x >> (8 * i));
    return n;
}

unsigned mac_build(uint8_t *out, uint16_t fcf, uint8_t seq, const mac_addrs_t *a)
{
    const unsigned dm = (fcf >> 10) & 3, ver = (fcf >> 12) & 3, sm = (fcf >> 14) & 3;
    const mac_pans_t pans = mac_model_pans(ver, dm, sm, fcf & 0x40);
    unsigned n = put(out, fcf, 2);
    if (!(ver == 2 && (fcf & 0x100)))
        out[n++] = seq;
    if (pans.dst)
        n += put(out + n, a->dst_pan, 2);
    n += put(out + n, dm == 3 ? a->dst_ext : a->dst_short, size_of(dm));
    if (pans.src)
        n += put(out + n, a->src_pan, 2);
    n += put(out + n, sm == 3 ? a->src_ext : a->src_short, size_of(sm));
    return n;
}
