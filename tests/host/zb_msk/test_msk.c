// SPDX-License-Identifier: AGPL-3.0-or-later
/* The direction words of zb_msk against the O-QPSK definition, and through the demodulator. */
#include <math.h>

#include "refmod.h"
#include "zb_demod.h"
#include "zb_msk.h"
#include "zbtest.h"

/* Quarter turns: chip c peaks on I (0 or 2) when c is even, on Q (1 or 3) when c is odd. */
static unsigned peak_of(unsigned c, bool chip) { return (c & 1u) ? (chip ? 1u : 3u) : (chip ? 0u : 2u); }

TEST(every_turn_ends_on_the_chip)
{
    for (unsigned s = 0; s < 16; s++)
        for (unsigned prev = 0; prev < 2; prev++) {
            const uint32_t chips = refmod_chips[s], dir = zb_msk_symbol(s, prev != 0);
            unsigned phase = peak_of(31, prev != 0); /* the chip before chip 0 is an odd one */
            for (unsigned k = 0; k < 32; k++) {
                phase = (phase + ((dir >> (31u - k)) & 1u ? 1u : 3u)) & 3u;
                CHECK_EQ(phase, peak_of(k, (chips >> (31u - k)) & 1u));
            }
        }
}

TEST(frame_layout)
{
    uint32_t words[ZB_MSK_SYMBOLS_MAX];
    uint8_t psdu[127] = {0x02, 0x00, 0x5A, 0x67, 0x48};
    CHECK_EQ(zb_msk_frame(words, psdu, 4), 0);
    CHECK_EQ(zb_msk_frame(words, psdu, 128), 0);
    CHECK_EQ(zb_msk_frame(words, psdu, 5), 22);
    CHECK_EQ(words[0], zb_msk_symbol(0, true));
    for (unsigned k = 1; k < 8; k++)
        CHECK_EQ(words[k], zb_msk_symbol(0, (refmod_chips[0] & 1u) != 0));
    CHECK_EQ(words[8], zb_msk_symbol(7, (refmod_chips[0] & 1u) != 0));  /* SFD 0xA7, low nibble first */
    CHECK_EQ(words[9], zb_msk_symbol(10, (refmod_chips[7] & 1u) != 0));
    CHECK_EQ(words[10], zb_msk_symbol(5, (refmod_chips[10] & 1u) != 0)); /* length 5 */
    CHECK_EQ(zb_msk_frame(words, psdu, 127), ZB_MSK_SYMBOLS_MAX);
}

static struct {
    unsigned ends, good;
    uint8_t len;
    uint8_t psdu[ZB_PSDU_MAX];
} got;

static bool on_event(void *ctx, const zb_demod_event_t *ev)
{
    (void)ctx;
    if (ev->kind == ZB_DEMOD_EV_END) {
        got.ends++;
        got.good += ev->fcs_ok;
        got.len = ev->len;
        memcpy(got.psdu, ev->psdu, ev->len);
    }
    return true;
}

static zb_demod_t demod;
static uint32_t samples[1024 + ZB_MSK_SYMBOLS_MAX * 256 + 1024];

/* A carrier of constant amplitude that turns as the words say, 8 samples per chip, either way round. */
static void through_demod(const uint8_t *psdu, unsigned len, bool mirrored)
{
    uint32_t words[ZB_MSK_SYMBOLS_MAX];
    const unsigned symbols = zb_msk_frame(words, psdu, len);
    REQUIRE(symbols == ZB_PPDU_SYMBOLS(len));
    unsigned n = 0;
    for (; n < 1024; n++)
        samples[n] = zb_port_rx_word(0, 0, 64);
    double phase = 0.7;
    for (unsigned s = 0; s < symbols; s++)
        for (unsigned k = 0; k < 32; k++) {
            const bool up = ((words[s] >> (31u - k)) & 1u) != 0;
            for (unsigned j = 0; j < 8; j++) {
                phase += (up != mirrored ? 1.0 : -1.0) * 3.14159265358979323846 / 16.0;
                samples[n++] = zb_port_rx_word((int32_t)lround(200.0 * cos(phase)),
                                               (int32_t)lround(200.0 * sin(phase)), 64);
            }
        }
    for (unsigned k = 0; k < 1024; k++)
        samples[n++] = zb_port_rx_word(0, 0, 64);
    memset(&got, 0, sizeof got);
    zb_demod_reset(&demod);
    for (unsigned at = 0; at < n;) {
        const unsigned used = zb_demod_feed(&demod, samples + at, n - at, at);
        REQUIRE(used != 0);
        at += used;
    }
    CHECK_EQ(got.ends, 1);
    CHECK_EQ(got.good, 1);
    CHECK_EQ(got.len, len);
    CHECK_MEM(got.psdu, psdu, len);
}

TEST(the_demodulator_decodes_it)
{
    zb_demod_init(&demod, on_event, NULL);
    uint64_t seed = 11;
    uint8_t psdu[ZB_PSDU_MAX];
    static const uint8_t lengths[] = {5, 6, 12, 20, 64, 127};
    for (unsigned k = 0; k < sizeof lengths; k++)
        for (unsigned mirrored = 0; mirrored < 2; mirrored++) {
            refmod_random_psdu(psdu, lengths[k], &seed);
            through_demod(psdu, lengths[k], mirrored != 0);
        }
}

ZBTEST_MAIN()
