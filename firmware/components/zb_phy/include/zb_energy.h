// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * zb_energy.h - received power from raw samples: RSSI, CCA and energy scan.
 *
 * Accumulate over any number of blocks, then convert once. Power is the AC power
 * E|x|^2 - |E x|^2 (the zero-IF receiver has a DC spur at the channel centre).
 * Nothing in the driver maps samples to dBm, so conversion needs a calibration; the default
 * one is a placeholder.
 *
 * One accumulator belongs to one thread. No allocation, no float, no flash access.
 */
#ifndef ZB_ENERGY_H
#define ZB_ENERGY_H

#include <stdbool.h>
#include <stdint.h>

#include "zb_phy.h"
#include "zb_phy_port.h"

/** Running sums. All-zero is the valid empty state. At most 2^20 used samples per reset. */
typedef struct {
    uint64_t sum_sq; /**< Sum of I*I + Q*Q. */
    int32_t sum_i;
    int32_t sum_q;
    uint32_t n;        /**< Samples used. */
    uint32_t sum_gain; /**< Sum of gain indices, for the mean. */
    uint8_t gain_min;  /**< Undefined while n == 0. */
    uint8_t gain_max;
} zb_energy_t;

/**
 * Conversion to dBm, in 1/256 dB:
 *   dbm_q8 = 10*log10(power)*256 + offset_q8 - gain_q8(index)
 * where power is in LSB^2 and gain_q8(index) = table ? table[index] : index * slope_q8.
 * index is the rounded mean gain index, clamped to table_len - 1 when a table is used.
 */
typedef struct {
    int32_t offset_q8;
    int32_t slope_q8;     /**< dB/256 per gain index, used when table is NULL. */
    const int16_t *table; /**< Must be in internal RAM on target. */
    uint8_t table_len;
} zb_energy_cal_t;

/** Placeholder: a full-scale tone at gain index 0 reads -20 dBm, 1 dB per index. A GUESS. */
#define ZB_ENERGY_CAL_DEFAULT { .offset_q8 = -18987, .slope_q8 = 256, .table = 0, .table_len = 0 }

/** "No measurement". As a CCA threshold it means "energy CCA off". */
#define ZB_DBM_INVALID (-128)

/** Empty the accumulator. */
void zb_energy_reset(zb_energy_t *e);

/**
 * Add samples words[0], words[stride], ... below n. stride >= 1. HOT: with stride 8 a
 * 1024-sample block must cost under 1500 cycles.
 */
void zb_energy_add(zb_energy_t *e, const uint32_t *words, uint32_t n, uint32_t stride);

/** dst += src, e.g. to combine two 64 us blocks into one 128 us CCA window. */
void zb_energy_merge(zb_energy_t *dst, const zb_energy_t *src);

/** Mean AC power in LSB^2, rounded down; 0 when empty. A full-scale tone gives 511^2 = 261121. */
uint32_t zb_energy_power(const zb_energy_t *e);

/** Integer 10*log10(x) in 1/256 dB, error at most 0.05 dB. x == 0 returns INT32_MIN / 2. */
int32_t zb_db_q8(uint32_t x);

/** dBm, rounded to nearest and clamped to -127..127; ZB_DBM_INVALID when empty. Zero power
 *  gives -127. */
int8_t zb_energy_dbm(const zb_energy_t *e, const zb_energy_cal_t *cal);

#endif /* ZB_ENERGY_H */
