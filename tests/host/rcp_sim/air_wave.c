// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * Waveform-level PHY (-DRCP_SIM_WAVEFORM=ON, option --wave): every frame is rendered by zb_mod at
 * 40 MS/s, mixed and resampled to 16 MS/s 10-bit words with noise, and received by zb_demod, for
 * the RCP and for the peers. Silent air produces no samples. The receive loop is that of the target:
 * 64 us blocks, the last one of a frame cut at zb_demod_frame_end + ZB_DEMOD_LOOKAHEAD, so events
 * arrive late as they will there, and the exact air time is in ev.sample.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"
#include "zb_energy.h"
#include "zb_mod.h"

#define GAIN_INDEX 25 /* fixed gain; about -84 dBm per LSB, clipping above about -45 dBm */
#define TAU 6.283185307179586

static struct {
    double cfo_hz;
    bool invert;
    unsigned seam_garbage;
    zb_mod_wave_t wave;
    zb_demod_t demod, peer_demod;
    bool ready;
    bool feeding;   /* zb_demod is on the call stack: it must not be reset now */
    int channel;
    unsigned epoch;
    bool ticking;
    uint64_t pos; /* next sample to produce */
    uint64_t last_active_us;
    bool peer_good;
} w = {.channel = -1};

void phy_wave_config(double cfo_hz, bool invert, unsigned seam_garbage)
{
    w.cfo_hz = cfo_hz;
    w.invert = invert;
    w.seam_garbage = seam_garbage;
}

static double amplitude(double dbm)
{
    const zb_energy_cal_t cal = ZB_ENERGY_CAL_DEFAULT;
    return pow(10.0, (dbm - cal.offset_q8 / 256.0 + GAIN_INDEX * cal.slope_q8 / 256.0) / 20.0);
}

/* Samples [from, from + n) as heard by a receiver (SRC_RCP or a peer) on a channel. */
static void synthesize(uint32_t *out, uint64_t from, uint32_t n, uint8_t channel, int receiver)
{
    static double re[ZB_RX_BLOCK * 4u], im[ZB_RX_BLOCK * 4u];
    const double sigma = amplitude(air_noise_dbm) / sqrt(2.0);
    for (uint32_t k = 0; k < n; k++) {
        re[k] = sigma * sim_gauss();
        im[k] = sigma * sim_gauss();
    }
    for (const air_tx_t *t = air_list; t; t = t->next) {
        if (t->channel != channel || t->src == receiver)
            continue;
        const double level = amplitude(air_level(t, receiver));
        const uint64_t start = t->start_us * 16u, end = t->end_us * 16u;
        const bool peer = t->src >= 0;
        const double cfo = peer ? w.cfo_hz + peer_cfg(t->src)->cfo : 0;
        for (uint32_t k = 0; k < n; k++) {
            const uint64_t m = from + k;
            if (m < start || (t->len == 0 && m >= end))
                continue;
            double i, q;
            if (t->len == 0) { /* interference: white noise of the given power */
                i = level * sim_gauss() / sqrt(2.0);
                q = level * sim_gauss() / sqrt(2.0);
            } else {
                /* position 2.5 m: mean of the samples at its floor and ceiling */
                const uint64_t twice = (m - start) * 5u;
                const uint64_t a = twice / 2u, b = (twice + 1u) / 2u;
                if (b >= t->word_count)
                    continue;
                int32_t ia, qa, ib, qb;
                zb_port_tx_unpack(t->words[a], &ia, &qa);
                zb_port_tx_unpack(t->words[b], &ib, &qb);
                i = (ia + ib) * 0.5 * level / ZB_MOD_AMPLITUDE_DEFAULT;
                q = (qa + qb) * 0.5 * level / ZB_MOD_AMPLITUDE_DEFAULT;
            }
            const double ph = TAU * cfo * (double)(m - start) / ZB_RX_SAMPLE_HZ + (double)(t->start_us % 7u);
            const double x = i * cos(ph) - q * sin(ph), y = i * sin(ph) + q * cos(ph);
            re[k] += x;
            im[k] += peer && w.invert ? -y : y;
        }
    }
    for (uint32_t k = 0; k < n; k++) {
        const long i = lround(re[k]), q = lround(im[k]);
        out[k] = zb_port_rx_word((int32_t)(i > 511 ? 511 : i < -512 ? -512 : i),
                                 (int32_t)(q > 511 ? 511 : q < -512 ? -512 : q), GAIN_INDEX);
        if (receiver == SRC_RCP && (from + k) % ZB_RX_BLOCK < w.seam_garbage)
            out[k] = zb_port_rx_word((int32_t)(sim_rand() % 1024u) - 512,
                                     (int32_t)(sim_rand() % 1024u) - 512, GAIN_INDEX);
    }
}

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    const unsigned epoch = w.epoch;
    radio_rx_event(ev);
    return epoch == w.epoch; /* stop if the receiver was switched meanwhile */
}

static bool on_peer_event(void *ctx, const zb_demod_event_t *ev)
{
    const air_tx_t *t = ctx;
    if (ev->kind == ZB_DEMOD_EV_END && ev->fcs_ok && ev->len == t->len &&
        memcmp(ev->psdu, t->psdu, t->len) == 0)
        w.peer_good = true;
    return true;
}

static void prepare(void)
{
    if (w.ready)
        return;
    w.ready = true;
    zb_mod_wave_init(&w.wave, ZB_MOD_AMPLITUDE_DEFAULT, false, NULL);
    zb_demod_init(&w.demod, on_event, NULL);
}

static void tick(void *ctx, uint64_t epoch)
{
    (void)ctx;
    static uint32_t block[ZB_RX_BLOCK * 4u];
    if (epoch != w.epoch || w.channel < 0)
        return;
    const uint64_t now = sim_now * 16u;
    if (now > w.pos) {
        const uint32_t n = (uint32_t)(now - w.pos);
        synthesize(block, w.pos, n, (uint8_t)w.channel, SRC_RCP);
        w.feeding = true;
        (void)zb_demod_feed(&w.demod, block, n, (uint32_t)w.pos);
        w.feeding = false;
        w.pos = now;
        if (epoch != w.epoch) {
            zb_demod_reset(&w.demod); /* put off by wave_listen */
            return;
        }
    }
    for (const air_tx_t *t = air_list; t; t = t->next)
        if (t->channel == w.channel && t->src >= 0 && t->end_us > w.last_active_us)
            w.last_active_us = t->end_us;
    if (sim_now > w.last_active_us + 2u * ZB_RX_BLOCK / 16u && !zb_demod_in_frame(&w.demod)) {
        w.ticking = false;
        return;
    }
    uint64_t next = sim_now + ZB_RX_BLOCK / 16u;
    uint32_t end;
    if (zb_demod_frame_end(&w.demod, &end)) {
        const int32_t left = (int32_t)(end + ZB_DEMOD_LOOKAHEAD - (uint32_t)now);
        if (left > 0 && (uint32_t)left < ZB_RX_BLOCK)
            next = sim_now + ((uint32_t)left + 15u) / 16u;
    }
    sim_at(next, tick, NULL, epoch);
}

static void wave_air_start(air_tx_t *t)
{
    prepare();
    if (t->len) {
        zb_mod_t mod;
        if (!zb_mod_init(&mod, &w.wave, t->psdu, t->len))
            abort();
        t->word_count = zb_mod_samples(&mod);
        t->words = malloc(t->word_count * sizeof *t->words);
        if (!t->words)
            abort();
        zb_mod_render(&mod, 0, t->words, t->word_count);
    }
    if (t->src == SRC_RCP || t->len == 0 || t->channel != w.channel || w.ticking)
        return;
    w.ticking = true;
    if (w.pos + 64u * 16u < sim_now * 16u) /* skip the silence, keep a little noise before it */
        w.pos = sim_now * 16u - 64u * 16u;
    w.last_active_us = t->end_us;
    tick(NULL, w.epoch);
}

static void wave_listen(int channel)
{
    prepare();
    w.channel = channel;
    w.epoch++;
    w.pos = sim_now * 16u;
    w.last_active_us = 0;
    w.ticking = channel >= 0;
    if (!w.feeding)
        zb_demod_reset(&w.demod);
    if (w.ticking) /* something may be on air already */
        sim_at(sim_now, tick, NULL, w.epoch);
}

static bool wave_in_frame(void) { return zb_demod_in_frame(&w.demod); }

static double wave_energy(uint8_t channel, uint64_t from, uint64_t to)
{
    static uint32_t block[ZB_RX_BLOCK * 2u];
    bool active = false;
    for (const air_tx_t *t = air_list; t; t = t->next)
        active |= t->channel == channel && t->src != SRC_RCP && t->end_us > from && t->start_us < to;
    if (!active || to <= from)
        return air_noise_dbm;
    if (to - from > ZB_CCA_US)
        from = to - ZB_CCA_US; /* one window is enough: levels are constant within a frame */
    const uint32_t n = (uint32_t)(to - from) * 16u;
    const zb_energy_cal_t cal = ZB_ENERGY_CAL_DEFAULT;
    zb_energy_t e;
    synthesize(block, from * 16u, n, channel, SRC_RCP);
    zb_energy_reset(&e);
    zb_energy_add(&e, block, n, 1);
    return zb_energy_dbm(&e, &cal);
}

static bool wave_peer_hears(const air_tx_t *t, int peer)
{
    static uint32_t block[ZB_RX_BLOCK];
    for (const air_tx_t *o = air_list; o; o = o->next) /* deaf while transmitting itself */
        if (o->src == peer && o->start_us < t->end_us && o->end_us > t->start_us)
            return false;
    zb_demod_init(&w.peer_demod, on_peer_event, (void *)(uintptr_t)t);
    w.peer_good = false;
    const uint64_t from = t->start_us * 16u, end = t->end_us * 16u + 64u;
    for (uint64_t at = from > 256u ? from - 256u : 0; at < end; at += ZB_RX_BLOCK) {
        synthesize(block, at, ZB_RX_BLOCK, t->channel, peer);
        (void)zb_demod_feed(&w.peer_demod, block, ZB_RX_BLOCK, (uint32_t)at);
    }
    return w.peer_good;
}

const sim_phy_t phy_wave = {
    .name = "waveform",
    .air_start = wave_air_start,
    .listen = wave_listen,
    .in_frame = wave_in_frame,
    .energy = wave_energy,
    .peer_hears = wave_peer_hears,
};
