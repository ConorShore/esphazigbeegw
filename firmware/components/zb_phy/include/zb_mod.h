// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_mod.h - O-QPSK half-sine modulator: PSDU octets -> 40 MS/s transmit words.
 *
 * Model: the waveform of a frame is a function of the sample position alone, so rendering is
 * RANDOM ACCESS and has no cursor. Any range can be rendered in any order, on any core, more
 * than once. Bank refills, seams and ACK patching are therefore just position arithmetic.
 *
 * Waveform definition (normative; positions in TX samples, 25 ns):
 *   chip c of the frame (c = 32*symbol + k, k = 0 is bit 31 of zb_chip_seq) is a half-sine
 *   pulse, 40 samples long, starting at position 20*c, with value sign * pulse[t], t = 0..39,
 *   where pulse[t] = round(amplitude * sin(pi * t / 40)). Even c drives I, odd c drives Q.
 *   All other sample values are 0. The Q pulse of the last chip ends 20 samples after the
 *   nominal frame end 640*symbols; zb_mod_samples() includes that tail.
 *   With invert_q, Q is negated (spectrum inversion).
 *
 * Reentrancy: zb_mod_wave_t and zb_mod_t are read-only after init; any number of concurrent
 * renders is fine. The caller owns dst.
 *
 * Real time: zb_mod_render is the hot path (IRAM on target). While a 384 us bank plays (92160
 * cycles at 240 MHz) the next one must be rendered completely, with a reserve for the bank switch,
 * because the CPU cannot touch a bank that the DAC is playing. Limit WITH a LUT: 4 cycles per
 * word, i.e. 61440 cycles for 24 symbols and 18000 for the 7 symbols of an ACK patch (the
 * reference firmware needs 50837 for a bank). Without a LUT there is no deadline guarantee: use
 * that mode for tests, for the simulator or for pre-rendering.
 * That is far more than the spare time of one 64 us receive block, so a caller that is also
 * receiving must cut the work into slices of one symbol, or let the other core do it. Rendering
 * [a, b) and then [b, c) must therefore cost no more than [a, c) plus about 100 cycles.
 */
#ifndef ZB_MOD_H
#define ZB_MOD_H

#include <stdbool.h>
#include <stdint.h>

#include "zb_phy.h"
#include "zb_phy_port.h"

#define ZB_MOD_AMPLITUDE_DEFAULT 230 /**< Of 511 full scale; the reference firmware's value. */
#define ZB_MOD_TAIL 20u              /**< Q half-pulse after the last symbol. */

/**
 * Optional pre-rendered symbols (40960 bytes, internal RAM). word[s] is symbol s in isolation:
 * its I chips complete, its Q chips from sample 20 on, and Q = 0 in samples 0..19, where the
 * previous symbol's Q tail must be ORed in (see zb_port_tx_word).
 */
typedef struct {
    uint32_t word[16][ZB_TX_SPS];
} zb_mod_lut_t;

/** Waveform parameters, shared by all frames. Fields are private; use zb_mod_wave_init. */
typedef struct {
    int16_t pulse[40];
    bool invert_q;
    const zb_mod_lut_t *lut; /**< NULL = compute every sample. */
} zb_mod_wave_t;

/** One frame ready to render. Holds a copy of the PSDU, so the source buffer may be reused. */
typedef struct {
    const zb_mod_wave_t *wave;
    uint16_t symbols; /**< ZB_PPDU_SYMBOLS(len). */
    uint8_t ppdu[ZB_PPDU_OVERHEAD + ZB_PSDU_MAX];
} zb_mod_t;

/** One DAC bank of a frame. */
typedef struct {
    uint32_t pos;   /**< Frame position of the bank's first word. */
    uint32_t count; /**< Words to render and play. */
} zb_mod_bank_t;

/**
 * Prepare waveform parameters. Not a hot path; use an integer sine table, no libm.
 * @param amplitude peak sample value, clamped to 1..511
 * @param lut       NULL, or caller-owned storage that is filled here and must outlive wave.
 *                  LUT and no-LUT output are word-for-word equal.
 */
void zb_mod_wave_init(zb_mod_wave_t *wave, int amplitude, bool invert_q, zb_mod_lut_t *lut);

/**
 * Prepare a frame. Prepends preamble, SFD and PHR. The PSDU is sent as given: the FCS must
 * already be in place (zb_psdu_set_fcs). Works for ACKs and data frames alike.
 * @return false (and *mod untouched) if len is outside ZB_PSDU_MIN..ZB_PSDU_MAX
 */
bool zb_mod_init(zb_mod_t *mod, const zb_mod_wave_t *wave, const uint8_t *psdu, uint8_t len);

/** Waveform length in samples: 640 * symbols + ZB_MOD_TAIL. ACK: 14100. Longest: 170260. */
uint32_t zb_mod_samples(const zb_mod_t *mod);

/**
 * Render positions pos .. pos+n-1 into dst[0..n-1]. Positions at or past zb_mod_samples() are
 * written as 0, so padding needs no special case. pos and n are arbitrary; symbol-aligned
 * ranges are the fast case. dst is 4-byte aligned and only ever written as whole words.
 */
void zb_mod_render(const zb_mod_t *mod, uint32_t pos, uint32_t *dst, uint32_t n);

/**
 * Re-render everything that depends on symbols first .. first+count-1 inside a buffer that
 * holds this frame from position 0, i.e. positions 640*first .. 640*(first+count)+19 (the last
 * 20 belong to the next symbol but carry this range's Q tail). Used to patch a staged ACK:
 * init a zb_mod_t with the new ACK, then patch symbol 13 (frame pending), 16-17 (sequence)
 * and 18-21 (FCS). The caller guarantees base[] covers that range, and that the DAC or receive
 * engine does not own that memory. May be called once per symbol to spread the cost.
 */
void zb_mod_patch(const zb_mod_t *mod, uint32_t first, uint32_t count, uint32_t *base);

/** Number of DAC banks for this frame at symbols_per_bank symbols each (24 on target). */
uint32_t zb_mod_bank_count(const zb_mod_t *mod, uint32_t symbols_per_bank);

/**
 * Position and length of bank k (0-based). seam is the number of samples during which the DAC
 * is silent between two banks (14 on target = ESP_SDR_SEAM_CYCLES / 6); those positions are
 * skipped so the chip clock stays continuous:
 *   pos   = k * symbols_per_bank * 640 + (k ? seam : 0)
 *   count = up to position (k+1) * symbols_per_bank * 640; for the last bank, up to
 *           640 * symbols + 2 * ZB_MOD_TAIL (Q tail plus 20 zero words).
 * k must be below zb_mod_bank_count().
 */
zb_mod_bank_t zb_mod_bank(const zb_mod_t *mod, uint32_t symbols_per_bank, uint32_t seam,
                          uint32_t k);

#endif /* ZB_MOD_H */
