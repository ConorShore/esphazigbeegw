// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_msk.h - an 802.15.4 frame as the turns of a constant-envelope carrier.
 *
 * O-QPSK with half-sine pulses is MSK: the carrier keeps its amplitude and its phase turns a quarter
 * of a circle per 0.5 us chip, forwards or backwards. A transmitter that can only change the
 * frequency of a tone sends a frame by stepping it once per chip (docs/measurements/M15-esp32-bringup.md).
 *
 * Chip c peaks one chip period after it starts: on the I axis for even c, on Q for odd c. Direction
 * bit c says which way the phase turns from the peak of chip c - 1 to the peak of chip c: forwards
 * (1, frequency above the centre) or backwards. Pure C, no chip dependence.
 */
#ifndef ZB_MSK_H
#define ZB_MSK_H

#include <stdbool.h>
#include <stdint.h>

#include "zb_phy.h"

/** Symbols of the longest frame, preamble, SFD and PHR included. */
#define ZB_MSK_SYMBOLS_MAX ZB_PPDU_SYMBOLS(ZB_PSDU_MAX)

/**
 * The 32 directions of data symbol s (0..15); bit 31 is the first on air. prev_chip: the last chip of
 * the symbol before it, true at the start of a frame.
 */
uint32_t zb_msk_symbol(unsigned s, bool prev_chip);

/**
 * Direction words of a whole frame: preamble, SFD, length and the PSDU, whose FCS must be in place.
 * @param out room for ZB_PPDU_SYMBOLS(len) words
 * @return the number of words written, 0 if len is outside ZB_PSDU_MIN..ZB_PSDU_MAX
 */
unsigned zb_msk_frame(uint32_t *out, const uint8_t *psdu, unsigned len);

#endif /* ZB_MSK_H */
