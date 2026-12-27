// SPDX-License-Identifier: AGPL-3.0-or-later
#include "zdem.h"
#include <string.h>
#include "esp_attr.h"
#include "esp_cpu.h"
#include "zb_demod.h"

static DRAM_ATTR zb_demod_t demod;
DRAM_ATTR zdem_cost_t zdem_cost[ZDEM_KINDS];
DRAM_ATTR uint32_t (*zdem_now)(void);
static DRAM_ATTR zdem_stats_t extra;
static DRAM_ATTR zb_demod_stats_t base;
static DRAM_ATTR bool training;

static IRAM_ATTR bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    if (ev->kind != ZB_DEMOD_EV_END)
        return true;
    if (zdem_now) {
        const uint32_t late = zdem_now() - ev->sample;
        extra.ends++;
        extra.late_sum += late;
        if (late > extra.late_max)
            extra.late_max = late;
        if (late < extra.late_min)
            extra.late_min = late;
    }
    zdem_on_frame(ev->psdu, ev->len, ev->fcs_ok, ev->chip_err_x16, ev->sample);
    return true;
}
void zdem_init(void) { zb_demod_init(&demod, on_event, NULL); zdem_clear(); }
IRAM_ATTR void zdem_reset(void) { zb_demod_reset(&demod); training = false; }
void zdem_clear(void)
{
    memset(zdem_cost, 0, sizeof zdem_cost);
    memset(&extra, 0, sizeof extra);
    extra.late_min = UINT32_MAX;
    base = demod.stats;
}
void zdem_stats(zdem_stats_t *o)
{
    *o = extra;
    o->sync = demod.stats.sync - base.sync;
    o->sfd = demod.stats.sfd - base.sfd;
    o->good = demod.stats.good - base.good;
    o->bad = demod.stats.bad_fcs - base.bad_fcs;
    o->aborted = demod.stats.aborted - base.aborted;
}
void zdem_config(int *taps, int *phases)
{
#ifndef ZB_DEMOD_TAPS
#define ZB_DEMOD_TAPS 4
#endif
#ifndef ZB_DEMOD_SEARCH_PHASES
#define ZB_DEMOD_SEARCH_PHASES 2
#endif
    *taps = ZB_DEMOD_TAPS;
    *phases = ZB_DEMOD_SEARCH_PHASES;
}
IRAM_ATTR bool zdem_frame_end(uint32_t *end) { return zb_demod_frame_end(&demod, end); }
IRAM_ATTR void zdem_feed(const uint32_t *words, uint32_t n, uint32_t first)
{
    const uint32_t sync = demod.stats.sync, sfd = demod.stats.sfd;
    const bool before = zb_demod_in_frame(&demod);
    uint32_t c = esp_cpu_get_cycle_count();
    (void)zb_demod_feed(&demod, words, n, first);
    c = esp_cpu_get_cycle_count() - c;
    // A lock whose SFD is still to come may train into the next block.
    const bool lock = sync != demod.stats.sync, sfd_here = sfd != demod.stats.sfd;
    const int kind = lock || sfd_here || training ? ZDEM_TRAIN : before ? ZDEM_DATA : ZDEM_SEARCH;
    training = lock && !sfd_here;
    zdem_cost_t *k = &zdem_cost[kind];
    k->n++;
    k->cycles += c;
    k->samples += n;
    if (c > k->max)
        k->max = c;
    if (n >= 256 && c > 15u * n) // short runs come from a bank wrap
        k->over++;
    k->hist[c / 512u < ZDEM_BINS ? c / 512u : ZDEM_BINS - 1u]++;
}
