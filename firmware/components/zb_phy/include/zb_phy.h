// SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
/*
 * zb_phy.h - IEEE 802.15.4 2.4 GHz O-QPSK constants, chip sequences and FCS-16.
 *
 * Everything here is complete (inline), not a stub. No state, reentrant, usable on any core
 * and in an ISR.
 *
 * Vocabulary used by all components:
 *   PSDU  = MAC frame INCLUDING its two FCS octets. Every "len" in this project counts the FCS
 *           (it is the PHR value, 5..127) unless a name says otherwise.
 *   PPDU  = 4 preamble octets (0x00) + SFD 0xA7 + PHR + PSDU = 6 + len octets.
 *   octet = 2 symbols, LOW nibble first. symbol = 32 chips = 16 us. chip = 0.5 us.
 *   Symbol index 0 is the first preamble symbol.
 *
 * Portions (chip constants, transition-code formula) adapted from daniloc/esp32s3-zigbee-sdr
 * src/phy.h, MIT License, Copyright (c) 2026 Danilo Campos.
 */
#ifndef ZB_PHY_H
#define ZB_PHY_H

#include <stddef.h>
#include <stdint.h>

#define ZB_CHANNEL_MIN 11u
#define ZB_CHANNEL_MAX 26u
/** Carrier in MHz for channel 11..26. */
#define ZB_CHANNEL_MHZ(ch) (2405u + 5u * ((unsigned)(ch) - 11u))

#define ZB_PSDU_MAX 127u /**< Longest PSDU, FCS included. */
#define ZB_PSDU_MIN 5u   /**< Shortest PSDU we accept or send (an ACK). */
#define ZB_FCS_LEN 2u
#define ZB_SHR_LEN 5u /**< Preamble + SFD octets. */
#define ZB_PHR_LEN 1u
#define ZB_PPDU_OVERHEAD (ZB_SHR_LEN + ZB_PHR_LEN) /**< 6 octets. */
#define ZB_SFD 0xA7u
#define ZB_PPDU_SYMBOLS(psdu_len) (2u * (ZB_PPDU_OVERHEAD + (psdu_len)))

#define ZB_SYMBOL_US 16u
#define ZB_OCTET_US 32u
#define ZB_SHR_US 160u        /**< Air time from first preamble chip to end of SFD. */
#define ZB_TURNAROUND_US 192u /**< aTurnaroundTime: frame end to first ACK chip. */
#define ZB_ACK_AIR_US 352u    /**< Air time of an 11-octet immediate-ACK PPDU. */
#define ZB_CCA_US 128u        /**< 8 symbols. */
/** Air time of a frame in us. 127 -> 4256. */
#define ZB_PPDU_US(psdu_len) (ZB_PPDU_SYMBOLS(psdu_len) * ZB_SYMBOL_US)

#define ZB_RX_SAMPLE_HZ 16000000u
#define ZB_RX_SPC 8u      /**< RX samples per 0.5 us chip. */
#define ZB_RX_SPS 256u    /**< RX samples per symbol. */
#define ZB_RX_BLOCK 1024u /**< Samples in the nominal 64 us receive block. */
#define ZB_RX_US(us) ((us) * 16u) /**< Microseconds to RX samples. */

#define ZB_TX_SAMPLE_HZ 40000000u
#define ZB_TX_SPC 20u  /**< TX samples per 0.5 us chip period. */
#define ZB_TX_SPS 640u /**< TX samples per symbol. */

/**
 * 32-chip sequence of data symbol s (0..15). Bit 31 is the first chip on air; even chips
 * (bit 31, 29, ...) go to I, odd chips to Q. A 1 bit is a positive half-sine pulse.
 */
static inline uint32_t zb_chip_seq(unsigned s)
{
    const uint32_t base = (s & 8u) ? 0x8C96077Bu : 0xD9C3522Eu;
    const unsigned n = 4u * (s & 7u);
    return n ? (base >> n) | (base << (32u - n)) : base;
}

/**
 * The 31 phase-rotation directions inside symbol s, as a differential (MSK) detector sees
 * them: bit 30 is the transition chip0->chip1. Independent of neighbouring symbols. A
 * spectrally inverted receiver sees all 31 bits complemented, and codes s and s^8 are exact
 * complements, so inversion MUST be resolved from the preamble/SFD, never per symbol.
 */
static inline uint32_t zb_transition_code(unsigned s)
{
    const uint32_t c = zb_chip_seq(s);
    return (c ^ (c >> 1) ^ 0x55555555u) & 0x7FFFFFFFu;
}

/**
 * One octet of the reflected CCITT CRC (poly 0x8408), table-free so it never touches flash.
 *   802.15.4 FCS : init 0x0000, no final XOR, sent low octet first. Running it over a PSDU
 *                  including its FCS gives 0 when good. Check "123456789" = 0x2189.
 *   HDLC (X.25)  : init 0xFFFF, final XOR 0xFFFF, sent low octet first. Running it over data
 *                  plus FCS gives 0xF0B8 when good. Check "123456789" = 0x906E.
 */
static inline uint16_t zb_crc16_update(uint16_t crc, uint8_t octet)
{
    uint32_t x = (crc ^ octet) & 0xffu;
    x = (x ^ (x << 4)) & 0xffu;
    return (uint16_t)((crc >> 8) ^ (x << 8) ^ (x << 3) ^ (x >> 4));
}

/** 802.15.4 FCS over n octets. */
static inline uint16_t zb_fcs16(const uint8_t *data, size_t n)
{
    uint16_t crc = 0;
    while (n--)
        crc = zb_crc16_update(crc, *data++);
    return crc;
}

/** Compute the FCS over psdu[0..len-3] and store it in the last two octets. len >= 2. */
static inline void zb_psdu_set_fcs(uint8_t *psdu, size_t len)
{
    const uint16_t crc = zb_fcs16(psdu, len - ZB_FCS_LEN);
    psdu[len - 2u] = (uint8_t)crc;
    psdu[len - 1u] = (uint8_t)(crc >> 8);
}

#endif /* ZB_PHY_H */
