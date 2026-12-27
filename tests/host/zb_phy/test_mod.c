// SPDX-License-Identifier: AGPL-3.0-or-later
/* Modulator against the definition in zb_mod.h, computed independently in floating point. */
#include <math.h>

#include "refmod.h"
#include "zb_mod.h"
#include "zbtest.h"

static zb_mod_lut_t lut;
static uint32_t a_buf[170400], b_buf[170400];

static uint8_t random_frame(uint8_t *psdu, uint8_t len, uint64_t *seed)
{
    refmod_random_psdu(psdu, len, seed);
    return len;
}

TEST(chip_table_matches_standard)
{
    for (unsigned s = 0; s < 16; s++)
        CHECK_EQ(zb_chip_seq(s), refmod_chips[s]);
}

TEST(fcs_vectors)
{
    /* ACK with sequence 0x5A from docs/INTERFACES.md 5.4, pending 0 and 1; and an independent CRC. */
    uint8_t ack[5] = {0x02, 0x00, 0x5A, 0, 0}, want[2] = {0x67, 0x48};
    zb_psdu_set_fcs(ack, 5);
    CHECK_MEM(ack + 3, want, 2);
    uint8_t ack1[5] = {0x12, 0x00, 0x5A, 0, 0}, want1[2] = {0xF2, 0xCD};
    zb_psdu_set_fcs(ack1, 5);
    CHECK_MEM(ack1 + 3, want1, 2);
    uint64_t seed = 3;
    uint8_t psdu[127];
    for (int len = 5; len <= 127; len++) {
        random_frame(psdu, (uint8_t)len, &seed);
        CHECK_EQ(zb_fcs16(psdu, (size_t)len), 0);
        psdu[len / 2] ^= 0x10;
        CHECK(zb_fcs16(psdu, (size_t)len) != 0);
    }
}

TEST(pulse_is_rounded_sine)
{
    zb_mod_wave_t wave;
    for (int amp = 1; amp <= 511; amp++) {
        zb_mod_wave_init(&wave, amp, false, NULL);
        for (int t = 0; t < 40; t++) {
            const double want = floor(amp * sin(3.14159265358979323846 * t / 40) + 0.5);
            CHECK_EQ(wave.pulse[t], (int)want);
        }
    }
    zb_mod_wave_init(&wave, 0, false, NULL);
    CHECK_EQ(wave.pulse[20], 1);
    zb_mod_wave_init(&wave, 9999, false, NULL);
    CHECK_EQ(wave.pulse[20], 511);
}

/* All 256 symbol pairs, LUT and direct, both orientations, against the float model. */
TEST(waveform_matches_reference)
{
    uint64_t seed = 17;
    uint8_t psdu[127];
    for (int k = 0; k < 125; k++)
        psdu[k] = (uint8_t)(k * 73 + (k >> 3));
    zb_psdu_set_fcs(psdu, 127);
    (void)seed;
    for (int inv = 0; inv < 2; inv++) {
        zb_mod_wave_t direct, fast;
        zb_mod_t m, f;
        zb_mod_wave_init(&direct, ZB_MOD_AMPLITUDE_DEFAULT, inv, NULL);
        zb_mod_wave_init(&fast, ZB_MOD_AMPLITUDE_DEFAULT, inv, &lut);
        REQUIRE(zb_mod_init(&m, &direct, psdu, 127) && zb_mod_init(&f, &fast, psdu, 127));
        const uint32_t n = zb_mod_samples(&m);
        CHECK_EQ(n, 170260);
        zb_mod_render(&m, 0, a_buf, n + 40);
        zb_mod_render(&f, 0, b_buf, n + 40);
        CHECK_MEM(a_buf, b_buf, (n + 40) * sizeof *a_buf);
        uint8_t ppdu[133];
        const size_t octets = refmod_ppdu(ppdu, psdu, 127);
        double worst = 0;
        for (uint32_t k = 0; k < n + 40; k++) {
            double i, q;
            int32_t mi, mq;
            refmod_iq(ppdu, octets, k / 20.0, &i, &q);
            zb_port_tx_unpack(a_buf[k], &mi, &mq);
            worst = fmax(worst, fabs(mi - 230 * i));
            worst = fmax(worst, fabs(mq - (inv ? -230 : 230) * q));
        }
        CHECK(worst <= 0.51);
    }
}

TEST(every_symbol_lut_equals_direct)
{
    for (int inv = 0; inv < 2; inv++) {
        zb_mod_wave_t direct, fast;
        zb_mod_wave_init(&direct, 511, inv, NULL);
        zb_mod_wave_init(&fast, 511, inv, &lut);
        uint8_t psdu[127];
        for (unsigned v = 0; v < 256; v += 100) {
            for (unsigned k = 0; k < 127; k++)
                psdu[k] = (uint8_t)(v + k);
            zb_mod_t m, f;
            REQUIRE(zb_mod_init(&m, &direct, psdu, 127) && zb_mod_init(&f, &fast, psdu, 127));
            zb_mod_render(&m, 0, a_buf, 170300);
            zb_mod_render(&f, 0, b_buf, 170300);
            CHECK_MEM(a_buf, b_buf, 170300 * sizeof *a_buf);
        }
    }
}

TEST(incremental_equals_one_shot)
{
    uint64_t seed = 5;
    uint32_t r = 77;
    uint8_t psdu[127];
    static const uint8_t lens[4] = {5, 12, 50, 127};
    for (int l = 0; l < 4; l++)
        for (int with_lut = 0; with_lut < 2; with_lut++) {
            zb_mod_wave_t wave;
            zb_mod_t m;
            zb_mod_wave_init(&wave, 230, l & 1, with_lut ? &lut : NULL);
            REQUIRE(zb_mod_init(&m, &wave, psdu, random_frame(psdu, lens[l], &seed)));
            const uint32_t n = zb_mod_samples(&m) + 100;
            zb_mod_render(&m, 0, a_buf, n);
            memset(b_buf, 0xEE, n * sizeof *b_buf);
            for (uint32_t pos = 0; pos < n;) {
                uint32_t part = zbtest_rand(&r) % (l == 3 ? 2000 : 97);
                part = part > n - pos ? n - pos : part;
                zb_mod_render(&m, pos, b_buf + pos, part);
                pos += part;
            }
            CHECK_MEM(b_buf, a_buf, n * sizeof *a_buf);
        }
}

TEST(render_writes_only_its_range)
{
    zb_mod_wave_t wave;
    zb_mod_t m;
    uint8_t psdu[5] = {2, 0, 9, 0, 0};
    zb_mod_wave_init(&wave, 230, false, &lut);
    REQUIRE(zb_mod_init(&m, &wave, psdu, 5));
    for (uint32_t pos = 0; pos < 14200; pos += 7) {
        a_buf[0] = a_buf[24] = 0xDEADBEEF;
        zb_mod_render(&m, pos, a_buf + 1, 23);
        CHECK(a_buf[0] == 0xDEADBEEF && a_buf[24] == 0xDEADBEEF);
    }
    zb_mod_render(&m, 1000000, a_buf, 3); /* far behind the end */
    CHECK_EQ(a_buf[0] | a_buf[1] | a_buf[2], 0);
}

TEST(ack_patch)
{
    zb_mod_wave_t wave;
    zb_mod_wave_init(&wave, 230, false, &lut);
    for (unsigned a = 0; a < 256; a += 15) {
        const unsigned b = a * 7 + 3;
        uint8_t old[5] = {0x02, 0, (uint8_t)a, 0, 0}, new[5] = {0x12, 0, (uint8_t)b, 0, 0};
        zb_psdu_set_fcs(old, 5);
        zb_psdu_set_fcs(new, 5);
        zb_mod_t m, p;
        REQUIRE(zb_mod_init(&m, &wave, old, 5) && zb_mod_init(&p, &wave, new, 5));
        CHECK_EQ(zb_mod_samples(&m), 14100);
        zb_mod_render(&m, 0, a_buf, 14120);
        zb_mod_patch(&p, 13, 1, a_buf);
        zb_mod_patch(&p, 16, 2, a_buf);
        for (uint32_t s = 18; s < 22; s++)
            zb_mod_patch(&p, s, 1, a_buf);
        zb_mod_render(&p, 0, b_buf, 14120);
        CHECK_MEM(a_buf, b_buf, 14120 * sizeof *a_buf);
    }
}

TEST(length_limits)
{
    zb_mod_wave_t wave;
    zb_mod_t m, before;
    uint8_t psdu[127] = {0};
    zb_mod_wave_init(&wave, 230, false, NULL);
    memset(&m, 0x5A, sizeof m);
    before = m;
    CHECK(!zb_mod_init(&m, &wave, psdu, 4));
    CHECK(!zb_mod_init(&m, &wave, psdu, 128));
    CHECK(!zb_mod_init(&m, &wave, psdu, 0));
    CHECK_MEM(&m, &before, sizeof m);
}

TEST(bank_plan)
{
    zb_mod_wave_t wave;
    uint8_t psdu[127] = {0};
    zb_mod_wave_init(&wave, 230, false, NULL);
    for (int len = 5; len <= 127; len++)
        for (uint32_t seam = 0; seam <= 14; seam += 14) {
            zb_mod_t m;
            REQUIRE(zb_mod_init(&m, &wave, psdu, (uint8_t)len));
            const uint32_t banks = zb_mod_bank_count(&m, 24);
            CHECK_EQ(banks, (ZB_PPDU_SYMBOLS((unsigned)len) + 23u) / 24u);
            uint32_t at = 0;
            for (uint32_t k = 0; k < banks; k++) {
                const zb_mod_bank_t b = zb_mod_bank(&m, 24, seam, k);
                CHECK_EQ(b.pos, at + (k ? seam : 0));
                CHECK(b.count >= 256 && b.count <= 16380);
                at = b.pos + b.count;
            }
            CHECK_EQ(at, zb_mod_samples(&m) + 20);
            if (len == 5)
                CHECK_EQ(banks, 1);
            if (len == 127)
                CHECK_EQ(banks, 12);
        }
}

ZBTEST_MAIN()
