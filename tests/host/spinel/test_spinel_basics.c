// SPDX-License-Identifier: AGPL-3.0-or-later
/* Constants of spinel. Scaffold test: keep, and add test_hdlc.c, test_codec.c, test_rcp.c. */
#include "spinel_codec.h"
#include "spinel_hdlc.h"
#include "spinel_proto.h"
#include "spinel_rcp.h"
#include "vectors.h"
#include "zb_phy.h"
#include "zbtest.h"

TEST(header_fields)
{
    CHECK_EQ(SPINEL_HEADER_IID(0x9E), 1);
    CHECK_EQ(SPINEL_HEADER_TID(0x9E), 14);
    CHECK_EQ(0x81 & SPINEL_HEADER_FLAG_MASK, SPINEL_HEADER_FLAG);
}

TEST(reset_reasons_match_spinel)
{
    CHECK_EQ(RCP_RESET_POWER_ON, SPINEL_STATUS_RESET_POWER_ON);
    CHECK_EQ(RCP_RESET_SOFTWARE, SPINEL_STATUS_RESET_SOFTWARE);
}

TEST(buffer_sizes)
{
    /* header, command, property, then the receive record for a 127-octet PSDU */
    CHECK(3 + 2 + 127 + 1 + 1 + 2 + (2 + 10) + (2 + 1) + (2 + 5) <= (int)SPINEL_TX_FRAME_MAX);
    /* header, command, property, counts, both stats structs */
    CHECK(4 + 2 + 4 * (RCP_RADIO_STATS_WORDS + SPINEL_RCP_STATS_WORDS) <= SPINEL_TX_FRAME_MAX);
    CHECK(4 + 8 * 2 * RCP_SRC_MATCH_MAX <= SPINEL_RX_FRAME_MAX);
}

/* The vectors were made by another program; check them with our CRC primitive. */
TEST(vectors_have_good_fcs)
{
    for (size_t v = 0; v < sizeof spinel_vectors / sizeof spinel_vectors[0]; v++) {
        const spinel_vector_t *x = &spinel_vectors[v];
        uint16_t crc = HDLC_FCS_INIT;
        size_t n = 0;
        for (size_t i = 1; i + 1 < x->wire_len; i++) {
            uint8_t b = x->wire[i];
            if (b == HDLC_ESCAPE)
                b = x->wire[++i] ^ HDLC_XOR;
            if (n < x->payload_len)
                CHECK_EQ(b, x->payload[n]);
            n++;
            crc = zb_crc16_update(crc, b);
        }
        CHECK_EQ(n, x->payload_len + 2);
        CHECK_EQ(crc, HDLC_FCS_GOOD);
    }
}

/* Links the stubs; asserts nothing about unimplemented behaviour. */
TEST(links)
{
    uint8_t buf[16];
    hdlc_decoder_t d;
    hdlc_decoder_init(&d, buf, sizeof buf);
    CHECK_EQ(hdlc_decoder_push(&d, HDLC_FLAG), HDLC_NONE);
    spinel_writer_t w;
    spinel_writer_init(&w, buf, sizeof buf);
    CHECK(w.ok);
    CHECK_EQ(w.len, 0);
    CHECK(sizeof(spinel_rcp_t) < 4096);
}

ZBTEST_MAIN()
