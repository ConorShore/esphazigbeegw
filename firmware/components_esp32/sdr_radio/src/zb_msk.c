// SPDX-License-Identifier: AGPL-3.0-or-later
/* zb_msk.c - see zb_msk.h. */
#include "zb_msk.h"

uint32_t zb_msk_symbol(unsigned s, bool prev_chip)
{
    /* Inside a symbol the directions are what a differential detector sees. The first one joins this
     * symbol to the one before: chip 0 is an even chip, and from an odd chip to an even one the phase
     * turns forwards when the two differ. */
    const bool first = (zb_chip_seq(s) >> 31) != 0;
    return zb_transition_code(s) | (first != prev_chip ? 0x80000000u : 0u);
}

unsigned zb_msk_frame(uint32_t *out, const uint8_t *psdu, unsigned len)
{
    if (len < ZB_PSDU_MIN || len > ZB_PSDU_MAX)
        return 0;
    unsigned n = 0;
    bool prev = true;
    for (unsigned o = 0; o < ZB_PPDU_OVERHEAD + len; o++) {
        const unsigned octet = o < 4u ? 0u : o == 4u ? 0xA7u : o == 5u ? len : psdu[o - ZB_PPDU_OVERHEAD];
        for (unsigned half = 0; half < 2u; half++) {
            const unsigned s = (octet >> (4u * half)) & 15u;
            out[n++] = zb_msk_symbol(s, prev);
            prev = (zb_chip_seq(s) & 1u) != 0;
        }
    }
    return n;
}
