// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The shared medium, and the default PHY model that works on whole frames:
 *   - a frame is received if the receiver listens on its channel from the first chip on, is not
 *     busy with another frame, and the level is above the noise
 *   - its FCS is bad if anything else on the channel overlaps it and is not 10 dB weaker
 * Events reach the RCP one by one at their air times, as from zb_demod.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "sim.h"

#define HISTORY_US 10000u
#define CAPTURE_DB 10.0
#define PEER_TO_PEER_DBM (-60.0)

const sim_phy_t *phy = &phy_ideal;
double air_noise_dbm = -95.0;
air_tx_t *air_list;

double air_level(const air_tx_t *tx, int receiver)
{
    if (receiver == SRC_RCP || tx->src == SRC_NOISE)
        return tx->dbm;
    if (tx->src == SRC_RCP) /* path loss is the same both ways; peers transmit at 5 dBm */
        return peer_cfg(receiver)->rssi - 5.0 + tx->dbm;
    return PEER_TO_PEER_DBM;
}

static void prune(void)
{
    air_tx_t **p = &air_list;
    while (*p) {
        air_tx_t *t = *p;
        if (t->end_us + HISTORY_US < sim_now) {
            *p = t->next;
            free(t->words);
            free(t);
        } else {
            p = &t->next;
        }
    }
}

void air_reset(void)
{
    while (air_list) {
        air_tx_t *t = air_list;
        air_list = t->next;
        free(t->words);
        free(t);
    }
    phy->listen(-1);
}

static void on_end(void *ctx, uint64_t arg)
{
    (void)arg;
    peers_air_end(ctx);
}

uint64_t air_send(int src, uint8_t channel, double dbm, const uint8_t *psdu, uint8_t len,
                  uint64_t duration_us)
{
    prune();
    air_tx_t *t = calloc(1, sizeof *t);
    if (!t)
        abort();
    t->start_us = sim_now;
    t->end_us = sim_now + (len ? ZB_PPDU_US(len) : duration_us);
    t->src = src;
    t->channel = channel;
    t->dbm = dbm;
    t->len = len;
    if (len)
        memcpy(t->psdu, psdu, len);
    t->next = air_list;
    air_list = t;
    if (len) {
        const char *from = src == SRC_RCP ? "rcp" : peer_cfg(src)->name;
        sim_log("air   %-8s ch%u %s", from, channel, sim_hex(psdu, len));
        sim_at(t->end_us, on_end, t, 0); /* runs long before the frame is pruned */
        if (src == SRC_RCP)
            script_saw_tx(psdu, len);
    } else {
        sim_log("noise ch%u %.0f dBm for %llu us", channel, dbm, (unsigned long long)duration_us);
    }
    phy->air_start(t);
    return t->end_us;
}

int air_last_peer(uint64_t end_us)
{
    int best = -1;
    uint64_t dist = UINT64_MAX;
    for (const air_tx_t *t = air_list; t; t = t->next) {
        const uint64_t d = t->end_us > end_us ? t->end_us - end_us : end_us - t->end_us;
        if (t->src >= 0 && d < dist) {
            dist = d;
            best = t->src;
        }
    }
    return best;
}

/* ---- frame-level PHY ---- */

static struct {
    int channel; /* -1 = not listening */
    unsigned epoch;
    air_tx_t *rx;  /* frame being received */
    bool in_frame; /* after its SFD */
} ideal = {.channel = -1};

static bool clean(const air_tx_t *t, int receiver)
{
    const double level = air_level(t, receiver);
    if (level < air_noise_dbm + 3.0)
        return false;
    for (const air_tx_t *o = air_list; o; o = o->next)
        if (o != t && o->channel == t->channel && o->start_us < t->end_us &&
            o->end_us > t->start_us &&
            (o->src == receiver || air_level(o, receiver) > level - CAPTURE_DB))
            return false;
    return true;
}

/* arg = epoch << 8 | step: 0 SFD, 1 PHR, 2.. octets, 255 END */
static void ideal_event(void *ctx, uint64_t arg)
{
    air_tx_t *t = ctx;
    const unsigned step = arg & 0xFFu;
    if (arg >> 8 != ideal.epoch || ideal.rx != t)
        return;
    zb_demod_event_t ev = {.sample = (uint32_t)(sim_now * 16u), .psdu = t->psdu};
    uint64_t next = sim_now + ZB_OCTET_US;
    unsigned next_step = step + 1u;
    if (step == 0) {
        ideal.in_frame = true;
        ev.kind = ZB_DEMOD_EV_SFD;
    } else {
        ev.len = t->len;
        if (step == 1) {
            ev.kind = ZB_DEMOD_EV_PHR;
        } else if (step == 255) {
            ideal.rx = NULL;
            ideal.in_frame = false;
            ev.kind = ZB_DEMOD_EV_END;
            ev.fcs_ok = clean(t, SRC_RCP);
            ev.lqi = ev.fcs_ok ? 255 : 60;
            radio_rx_event(&ev);
            return;
        } else {
            ev.kind = ZB_DEMOD_EV_BYTE;
            ev.index = (uint8_t)(step - 2u);
            ev.value = t->psdu[ev.index];
            if (step == t->len + 1u) {
                next = sim_now;
                next_step = 255;
            }
        }
    }
    sim_at(next, ideal_event, t, (uint64_t)ideal.epoch << 8 | next_step);
    radio_rx_event(&ev);
}

static void ideal_air_start(air_tx_t *t)
{
    if (t->src == SRC_RCP || t->len == 0 || t->channel != ideal.channel || ideal.rx ||
        t->dbm < air_noise_dbm)
        return;
    ideal.rx = t;
    sim_at(sim_now + ZB_SHR_US, ideal_event, t, (uint64_t)ideal.epoch << 8);
}

static void ideal_listen(int channel)
{
    ideal.channel = channel;
    ideal.epoch++;
    ideal.rx = NULL;
    ideal.in_frame = false;
}

static bool ideal_in_frame(void) { return ideal.in_frame; }

static double ideal_energy(uint8_t channel, uint64_t from, uint64_t to)
{
    double mw = pow(10.0, air_noise_dbm / 10.0);
    for (const air_tx_t *t = air_list; t && to > from; t = t->next) {
        if (t->src == SRC_RCP || t->channel != channel)
            continue;
        const uint64_t a = t->start_us > from ? t->start_us : from;
        const uint64_t b = t->end_us < to ? t->end_us : to;
        if (b > a)
            mw += pow(10.0, t->dbm / 10.0) * (double)(b - a) / (double)(to - from);
    }
    return 10.0 * log10(mw);
}

const sim_phy_t phy_ideal = {
    .name = "frame-level",
    .air_start = ideal_air_start,
    .listen = ideal_listen,
    .in_frame = ideal_in_frame,
    .energy = ideal_energy,
    .peer_hears = clean,
};
