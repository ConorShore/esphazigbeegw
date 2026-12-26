// SPDX-License-Identifier: AGPL-3.0-or-later
/* Constants and inline helpers of zb_phy. Scaffold test: keep, and add test_mod.c etc. */
#include "zb_demod.h"
#include "zb_energy.h"
#include "zb_mod.h"
#include "zbtest.h"

TEST(crc_check_values)
{
    const uint8_t *s = (const uint8_t *)"123456789";
    CHECK_EQ(zb_fcs16(s, 9), 0x2189);
    uint16_t crc = 0xFFFF;
    for (int i = 0; i < 9; i++)
        crc = zb_crc16_update(crc, s[i]);
    CHECK_EQ(crc ^ 0xFFFF, 0x906E);
}

TEST(crc_matches_bitwise)
{
    uint32_t seed = 1;
    uint16_t a = 0, b = 0;
    for (int i = 0; i < 5000; i++) {
        const uint8_t v = (uint8_t)zbtest_rand(&seed);
        a = zb_crc16_update(a, v);
        b ^= v;
        for (int k = 0; k < 8; k++)
            b = (uint16_t)((b >> 1) ^ ((b & 1) ? 0x8408 : 0));
        REQUIRE(a == b);
    }
}

TEST(fcs_residue_is_zero)
{
    uint8_t psdu[8] = {0x03, 0x08, 0x55, 0xff, 0xff, 0x07};
    zb_psdu_set_fcs(psdu, sizeof psdu);
    CHECK_EQ(zb_fcs16(psdu, sizeof psdu), 0);
}

/* IEEE 802.15.4-2006 Table 24, symbols 0, 1 and 8. */
TEST(chip_sequences)
{
    CHECK_EQ(zb_chip_seq(0), 0xD9C3522E);
    CHECK_EQ(zb_chip_seq(1), 0xED9C3522);
    CHECK_EQ(zb_chip_seq(8), 0x8C96077B);
    for (unsigned s = 0; s < 8; s++) /* s + 8 is s with the odd (Q) chips inverted */
        CHECK_EQ(zb_chip_seq(s + 8) ^ zb_chip_seq(s), 0x55555555);
}

TEST(transition_code_distance)
{
    for (unsigned a = 0; a < 16; a++)
        for (unsigned b = 0; b < a; b++) {
            const int d = __builtin_popcount(zb_transition_code(a) ^ zb_transition_code(b));
            CHECK(d >= 13);
            CHECK_EQ(d == 31, a == b + 8);
        }
}

TEST(port_words)
{
    for (int v = -512; v < 512; v++) {
        const uint32_t r = zb_port_rx_word(v, -1 - v, 0xA5);
        CHECK_EQ(zb_port_rx_i(r), v);
        CHECK_EQ(zb_port_rx_q(r), -1 - v);
        CHECK_EQ(zb_port_rx_gain(r), 0xA5);
        int32_t i, q;
        zb_port_tx_unpack(zb_port_tx_word(v, -1 - v), &i, &q);
        CHECK_EQ(i, v);
        CHECK_EQ(q, -1 - v);
        CHECK_EQ(zb_port_tx_word(v, -1 - v), zb_port_tx_word(v, 0) | zb_port_tx_word(0, -1 - v));
    }
    CHECK_EQ(zb_port_rx_word(1, 0, 0), 1u << 10); /* RX: I high, Q low */
    CHECK_EQ(zb_port_tx_word(1, 0), 1u);          /* TX: I low, Q high */
}

TEST(air_times)
{
    CHECK_EQ(ZB_PPDU_US(5), ZB_ACK_AIR_US);
    CHECK_EQ(ZB_PPDU_US(127), 4256);
    CHECK_EQ(ZB_PPDU_SYMBOLS(127) * ZB_TX_SPS + ZB_MOD_TAIL, 170260);
    CHECK_EQ(ZB_CHANNEL_MHZ(26), 2480);
    CHECK_EQ(ZB_RX_US(64), ZB_RX_BLOCK);
    CHECK(ZB_DEMOD_LOOKAHEAD <= ZB_RX_US(2)); /* spent out of the ACK turnaround */
}

TEST(lqi_mapping)
{
    CHECK_EQ(zb_lqi_from_chip_err(0), 255);
    CHECK_EQ(zb_lqi_from_chip_err(127), 1);
    CHECK_EQ(zb_lqi_from_chip_err(128), 0);
    CHECK_EQ(zb_lqi_from_chip_err(65535), 0);
}

/* Links every stub; asserts nothing about unimplemented behaviour. */
static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    (void)ev;
    return true;
}
TEST(links)
{
    static zb_demod_t d;
    static const uint32_t silence[ZB_RX_BLOCK];
    zb_demod_init(&d, on_event, NULL);
    CHECK_EQ(zb_demod_feed(&d, silence, ZB_RX_BLOCK, 0), ZB_RX_BLOCK);
    CHECK(!zb_demod_in_frame(&d));
    zb_energy_t e;
    const zb_energy_cal_t cal = ZB_ENERGY_CAL_DEFAULT;
    zb_energy_reset(&e);
    CHECK_EQ(zb_energy_dbm(&e, &cal), ZB_DBM_INVALID);
}

ZBTEST_MAIN()
