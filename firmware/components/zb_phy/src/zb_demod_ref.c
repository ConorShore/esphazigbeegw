// SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
/*
 * zb_demod_ref.c - the reference receiver behind the zb_demod.h interface. Compiled only with
 * -DZB_DEMOD_VARIANT=0 (and into tests/host/zb_phy/bench); the product uses zb_demod.c.
 *
 * A faithful port of `live::Stream` from daniloc/esp32s3-zigbee-sdr src/live.h (commit c87432a),
 * MIT License, Copyright (c) 2026 Danilo Campos: every second sample, two half-chip phases, hard
 * differential chip decisions, a free-running chip clock and the original thresholds. Only the
 * shell is new: arbitrary run lengths, sample positions, events, gaps, a popcount-free table
 * build. It does NOT meet the tolerance and noise requirements of zb_demod.h.
 */
#include "zb_demod_variant.h"

#if ZB_DEMOD_VARIANT == ZB_DEMOD_VARIANT_REFERENCE

#include <string.h>

typedef struct {
    uint32_t reg[2], polarity;
    uint32_t pos;       /* half-pairs of samples (chips) seen */
    uint32_t next;      /* chip count at which the current symbol ends; 0 = searching */
    int32_t nibble, zeros, phase;
    int32_t old_i, old_q, mid_i, mid_q, tail_i, tail_q;
    uint32_t lo, crc, len, quality;
    uint32_t chip_pos;  /* sample position of the next chip's first sample */
    uint32_t expect;    /* first_sample expected in the next call */
    uint32_t last_good; /* end of the last good octet */
    uint32_t fill;
    bool started, in_frame;
    uint32_t carry[8];
    uint32_t code[16];
    uint8_t pop[256], prefix[4096];
} ref_t;

_Static_assert(sizeof(ref_t) <= sizeof((zb_demod_t *)0)->priv, "ZB_DEMOD_PRIV_WORDS too small");

static ref_t *priv(zb_demod_t *d) { return (ref_t *)(void *)d->priv; }
static const ref_t *cpriv(const zb_demod_t *d) { return (const ref_t *)(const void *)d->priv; }

ZB_ALWAYS_INLINE int32_t distance(const ref_t *s, uint32_t x)
{
    return s->pop[x & 255u] + s->pop[(x >> 8) & 255u] + s->pop[(x >> 16) & 255u] +
           s->pop[(x >> 24) & 127u];
}

static void idle(ref_t *s)
{
    s->next = 0;
    s->zeros = 0;
    s->nibble = -4;
    s->crc = 0;
    s->quality = 0;
    s->len = 0;
    s->in_frame = false;
}

/** Sample position of the nominal end of the symbol whose last chip was just taken in. */
static uint32_t boundary(const ref_t *s) { return s->chip_pos - (s->phase ? 8u : 4u); }

static bool emit(zb_demod_t *d, zb_demod_event_t *ev) { return d->cb(d->cb_ctx, ev); }

static bool abort_frame(zb_demod_t *d, zb_demod_abort_t reason)
{
    ref_t *const s = priv(d);
    zb_demod_event_t ev = {.kind = ZB_DEMOD_EV_ABORT, .sample = s->last_good, .reason = reason,
                           .len = (uint8_t)s->len};
    idle(s);
    d->stats.aborted++;
    return emit(d, &ev);
}

/** One symbol (or a preamble candidate) is complete. Returns the callback's verdict. */
static bool consume(zb_demod_t *d)
{
    ref_t *const s = priv(d);
    if (!s->next) {
        const int32_t a = distance(s, s->reg[0] ^ s->code[0]);
        const int32_t b = distance(s, s->reg[1] ^ s->code[0]);
        const int32_t ea = a > 15 ? 31 - a : a, eb = b > 15 ? 31 - b : b;
        if (ea > 4 && eb > 4)
            return true;
        s->phase = eb < ea;
        s->polarity = (s->phase ? b : a) > 15 ? ~0u : 0u;
        s->next = s->pos + 32u;
        s->zeros = 1;
        d->stats.sync++;
        return true;
    }
    const uint32_t w = s->reg[s->phase] ^ s->polarity;
    s->next += 32u;
    int32_t dist = distance(s, w ^ s->code[0]);
    if (s->nibble == -4 && dist <= 8 && s->zeros <= 8) {
        if (distance(s, s->reg[1 - s->phase] ^ s->polarity ^ s->code[0]) < dist)
            s->phase = 1 - s->phase;
        ++s->zeros;
        return true;
    }
    uint32_t best = 0;
    for (uint32_t k = 1; k < 16u; k++) {
        const int32_t e = distance(s, w ^ s->code[k]);
        if (e < dist) {
            dist = e;
            best = k;
        }
    }
    if ((s->nibble == -4 && (s->zeros < 2 || best != 7u || dist > 7)) ||
        (s->nibble == -3 && (best != 10u || dist > 7))) {
        idle(s);
        return true;
    }
    const int32_t nibble = s->nibble++;
    zb_demod_event_t ev = {.sample = boundary(s)};
    if (nibble == -3) {
        d->stats.sfd++;
        s->in_frame = true;
        s->last_good = ev.sample;
        ev.kind = ZB_DEMOD_EV_SFD;
        return emit(d, &ev);
    }
    if (!(nibble & 1)) {
        s->lo = best;
        if (nibble >= 0)
            s->quality += (uint32_t)dist;
        return true;
    }
    const uint8_t octet = (uint8_t)(s->lo + (best << 4));
    if (nibble == -1) {
        if (octet < ZB_PSDU_MIN || octet > ZB_PSDU_MAX)
            return abort_frame(d, ZB_DEMOD_ABORT_BAD_PHR);
        s->len = octet;
        s->last_good = ev.sample;
        ev.kind = ZB_DEMOD_EV_PHR;
        ev.len = octet;
        ev.psdu = d->psdu;
        return emit(d, &ev);
    }
    if (nibble < 0)
        return true;
    s->quality += (uint32_t)dist;
    s->last_good = ev.sample;
    const uint32_t index = (uint32_t)nibble / 2u;
    d->psdu[index] = octet;
    s->crc = zb_crc16_update((uint16_t)s->crc, octet);
    ev.kind = ZB_DEMOD_EV_BYTE;
    ev.len = (uint8_t)s->len;
    ev.index = (uint8_t)index;
    ev.value = octet;
    ev.psdu = d->psdu;
    const bool go_on = emit(d, &ev);
    if (index + 1u != s->len)
        return go_on;
    ev.kind = ZB_DEMOD_EV_END;
    ev.index = 0;
    ev.value = 0;
    ev.fcs_ok = s->crc == 0u;
    ev.chip_err_x16 = (uint16_t)(s->quality * 8u / s->len);
    ev.lqi = zb_lqi_from_chip_err(ev.chip_err_x16);
    if (ev.fcs_ok)
        d->stats.good++;
    else
        d->stats.bad_fcs++;
    idle(s);
    return emit(d, &ev) && go_on;
}

/** Take in the eight samples of one chip. */
ZB_ALWAYS_INLINE bool chip(zb_demod_t *d, ref_t *s, const uint32_t *x)
{
    const int32_t a = zb_port_rx_i(x[0]) + zb_port_rx_i(x[2]);
    const int32_t b = zb_port_rx_q(x[0]) + zb_port_rx_q(x[2]);
    const int32_t c = zb_port_rx_i(x[4]) + zb_port_rx_i(x[6]);
    const int32_t e = zb_port_rx_q(x[4]) + zb_port_rx_q(x[6]);
    const int32_t i = a + c, q = b + e, u = a + s->tail_i, v = b + s->tail_q;
    s->reg[0] = s->reg[0] * 2u + (s->old_i * q > s->old_q * i);
    s->reg[1] = s->reg[1] * 2u + (s->mid_i * v > s->mid_q * u);
    s->old_i = i;
    s->old_q = q;
    s->mid_i = u;
    s->mid_q = v;
    s->tail_i = c;
    s->tail_q = e;
    s->chip_pos += 8u;
    ++s->pos;
    if (s->next ? s->pos == s->next : s->prefix[s->reg[0] & 4095u] | s->prefix[s->reg[1] & 4095u])
        return consume(d);
    return true;
}

static uint32_t run(zb_demod_t *d, const uint32_t *words, uint32_t n)
{
    ref_t *const s = priv(d);
    const uint32_t *w = words, *const end = words + n;
    while (w != end) {
        if (s->fill || end - w < 8) {
            s->carry[s->fill++] = *w++;
            if (s->fill == 8u) {
                s->fill = 0;
                if (!chip(d, s, s->carry))
                    break;
            }
        } else {
            w += 8;
            if (!chip(d, s, w - 8))
                break;
        }
    }
    return (uint32_t)(w - words);
}

static void restart(ref_t *s)
{
    memset(s, 0, offsetof(ref_t, code));
    idle(s);
}

void zb_demod_init(zb_demod_t *d, zb_demod_cb_t cb, void *cb_ctx)
{
    memset(d, 0, sizeof *d);
    d->cb = cb;
    d->cb_ctx = cb_ctx;
    ref_t *const s = priv(d);
    for (uint32_t k = 1; k < 256u; k++)
        s->pop[k] = (uint8_t)(s->pop[k >> 1] + (k & 1u));
    for (unsigned k = 0; k < 16u; k++)
        s->code[k] = zb_transition_code(k);
    for (uint32_t k = 0; k < 4096u; k++) {
        const int32_t e = distance(s, (k ^ s->code[0]) & 4095u);
        s->prefix[k] = e <= 2 || e >= 10;
    }
    restart(s);
}

void zb_demod_reset(zb_demod_t *d)
{
    ref_t *const s = priv(d);
    if (s->in_frame)
        (void)abort_frame(d, ZB_DEMOD_ABORT_RESET);
    restart(s);
}

uint32_t zb_demod_feed(zb_demod_t *d, const uint32_t *words, uint32_t n, uint32_t first_sample)
{
    ref_t *const s = priv(d);
    if (!n)
        return 0;
    if (s->started && first_sample != s->expect) {
        const uint32_t gap = first_sample - s->expect;
        if (gap > 16u) {
            const bool go_on = !s->in_frame || abort_frame(d, ZB_DEMOD_ABORT_GAP);
            restart(s);
            if (!go_on)
                return 0;
        } else {
            static const uint32_t nothing[16];
            const uint32_t used = run(d, nothing, gap);
            s->expect += used;
            if (used != gap)
                return 0;
        }
    }
    if (!s->started) {
        s->started = true;
        s->chip_pos = first_sample;
    }
    const uint32_t used = run(d, words, n);
    s->expect = first_sample + used;
    return used;
}

bool zb_demod_in_frame(const zb_demod_t *d) { return cpriv(d)->in_frame; }

bool zb_demod_frame_end(const zb_demod_t *d, uint32_t *end_sample)
{
    const ref_t *const s = cpriv(d);
    if (!s->in_frame || !s->len)
        return false;
    const uint32_t symbols = 2u * s->len - (uint32_t)s->nibble; /* still to come */
    *end_sample = boundary(s) + 8u * (s->next - s->pos) + ZB_RX_SPS * (symbols - 1u);
    return true;
}

#endif
