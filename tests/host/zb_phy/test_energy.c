// SPDX-License-Identifier: AGPL-3.0-or-later
/* Energy measurement and decibel conversion. */
#include <math.h>

#include "refmod.h"
#include "zb_energy.h"
#include "zbtest.h"

static uint32_t words[40000];

static void tone(double amp, double dc_i, double dc_q, uint32_t n, uint32_t gain)
{
    for (uint32_t k = 0; k < n; k++) {
        const double p = 0.7312 * k;
        words[k] = zb_port_rx_word((int)floor(amp * cos(p) + dc_i + 0.5),
                                   (int)floor(amp * sin(p) + dc_q + 0.5), gain);
    }
}

TEST(db_table)
{
    uint32_t seed = 4;
    double worst = 0;
    for (int k = 0; k < 32; k++)
        worst = fmax(worst, fabs(zb_db_q8(1u << k) / 256.0 - 10 * log10(ldexp(1, k))));
    for (int k = 0; k < 1000; k++) {
        const uint32_t x = (zbtest_rand(&seed) >> (zbtest_rand(&seed) % 32)) | 1u;
        worst = fmax(worst, fabs(zb_db_q8(x) / 256.0 - 10 * log10(x)));
    }
    worst = fmax(worst, fabs(zb_db_q8(UINT32_MAX) / 256.0 - 10 * log10(4294967295.0)));
    printf("     zb_db_q8: worst error %.4f dB\n", worst);
    CHECK(worst <= 0.05);
    CHECK_EQ(zb_db_q8(0), INT32_MIN / 2);
}

TEST(linearity)
{
    double worst = 0;
    for (int stride = 1; stride <= 8; stride += 7)
        for (int dc = 0; dc < 3; dc++)
            for (double amp = 2; amp <= 511; amp = amp < 500 ? amp * 1.3 : amp + 11) {
                const double room = 511 - amp, d = dc * (room < 60 ? room / 2 : 30);
                tone(amp, d, -d, 2048, 0);
                zb_energy_t e;
                zb_energy_reset(&e);
                zb_energy_add(&e, words, 1024, (uint32_t)stride);
                zb_energy_add(&e, words + 1024, 1024, (uint32_t)stride);
                CHECK_EQ(e.n, 2048 / stride);
                /* The power is rounded down to a whole LSB^2: judge the best value it stands for. */
                const uint32_t p = zb_energy_power(&e);
                const double low = zb_db_q8(p) / 256.0, high = zb_db_q8(p + 1) / 256.0;
                const double want = 20 * log10(amp);
                worst = fmax(worst, want < low ? low - want : want > high ? want - high : 0);
            }
    printf("     tones 2..511 LSB: worst error %.3f dB\n", worst);
    CHECK(worst <= 0.3);
}

TEST(exact_sums)
{
    /* Against a plain 64-bit computation, across the internal chunk limit, at the extremes. */
    uint32_t seed = 9;
    for (int k = 0; k < 40000; k++)
        words[k] = k < 20000 ? zb_port_rx_word(-512, -512, 3) : zbtest_rand(&seed) & 0x000FFFFFu;
    static const uint32_t strides[5] = {1, 2, 3, 7, 50000};
    for (int s = 0; s < 5; s++)
        for (uint32_t n = 39990; n <= 40000; n += 5) {
            zb_energy_t e;
            zb_energy_reset(&e);
            zb_energy_add(&e, words, n, strides[s]);
            uint64_t sq = 0;
            int64_t si = 0, sqq = 0;
            uint32_t used = 0, gain = 0;
            for (uint32_t k = 0; k < n; k += strides[s]) {
                const int64_t i = zb_port_rx_i(words[k]), q = zb_port_rx_q(words[k]);
                sq += (uint64_t)(i * i + q * q);
                si += i;
                sqq += q;
                gain += zb_port_rx_gain(words[k]);
                used++;
            }
            CHECK_EQ(e.sum_sq, sq);
            CHECK_EQ(e.sum_i, si);
            CHECK_EQ(e.sum_q, sqq);
            CHECK_EQ(e.n, used);
            CHECK_EQ(e.sum_gain, gain);
            CHECK_EQ(e.gain_max, 3);
        }
}

TEST(gain_and_merge)
{
    zb_energy_t a, b, both;
    zb_energy_reset(&a);
    zb_energy_reset(&b);
    zb_energy_reset(&both);
    tone(100, 5, 5, 1000, 20);
    for (int k = 500; k < 600; k++)
        words[k] = (words[k] & 0xFFFFFu) | (7u << 20) * (k & 1) | (30u << 20) * !(k & 1);
    zb_energy_add(&a, words, 400, 1);
    zb_energy_add(&b, words + 400, 600, 1);
    zb_energy_add(&both, words, 1000, 1);
    CHECK_EQ(a.gain_min, 20);
    CHECK_EQ(a.gain_max, 20);
    CHECK_EQ(b.gain_min, 7);
    CHECK_EQ(b.gain_max, 30);
    zb_energy_merge(&a, &b);
    CHECK_EQ(a.sum_gain, 900 * 20 + 50 * 37);
    CHECK_EQ(zb_energy_power(&a), zb_energy_power(&both));
    CHECK_EQ(a.gain_min, 7);
    CHECK_EQ(a.gain_max, 30);
    zb_energy_t empty;
    zb_energy_reset(&empty);
    zb_energy_merge(&a, &empty);
    CHECK_EQ(a.gain_min, 7);
    zb_energy_merge(&empty, &a);
    CHECK_EQ(empty.gain_min, 7);
    CHECK_EQ(empty.n, 1000);
    zb_energy_add(&empty, words, 0, 1);
    CHECK_EQ(empty.n, 1000);
}

TEST(dbm)
{
    const zb_energy_cal_t def = ZB_ENERGY_CAL_DEFAULT;
    zb_energy_t e;
    zb_energy_reset(&e);
    CHECK_EQ(zb_energy_dbm(&e, &def), ZB_DBM_INVALID);
    CHECK_EQ(zb_energy_power(&e), 0);
    tone(511, 0, 0, 1024, 0);
    zb_energy_add(&e, words, 1024, 1);
    CHECK_EQ(zb_energy_dbm(&e, &def), -20);
    zb_energy_reset(&e);
    tone(51.1, 0, 0, 1024, 15);
    zb_energy_add(&e, words, 1024, 1);
    CHECK_EQ(zb_energy_dbm(&e, &def), -55);
    static const int16_t table[4] = {0, 256, 512, 2560};
    const zb_energy_cal_t cal = {.offset_q8 = -18987, .table = table, .table_len = 4};
    CHECK_EQ(zb_energy_dbm(&e, &cal), -50); /* index 15 is clamped to 3: 10 dB */
    zb_energy_reset(&e);
    tone(0, 33, -12, 64, 0);
    zb_energy_add(&e, words, 64, 1);
    CHECK_EQ(zb_energy_power(&e), 0);
    CHECK_EQ(zb_energy_dbm(&e, &def), -127);
    zb_energy_cal_t far = def;
    far.offset_q8 = 1000000;
    tone(100, 0, 0, 64, 0);
    zb_energy_add(&e, words, 64, 1);
    CHECK_EQ(zb_energy_dbm(&e, &far), 127);
}

ZBTEST_MAIN()
