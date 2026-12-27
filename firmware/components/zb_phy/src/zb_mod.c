// SPDX-License-Identifier: AGPL-3.0-or-later AND MIT
/*
 * zb_mod.c - see zb_mod.h.
 *
 * The symbol look-up table, the "OR the previous Q tail into the first 20 words" step and the
 * bank/seam arithmetic are adapted from daniloc/esp32s3-zigbee-sdr (src/live.h prepareAck/init,
 * src/uplink.h fill, src/radio.h stage), MIT License, Copyright (c) 2026 Danilo Campos.
 */
#include "zb_mod.h"

#include <string.h>

/* sin(pi*k/40) in Q22, k = 0..20. 511 * 2^22 still fits an unsigned 32-bit product. */
static const uint32_t quarter_sine[21] = {
    0, 329081, 656134, 979141, 1296111, 1605091, 1904174,
    2191518, 2465350, 2723983, 2965821, 3189374, 3393263, 3576232,
    3737152, 3875032, 3989020, 4078415, 4142665, 4181374, 4194304,
};

/** Sign of chip k (0 = first on air) of a chip word: +1 or -1. */
ZB_ALWAYS_INLINE int32_t chip_sign(uint32_t chips, uint32_t k)
{
    return (int32_t)((chips >> (31u - k)) & 1u) * 2 - 1;
}

/** Data symbol number n of the frame. */
ZB_ALWAYS_INLINE unsigned symbol_at(const zb_mod_t *mod, uint32_t n)
{
    return (unsigned)(mod->ppdu[n >> 1] >> ((n & 1u) * 4u)) & 15u;
}

/** Word t (0..639) of symbol s in isolation, i.e. without the previous symbol's Q tail. */
ZB_ALWAYS_INLINE uint32_t symbol_word(const zb_mod_wave_t *wave, uint32_t chips, uint32_t t)
{
    /* t / 40 for t < 1024 without a division. */
    const uint32_t ci = (t * 1639u) >> 16;
    const int32_t i = chip_sign(chips, 2u * ci) * wave->pulse[t - 40u * ci];
    int32_t q = 0;
    if (t >= ZB_MOD_TAIL) {
        const uint32_t u = t - ZB_MOD_TAIL;
        const uint32_t cq = (u * 1639u) >> 16;
        q = chip_sign(chips, 2u * cq + 1u) * wave->pulse[u - 40u * cq];
        if (wave->invert_q)
            q = -q;
    }
    return zb_port_tx_word(i, q);
}

/** OR words from..to-1 (of 0..19) of the Q tail left by symbol prev into dst[0..]. */
ZB_ALWAYS_INLINE void or_tail(const zb_mod_wave_t *wave, unsigned prev, uint32_t from, uint32_t to,
                              uint32_t *dst)
{
    const bool negative = ((zb_chip_seq(prev) & 1u) != 0u) == wave->invert_q;
    const int16_t *const p = wave->pulse + ZB_MOD_TAIL;
    if (negative) {
        for (uint32_t t = from; t < to; t++)
            *dst++ |= zb_port_tx_word(0, -p[t]);
    } else {
        for (uint32_t t = from; t < to; t++)
            *dst++ |= zb_port_tx_word(0, p[t]);
    }
}

void zb_mod_wave_init(zb_mod_wave_t *wave, int amplitude, bool invert_q, zb_mod_lut_t *lut)
{
    const uint32_t a = amplitude < 1 ? 1u : amplitude > 511 ? 511u : (uint32_t)amplitude;
    for (uint32_t k = 0; k <= 20u; k++) {
        const int16_t v = (int16_t)((a * quarter_sine[k] + (1u << 21)) >> 22);
        wave->pulse[k] = v;
        if (k)
            wave->pulse[40u - k] = v;
    }
    wave->invert_q = invert_q;
    wave->lut = NULL;
    if (lut) {
        for (unsigned s = 0; s < 16u; s++) {
            const uint32_t chips = zb_chip_seq(s);
            for (uint32_t t = 0; t < ZB_TX_SPS; t++)
                lut->word[s][t] = symbol_word(wave, chips, t);
        }
        wave->lut = lut;
    }
}

bool zb_mod_init(zb_mod_t *mod, const zb_mod_wave_t *wave, const uint8_t *psdu, uint8_t len)
{
    if (len < ZB_PSDU_MIN || len > ZB_PSDU_MAX)
        return false;
    mod->wave = wave;
    mod->symbols = (uint16_t)ZB_PPDU_SYMBOLS(len);
    mod->ppdu[0] = mod->ppdu[1] = mod->ppdu[2] = mod->ppdu[3] = 0;
    mod->ppdu[4] = ZB_SFD;
    mod->ppdu[5] = len;
    memcpy(mod->ppdu + ZB_PPDU_OVERHEAD, psdu, len);
    return true;
}

uint32_t zb_mod_samples(const zb_mod_t *mod) { return ZB_TX_SPS * mod->symbols + ZB_MOD_TAIL; }

void zb_mod_render(const zb_mod_t *mod, uint32_t pos, uint32_t *dst, uint32_t n)
{
    const zb_mod_wave_t *const wave = mod->wave;
    const uint32_t body = ZB_TX_SPS * mod->symbols;
    uint32_t sym = pos / ZB_TX_SPS;
    uint32_t t = pos - sym * ZB_TX_SPS;

    while (n && pos < body) {
        const unsigned s = symbol_at(mod, sym);
        uint32_t run = ZB_TX_SPS - t;
        if (run > n)
            run = n;
        if (wave->lut) {
            memcpy(dst, wave->lut->word[s] + t, run * sizeof *dst);
        } else {
            const uint32_t chips = zb_chip_seq(s);
            for (uint32_t k = 0; k < run; k++)
                dst[k] = symbol_word(wave, chips, t + k);
        }
        if (sym && t < ZB_MOD_TAIL)
            or_tail(wave, symbol_at(mod, sym - 1u), t,
                    t + run < ZB_MOD_TAIL ? t + run : ZB_MOD_TAIL, dst);
        dst += run;
        pos += run;
        n -= run;
        t = 0;
        sym++;
    }
    if (n) {
        memset(dst, 0, n * sizeof *dst);
        const uint32_t from = pos - body;
        if (from < ZB_MOD_TAIL)
            or_tail(wave, symbol_at(mod, mod->symbols - 1u), from,
                    from + n < ZB_MOD_TAIL ? from + n : ZB_MOD_TAIL, dst);
    }
}

void zb_mod_patch(const zb_mod_t *mod, uint32_t first, uint32_t count, uint32_t *base)
{
    if (count)
        zb_mod_render(mod, ZB_TX_SPS * first, base + ZB_TX_SPS * first,
                      ZB_TX_SPS * count + ZB_MOD_TAIL);
}

uint32_t zb_mod_bank_count(const zb_mod_t *mod, uint32_t symbols_per_bank)
{
    return (mod->symbols + symbols_per_bank - 1u) / symbols_per_bank;
}

zb_mod_bank_t zb_mod_bank(const zb_mod_t *mod, uint32_t symbols_per_bank, uint32_t seam, uint32_t k)
{
    const uint32_t start = k * symbols_per_bank;
    const uint32_t end = start + symbols_per_bank;
    zb_mod_bank_t b;
    b.pos = start * ZB_TX_SPS + (k ? seam : 0u);
    b.count = (end >= mod->symbols ? ZB_TX_SPS * mod->symbols + 2u * ZB_MOD_TAIL
                                   : ZB_TX_SPS * end) - b.pos;
    return b;
}
