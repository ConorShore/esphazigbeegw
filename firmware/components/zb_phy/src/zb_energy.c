// SPDX-License-Identifier: AGPL-3.0-or-later
/* zb_energy.c - see zb_energy.h. */
#include "zb_energy.h"

#include <string.h>

void zb_energy_reset(zb_energy_t *e) { memset(e, 0, sizeof *e); }

/** Exact gain bookkeeping for a run in which the gain index changed (AGC step). */
static void add_gains(zb_energy_t *e, const uint32_t *words, uint32_t n, uint32_t stride)
{
    for (uint32_t k = 0; k < n; k += stride) {
        const uint8_t g = (uint8_t)zb_port_rx_gain(words[k]);
        e->sum_gain += g;
        if (g < e->gain_min)
            e->gain_min = g;
        if (g > e->gain_max)
            e->gain_max = g;
        if (stride >= n - k)
            break;
    }
}

void zb_energy_add(zb_energy_t *e, const uint32_t *words, uint32_t n, uint32_t stride)
{
    if (!n)
        return;
    const uint32_t first = words[0];
    const uint32_t gain = zb_port_rx_gain(first);
    if (!e->n) {
        e->gain_min = (uint8_t)gain;
        e->gain_max = (uint8_t)gain;
    }
    uint32_t left = (n - 1u) / stride + 1u; /* samples to use */
    e->n += left;

    uint32_t changed = 0;
    int32_t si = e->sum_i, sq = e->sum_q;
    uint32_t at = 0;
    const uintptr_t step = stride * sizeof *words;
    while (left) {
        /* 4095 samples of at most 2^19 each fit 32 bits; the 64-bit sum is updated per chunk. */
        uint32_t run = left < 4095u ? left : 4095u;
        uint32_t sum = 0;
        left -= run;
        const uint32_t *w = (const uint32_t *)((uintptr_t)words + at * sizeof *words);
        at += run * stride;
        for (; run; run--) {
            const uint32_t x = *w;
            const int32_t i = zb_port_rx_i(x), q = zb_port_rx_q(x);
            /* The step past the last sample used is never dereferenced; integers keep it defined. */
            w = (const uint32_t *)((uintptr_t)w + step);
            changed |= x ^ first;
            si += i;
            sq += q;
            sum += (uint32_t)(i * i);
            sum += (uint32_t)(q * q);
        }
        e->sum_sq += sum;
    }
    e->sum_i = si;
    e->sum_q = sq;

    /* The gain normally stands still: XOR shows that without a minimum and maximum per sample. */
    if (zb_port_rx_gain(changed)) {
        add_gains(e, words, n, stride);
    } else {
        e->sum_gain += gain * ((n - 1u) / stride + 1u);
        if (gain < e->gain_min)
            e->gain_min = (uint8_t)gain;
        if (gain > e->gain_max)
            e->gain_max = (uint8_t)gain;
    }
}

void zb_energy_merge(zb_energy_t *dst, const zb_energy_t *src)
{
    if (!src->n)
        return;
    if (!dst->n || src->gain_min < dst->gain_min)
        dst->gain_min = src->gain_min;
    if (!dst->n || src->gain_max > dst->gain_max)
        dst->gain_max = src->gain_max;
    dst->sum_sq += src->sum_sq;
    dst->sum_i += src->sum_i;
    dst->sum_q += src->sum_q;
    dst->sum_gain += src->sum_gain;
    dst->n += src->n;
}

/** Mean AC power times 2^shift, rounded down; shift <= 12. e->n must not be 0. */
static uint32_t power_scaled(const zb_energy_t *e, unsigned shift)
{
    /* (n * sum_sq - |sum|^2) / n^2. With n <= 2^20 every term is below 2^60. */
    const uint64_t n = e->n;
    const int64_t i = e->sum_i, q = e->sum_q;
    const uint64_t ac = n * e->sum_sq - (uint64_t)(i * i + q * q), square = n * n;
    const uint64_t whole = ac / square;
    if (!shift)
        return (uint32_t)whole;
    return (uint32_t)((whole << shift) + ((ac - whole * square) << shift) / square);
}

uint32_t zb_energy_power(const zb_energy_t *e) { return e->n ? power_scaled(e, 0) : 0u; }

int32_t zb_db_q8(uint32_t x)
{
    /* log2(1 + k/32) in Q16, linearly interpolated: error below 0.001 dB. */
    static const uint32_t log2_q16[33] = {
        0,     2909,  5732,  8473,  11136, 13727, 16248, 18704, 21098, 23433, 25711,
        27936, 30109, 32234, 34312, 36346, 38336, 40286, 42196, 44068, 45904, 47705,
        49472, 51207, 52911, 54584, 56229, 57845, 59434, 60997, 62534, 64047, 65536,
    };
    if (!x)
        return INT32_MIN / 2;
    const uint32_t lz = (uint32_t)__builtin_clz(x);
    const uint32_t frac = (x << lz) << 1; /* mantissa without its leading one, Q32 */
    const uint32_t k = frac >> 27;
    const uint32_t f = (frac >> 11) & 0xffffu;
    const uint32_t lg = log2_q16[k] + (((log2_q16[k + 1u] - log2_q16[k]) * f) >> 16);
    /* 10*log10(2)*256 = 770.637; in Q5 24660. */
    return (int32_t)(((31u - lz) * 24660u + ((lg * 24660u) >> 16) + 16u) >> 5);
}

int8_t zb_energy_dbm(const zb_energy_t *e, const zb_energy_cal_t *cal)
{
    if (!e->n)
        return ZB_DBM_INVALID;
    /* With 8 fraction bits: noise of 1 or 2 LSB would otherwise read up to 1 dB low. */
    const uint32_t power = power_scaled(e, 8);
    if (!power)
        return -127;
    uint32_t index = (e->sum_gain + e->n / 2u) / e->n;
    int32_t gain;
    if (cal->table && cal->table_len) {
        if (index >= cal->table_len)
            index = cal->table_len - 1u;
        gain = cal->table[index];
    } else {
        gain = (int32_t)index * cal->slope_q8;
    }
    const int32_t dbm = (zb_db_q8(power) - 6165 + cal->offset_q8 - gain + 128) >> 8;
    return (int8_t)(dbm < -127 ? -127 : dbm > 127 ? 127 : dbm);
}
