// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_phy_port.h - sample word packing. The only place that knows the driver's word format.
 *
 * The defaults below are bit-identical to NoModem esp_sdr (esp_sdr_rx_i / esp_sdr_rx_q /
 * esp_sdr_tx_word), so host tests and the target use the same words and no driver include is
 * needed. NOTE: I and Q sit in OPPOSITE fields for RX and TX.
 *
 *   RX word: [31:28] unused | [27:20] gain index | [19:10] I | [9:0] Q    (16 MS/s)
 *   TX word: [31:20] zero   | [19:10] Q | [9:0] I                         (40 MS/s)
 *
 * I and Q are signed 10-bit two's complement, -512..511.
 *
 * To replace the format, compile every user of these headers with
 * -DZB_PHY_PORT_HEADER='"my_port.h"'; that header must define all six zb_port_* functions.
 *
 * C11 only (not C++): these components are consumed from C translation units.
 */
#ifndef ZB_PHY_PORT_H
#define ZB_PHY_PORT_H

#include <stdint.h>

#define ZB_ALWAYS_INLINE static inline __attribute__((always_inline))

#ifdef ZB_PHY_PORT_HEADER
#include ZB_PHY_PORT_HEADER
#else

/** In-phase part of a receive word, sign-extended. */
ZB_ALWAYS_INLINE int32_t zb_port_rx_i(uint32_t w) { return (int32_t)(w << 12) >> 22; }

/** Quadrature part of a receive word, sign-extended. */
ZB_ALWAYS_INLINE int32_t zb_port_rx_q(uint32_t w) { return (int32_t)(w << 22) >> 22; }

/**
 * OPTIONAL (a replacement header may leave it and the macro out): both parts in one signed value,
 * I * 1024 + (Q mod 1024). One `sext` instruction on Xtensa; lets the demodulator sum samples with
 * one instruction less. The I part of a sum is high by the number of negative Q values.
 */
#define ZB_PORT_RX_HAS_IQ 1
ZB_ALWAYS_INLINE int32_t zb_port_rx_iq(uint32_t w) { return (int32_t)(w << 12) >> 12; }

/** Receiver gain table index that was active for this sample (0..255, not dB). */
ZB_ALWAYS_INLINE uint32_t zb_port_rx_gain(uint32_t w) { return (w >> 20) & 0xffu; }

/** Build a receive word. Used by tests and the simulated air only. Inputs must be in range. */
ZB_ALWAYS_INLINE uint32_t zb_port_rx_word(int32_t i, int32_t q, uint32_t gain)
{
    return ((gain & 0xffu) << 20) | (((uint32_t)i & 0x3ffu) << 10) | ((uint32_t)q & 0x3ffu);
}

/**
 * Build a transmit word. Inputs must be in range. Required property (the modulator relies on
 * it): zb_port_tx_word(i, q) == (zb_port_tx_word(i, 0) | zb_port_tx_word(0, q)).
 */
ZB_ALWAYS_INLINE uint32_t zb_port_tx_word(int32_t i, int32_t q)
{
    return ((uint32_t)i & 0x3ffu) | (((uint32_t)q & 0x3ffu) << 10);
}

/** Split a transmit word. Used by tests and the simulated air only. */
ZB_ALWAYS_INLINE void zb_port_tx_unpack(uint32_t w, int32_t *i, int32_t *q)
{
    *i = (int32_t)(w << 22) >> 22;
    *q = (int32_t)(w << 12) >> 22;
}

#endif /* ZB_PHY_PORT_HEADER */
#endif /* ZB_PHY_PORT_H */
