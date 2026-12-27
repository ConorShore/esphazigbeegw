/*
 * sdr_exp.h - link experiment (CONFIG_SDR_RADIO_LINK_EXP): one random variation ("arm") per ACK and one
 * text record per event. Everything here is empty when the option is off.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Core 1 (sdr_rt.c) draws the arms and pushes records into the ring below; core 0 (sdr_exp.c) turns them
 * into text. The host does all matching and statistics (host/tools/xp_analyze.py).
 */
#ifndef SDR_EXP_H
#define SDR_EXP_H

#include "sdkconfig.h"

#ifdef CONFIG_SDR_RADIO_LINK_EXP

#include <stdint.h>

#include "zb_spsc.h"

#define XP(...) __VA_ARGS__            /* only in the experiment build */
#define XP_OR(experiment, product) (experiment)

#define XP_TAIL_PAD 160u /* zero words that a "long tail" ACK plays after the usual 20: 4 us */
#define XP_LEAD_US 80    /* "short lead": switch the front end this long before the ACK starts */
#define XP_SLOTS 32u
#define XP_NONE 127 /* energy or RSSI not measured */

enum { XP_SHORT_LEAD = 1, XP_LONG_TAIL = 2 };
typedef struct {
    int16_t off_us; /* ACK start against the nominal instant */
    uint8_t step;   /* power ladder step, ACKs and data frames; current_step() is bypassed */
    uint8_t flags;
} xp_arm_t;

#if CONFIG_SDR_RADIO_LINK_EXP_MODE == 3
#define XP_ARMS 2u /* both the baseline, so that the analyser can compare them (A/A) */
#define XP_GAPS 3u
#else
#define XP_ARMS 12u
#define XP_GAPS 1u
#endif
extern const uint16_t sdr_exp_gaps[XP_GAPS]; /* us; sdr_rt.c. Mode 3 draws one per frame of ours */
extern const xp_arm_t sdr_exp_arms[XP_ARMS]; /* sdr_rt.c: must be in internal RAM */

typedef struct {
    uint32_t t_us;  /* A, B, F: frame end; D: end of our frame */
    int32_t late;   /* A: arming - due, cycles; D: u in 1/16 us, 0 = none */
    uint32_t done;  /* A: arming to DONE, cycles; D: worst seam error, cycles */
    int16_t slack_us; /* A; D: attempt */
    int16_t delay_us; /* A: END delay; D: end of our frame to the end of the block with the most energy */
    uint16_t n, addr;
    uint16_t fcs;     /* A; D: retry gap of the frame, us */
    int16_t cfo_khz;
    uint8_t kind, arm, seq, len;
    int8_t rssi, energy;
    uint8_t lqi;
    uint8_t flags; /* A: x; D: outcome letter; F: ACK-request bit */
} xp_rec_t;
_Static_assert(sizeof(xp_rec_t) == 32, "xp_rec_t");

typedef struct {
    zb_spsc_t ring;
    xp_rec_t slot[XP_SLOTS];
    uint32_t refused; /* transmissions refused on channel 13 */
} sdr_exp_t;
extern sdr_exp_t sdr_exp;

#else

#define XP(...)
#define XP_OR(experiment, product) (product)
#define XP_TAIL_PAD 0u

#endif
#endif /* SDR_EXP_H */
