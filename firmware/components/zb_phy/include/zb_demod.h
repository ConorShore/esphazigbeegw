// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_demod.h - streaming O-QPSK demodulator: 16 MS/s receive words -> events.
 *
 * Usage: one zb_demod_t per receiver, fed with consecutive runs of samples on ONE thread
 * (core 1 on target). Events are delivered by calling back synchronously from
 * zb_demod_feed, as early as the data allows, so the MAC can parse the header while the
 * frame is still on air.
 *
 * Sample positions: the caller numbers samples with a free-running uint32_t (wraps every 268 s;
 * compare with signed differences). The demodulator reports positions in the same numbering, so
 * the caller can convert them to CPU cycles (15 cycles per sample at 240 MHz).
 *
 * Event order for one frame:  SFD, PHR, BYTE x len, END      (complete frame, FCS good or bad)
 *                       or:  SFD, [PHR, BYTE x k,] ABORT     (gap, bad PHR, reset by caller)
 * Preamble-only false starts produce no event. After END or ABORT it searches again by itself.
 *
 * LATENCY (normative; the ACK deadline depends on it): an event whose field `sample` is S must be
 * delivered no later than the zb_demod_feed call that supplies sample S + ZB_DEMOD_LOOKAHEAD - 1.
 * No event may wait for a full symbol, for a multiple of some block size, or for the next call.
 * The caller ends the last block of a frame at zb_demod_frame_end() + ZB_DEMOD_LOOKAHEAD and
 * expects END from that very call; waiting for one more 64 us block would lose the ACK.
 *
 * Runs of ANY length are the normal case, not a corner case: the capture engine splits the stream
 * at the exact sample where its memory bank was switched, and once more where a bank wraps, so
 * block lengths such as 1037, 3 and 1011 follow each other. Carry partial chips over internally.
 * words[] is hardware-shared memory: read it only during the call, never write it, never keep a
 * pointer into it.
 *
 * Required tolerance (see the acceptance tests in docs/INTERFACES.md):
 *   - carrier offset +-200 kHz, either spectrum orientation (detected per frame), any chip phase
 *   - unannounced, at every 1024-sample seam: up to 16 stale or garbage samples (time does not
 *     slip), or up to 4 samples missing (time slips; over a 127-octet frame that adds up to
 *     about 260 samples, so the chip clock must be tracked, not only free-run)
 *   - announced gaps (a jump in first_sample) of up to 16 samples inside a frame: the chip clock
 *     is advanced over them. A longer jump, or any backward jump, inside a frame gives ABORT.
 *   - constant DC offset, and samples clipped at the 10-bit limits
 *
 * Real time: at 240 MHz a 1024-sample block lasts 15360 cycles. Budget for zb_demod_feed
 * excluding callbacks: 9000 cycles average, 11000 worst case per 1024 samples, so energy
 * measurement and MAC work fit; an odd-sized run may cost up to 500 cycles extra. No division, no
 * float, no 64-bit multiply, no flash access, under 512 octets of stack.
 */
#ifndef ZB_DEMOD_H
#define ZB_DEMOD_H

#include <stdbool.h>
#include <stdint.h>

#include "zb_phy.h"
#include "zb_phy_port.h"

/** Samples past an event's position that may be needed to decide it: 2 us. See LATENCY. */
#define ZB_DEMOD_LOOKAHEAD 32u

typedef enum {
    ZB_DEMOD_EV_SFD,  /**< SFD accepted. sample = end of SFD. */
    ZB_DEMOD_EV_PHR,  /**< Length known: len is valid and in 5..127. */
    ZB_DEMOD_EV_BYTE, /**< psdu[index] == value is now valid. */
    ZB_DEMOD_EV_END,  /**< All len octets received. fcs_ok, lqi, chip_err_x16 valid. */
    ZB_DEMOD_EV_ABORT /**< The frame announced by SFD will not complete. reason valid. */
} zb_demod_ev_kind_t;

typedef enum {
    ZB_DEMOD_ABORT_BAD_PHR, /**< Length below 5, or reserved PHR bit set. */
    ZB_DEMOD_ABORT_GAP,     /**< Sample discontinuity too large to bridge. */
    ZB_DEMOD_ABORT_RESET    /**< zb_demod_reset() was called during a frame. */
} zb_demod_abort_t;

/** Fields not listed for a kind are 0 / NULL. */
typedef struct {
    zb_demod_ev_kind_t kind;
    /**
     * Air position just after the last chip this event is about (nominal symbol boundary, Q
     * tail excluded). For END it is the frame end T: an ACK must start at T + 192 us
     * = sample + 3072. Accuracy: within +-8 samples (0.5 us) of the true boundary. It may lie
     * up to 8 samples ahead of the samples fed so far. For ABORT: position of the last good octet.
     */
    uint32_t sample;
    uint8_t len;             /**< PHR length; valid from PHR on. */
    uint8_t index;           /**< BYTE: PSDU octet index. */
    uint8_t value;           /**< BYTE: the octet. */
    bool fcs_ok;             /**< END. */
    uint8_t lqi;             /**< END: zb_lqi_from_chip_err(chip_err_x16). */
    uint16_t chip_err_x16;   /**< END: mean hard chip errors (of 31) per PSDU symbol, x16. */
    zb_demod_abort_t reason; /**< ABORT. */
    /** Octets received so far (PHR, BYTE, END). In the demodulator; valid during the callback. */
    const uint8_t *psdu;
} zb_demod_event_t;

/**
 * Event callback. Runs inside zb_demod_feed, on its thread. Must be short and IRAM-resident on
 * target. Must not call any zb_demod function on the same instance.
 * @return true to continue; false to make zb_demod_feed return right after this event, leaving
 *         the rest of the block unconsumed (used at END to start an ACK without delay).
 */
typedef bool (*zb_demod_cb_t)(void *ctx, const zb_demod_event_t *ev);

/** Diagnostic counters, wrap freely. Written by the feeding thread only. */
typedef struct {
    uint32_t sync;    /**< Preamble locks. */
    uint32_t sfd;     /**< SFD events. */
    uint32_t good;    /**< END with fcs_ok. */
    uint32_t bad_fcs; /**< END without fcs_ok. */
    uint32_t aborted; /**< ABORT events. */
} zb_demod_stats_t;

/** Size of the private area in 32-bit words (6 KiB). The implementer may change it. */
#define ZB_DEMOD_PRIV_WORDS 1536u

/** Demodulator instance. Treat every field but stats as private. */
typedef struct {
    zb_demod_cb_t cb;
    void *cb_ctx;
    zb_demod_stats_t stats;
    uint8_t psdu[ZB_PSDU_MAX];
    /** Implementation state and tables (cast to a private struct, checked by _Static_assert). */
    _Alignas(8) uint32_t priv[ZB_DEMOD_PRIV_WORDS];
} zb_demod_t;

/** Initialise. cb is required. Builds tables; not a hot path. */
void zb_demod_init(zb_demod_t *d, zb_demod_cb_t cb, void *cb_ctx);

/**
 * Drop any partial frame and all sample history, keep counters. Call after every transmission,
 * retune or receiver restart. If a frame was announced (SFD) and is unfinished, ABORT(RESET) is
 * delivered from within this call; its return value is ignored.
 */
void zb_demod_reset(zb_demod_t *d);

/**
 * Process n samples, any n >= 0, no alignment assumed.
 * @param first_sample position of words[0]. Consecutive samples: previous first_sample + number
 *                     consumed. Anything else is an announced gap (see above). The first call
 *                     after init or reset may use any value.
 * @return samples consumed: n, or fewer if the callback returned false. The caller may feed the
 *         rest later or drop it (then call zb_demod_reset).
 */
uint32_t zb_demod_feed(zb_demod_t *d, const uint32_t *words, uint32_t n, uint32_t first_sample);

/** True from SFD until END/ABORT. This is the "carrier" input of CCA and of the ACK wait. */
bool zb_demod_in_frame(const zb_demod_t *d);

/**
 * Predict the frame end while a frame is being received and its PHR is known, so the caller can
 * end its last receive block ZB_DEMOD_LOOKAHEAD samples later instead of waiting for a 64 us
 * boundary. The prediction follows the chip clock and may move by a few samples between calls.
 * @return true and *end_sample (same meaning as END.sample), or false if unknown
 */
bool zb_demod_frame_end(const zb_demod_t *d, uint32_t *end_sample);

#ifdef ZB_DEMOD_CARRIER /* link experiment only */
/**
 * Carrier offset of the frame received last (or being received): phase per chip, 2^32 = one turn, so
 * Hz = value * 2000000 / 2^32. Positive = the received signal is above our centre frequency. Read it
 * when END has been delivered and before feeding more samples: noise that looks like a preamble
 * changes it. zb_demod_reset() keeps it.
 */
int32_t zb_demod_carrier(const zb_demod_t *d);
#endif

/** LQI from the mean chip error: 255 at no errors, falling linearly, 0 at 8 errors/symbol. */
static inline uint8_t zb_lqi_from_chip_err(uint16_t chip_err_x16)
{
    return chip_err_x16 >= 128u ? 0u : (uint8_t)(255u - 2u * chip_err_x16);
}

#endif /* ZB_DEMOD_H */
