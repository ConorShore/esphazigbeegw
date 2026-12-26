// C wrapper around zb_demod (its headers are C11 only) with cycle accounting per kind of block.
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// Kinds of block: no lock anywhere in it; preamble lock, training or SFD in it; payload throughout
// or up to a frame end.
enum { ZDEM_SEARCH, ZDEM_TRAIN, ZDEM_DATA, ZDEM_KINDS };
#define ZDEM_BINS 48 // of 512 cycles
typedef struct {
    uint32_t n, max, over; // blocks, worst cost, blocks above their own air time
    uint64_t cycles, samples;
    uint32_t hist[ZDEM_BINS];
} zdem_cost_t;
typedef struct {
    uint32_t sync, sfd, good, bad, aborted;
    uint32_t ends, late_max, late_min; // END callback after the frame end on air, samples
    uint64_t late_sum;
} zdem_stats_t;
extern zdem_cost_t zdem_cost[ZDEM_KINDS];
extern uint32_t (*zdem_now)(void); // position being captured now, or null
void zdem_init(void);
void zdem_reset(void);
void zdem_clear(void);
void zdem_stats(zdem_stats_t *out);
void zdem_config(int *taps, int *phases);
void zdem_feed(const uint32_t *words, uint32_t n, uint32_t first);
bool zdem_frame_end(uint32_t *end);
// Provided by the user of this wrapper; called in zdem_feed at every frame end.
void zdem_on_frame(const uint8_t *psdu, unsigned len, bool ok, unsigned chip_err_x16, uint32_t end);
#ifdef __cplusplus
}
#endif
