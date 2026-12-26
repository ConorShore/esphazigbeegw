// SPDX-License-Identifier: AGPL-3.0-or-later
/* Tests written by the reviewer, trying to break the component. The wire format is produced by a
 * separate bit-by-bit encoder in this file, never by hdlc_encode. */
#include <string.h>

#include "rig.h"
#include "zbtest.h"

static rig_t r;

static uint16_t crc_bits(uint16_t crc, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < 8; k++) {
            const unsigned bit = (crc ^ (unsigned)(p[i] >> k)) & 1u;
            crc = (uint16_t)((crc >> 1) ^ (bit ? 0x8408u : 0u));
        }
    return crc;
}

/* escape_all: legal for a sender, and the longest possible form of a frame. XON and XOFF cannot be
 * the second octet, so 0x31 and 0x33 stay as they are. */
static size_t naive(uint8_t *out, const uint8_t *p, size_t n, bool escape_all, bool open_flag)
{
    static uint8_t body[1200];
    memcpy(body, p, n);
    const uint16_t fcs = (uint16_t)~crc_bits(0xFFFF, p, n);
    body[n] = (uint8_t)fcs;
    body[n + 1] = (uint8_t)(fcs >> 8);
    size_t at = 0;
    if (open_flag)
        out[at++] = 0x7E;
    for (size_t i = 0; i < n + 2; i++) {
        const uint8_t b = body[i];
        const bool need = b == 0x7E || b == 0x7D || b == 0x11 || b == 0x13 || b == 0xF8;
        if (need || (escape_all && b != 0x31 && b != 0x33 && b != 0x5E)) {
            out[at++] = 0x7D;
            out[at++] = b ^ 0x20;
        } else {
            out[at++] = b;
        }
    }
    out[at++] = 0x7E;
    return at;
}

static void enable(void)
{
    rig_init(&r);
    SEND("81 03 20 01");
    SEND("81 03 37 01");
    r.out_head = r.out_count = 0;
    r.calls[0] = 0;
}

/* Every legal length and both illegal neighbours; contents that all need escaping. */
TEST(stream_raw_every_length)
{
    static const uint8_t fill[] = {0x7E, 0x7D, 0x11, 0x13, 0xF8, 0x00, 0xFF};
    for (unsigned len = 0; len <= 200; len++) {
        uint8_t p[300], wire[700];
        size_t n = 0;
        p[n++] = 0x85;
        p[n++] = 0x03;
        p[n++] = 0x71;
        p[n++] = (uint8_t)len;
        p[n++] = 0;
        for (unsigned i = 0; i < len; i++)
            p[n++] = fill[(i + len) % sizeof fill];
        p[n++] = 0x1A; /* channel 26 */
        enable();
        rig_feed(&r, wire, naive(wire, p, n, len & 1, true), 3);
        CHECK_EQ(r.rcp.stats.hdlc_errors, 0);
        if (len >= 5 && len <= 127) {
            REQUIRE(r.tx_count == 1);
            CHECK_EQ(r.tx[0].len, len); /* both FCS octets count */
            CHECK_MEM(r.tx[0].psdu, p + 5, len);
            CHECK_EQ(r.tx[0].channel, 26);
            CHECK_EQ(r.tx[0].rx_channel_after, 26);
            EXPECT_CALLS("submit_tx(5)");
        } else {
            CHECK_EQ(r.tx_count, 0);
            EXPECT("85 06 00 03");
        }
        RIG_DONE();
    }
}

static rcp_rx_frame_t in[RCP_RX_QUEUE_LEN];
static unsigned in_count;
static void deliver_all(void *p)
{
    rig_t *g = p;
    for (unsigned i = 0; i < in_count; i++)
        g->cb.rx_frame(g->cb_ctx, &in[i]);
}

/* A full receive ring in one process() call: order, and the length field at both ends. */
TEST(sixteen_received_frames_back_to_back)
{
    enable();
    in_count = RCP_RX_QUEUE_LEN;
    for (unsigned i = 0; i < in_count; i++) {
        in[i] = (rcp_rx_frame_t){.timestamp_us = i, .rssi_dbm = (int8_t)(-20 - (int)i),
                                 .lqi = (uint8_t)i, .channel = 11, .len = i & 1 ? 127 : 5};
        memset(in[i].psdu, (int)(0x70 + i), sizeof in[i].psdu);
    }
    rig_process(&r, deliver_all);
    REQUIRE(r.out_count == 16);
    for (unsigned i = 0; i < in_count; i++) {
        const uint8_t *o = r.out[i].data;
        const size_t len = in[i].len;
        CHECK_EQ(r.out[i].len, 3 + 2 + len + 4 + 12 + 3 + 7);
        CHECK_EQ(o[3] | o[4] << 8, len);
        CHECK_MEM(o + 5, in[i].psdu, len);
        CHECK_EQ((int8_t)o[5 + len], -20 - (int)i);
        CHECK_EQ(o[5 + len + 4], 10); /* PHY struct */
        CHECK_EQ(o[5 + len + 6], 11);
        CHECK_EQ(o[5 + len + 7], i);
        CHECK_EQ(o[5 + len + 8], i);
    }
    r.out_head = r.out_count = 0;
    RIG_DONE();
}

/* 14 transmits, a GET and a RESET in one buffer, with one flag between frames. */
TEST(one_buffer_many_commands_shared_flags)
{
    enable();
    uint8_t wire[2000];
    size_t at = 0;
    wire[at++] = 0x7E;
    for (uint8_t tid = 1; tid <= 14; tid++) {
        const uint8_t p[] = {(uint8_t)(0x80 | tid), 3, 0x71, 5, 0, 1, 0, tid, 0, 0, 15};
        at += naive(wire + at, p, sizeof p, false, false);
    }
    const uint8_t get[] = {0x8F, 2, 0x21}, reset[] = {0x81, 1, 2};
    at += naive(wire + at, get, sizeof get, false, false);
    spinel_rcp_rx(&r.rcp, wire, at);
    CHECK_EQ(r.tx_count, 14);
    for (uint8_t tid = 1; tid <= 14; tid++) {
        CHECK_EQ(r.tx[tid - 1].tid, tid);
        CHECK_EQ(r.tx[tid - 1].psdu[2], tid);
    }
    EXPECT("8F 06 21 0B");
    r.calls[0] = 0;
    spinel_rcp_rx(&r.rcp, wire, naive(wire, reset, sizeof reset, false, false));
    EXPECT_CALLS("reset()");
    EXPECT("80 06 00 70");
    RIG_DONE();
}

/* The longest frame the header promises, fully escaped, then one octet more. */
TEST(longest_command_and_one_more)
{
    static uint8_t p[1100], wire[2400];
    const uint8_t head[] = {0x83, 0x03, 0x85, 0x26}; /* SET SRC_MATCH_EXT */
    memcpy(p, head, 4);
    for (size_t i = 4; i < sizeof p; i++)
        p[i] = (uint8_t)(i * 7);
    rig_init(&r);
    /* 4 + 128 * 8 = 1028 is the largest list the implementation passes on */
    rig_feed(&r, wire, naive(wire, p, 4 + 1024, true, true), 64);
    CHECK_EQ(r.rcp.stats.hdlc_errors, 0);
    CHECK(strncmp(r.calls, "src_match_ext(", 14) == 0);
    CHECK_EQ(r.out_count, 1);
    r.calls[0] = 0;
    r.out_head = r.out_count = 0;

    p[2] = 0x7F; /* unknown property, 1040 octets: still answered */
    p[3] = 0;
    rig_feed(&r, wire, naive(wire, p, SPINEL_RX_FRAME_MAX, true, true), 64);
    EXPECT("83 06 00 0D");
    CHECK_EQ(r.rcp.stats.hdlc_errors, 0);
    rig_feed(&r, wire, naive(wire, p, SPINEL_RX_FRAME_MAX + 1, true, true), 64);
    EXPECT_NONE();
    CHECK_EQ(r.rcp.stats.hdlc_errors, 1);
    SEND("81 02 21"); /* and the decoder is not stuck */
    EXPECT("81 06 21 0B");
    RIG_DONE();
}

/* Single-bit errors anywhere, FCS and flags included, never execute anything but the original
 * command; and the next frame always gets through. */
TEST(every_single_bit_error)
{
    const uint8_t p[] = {0x83, 0x03, 0x36, 0x62, 0x10}; /* SET PANID */
    const uint8_t next[] = {0x84, 0x02, 0x01};
    uint8_t good[32], wire[64], follow[32];
    const size_t n = naive(good, p, sizeof p, false, true), m = naive(follow, next, 3, false, true);
    for (size_t bit = 0; bit < 8 * n; bit++) {
        rig_init(&r);
        memcpy(wire, good, n);
        wire[bit / 8] ^= (uint8_t)(1u << (bit % 8));
        memcpy(wire + n, follow, m);
        rig_feed(&r, wire, n + m, 1);
        /* only a hit on the closing flag may leave the command intact */
        CHECK_EQ(r.calls[0], 0);
        r.calls[0] = 0;
        EXPECT("84 06 01 04 03");
        RIG_DONE();
    }
}

static rcp_tx_result_t res[16];
static unsigned res_count;
static void deliver_results(void *p)
{
    rig_t *g = p;
    for (unsigned i = 0; i < res_count; i++)
        g->cb.tx_done(g->cb_ctx, &res[i]);
}

/* The transport loses results and scan messages: nothing may stay occupied. */
TEST(lost_output_does_not_wedge)
{
    enable();
    for (unsigned round = 0; round < 3; round++) {
        r.tx_count = 0;
        for (unsigned i = 0; i < RCP_TX_QUEUE_LEN; i++) {
            SEND("82 03 71 05 00 01 00 01 00 00 0F");
            res[i] = (rcp_tx_result_t){.tid = 2, .status = RCP_TX_NO_ACK};
        }
        CHECK_EQ(r.tx_count, RCP_TX_QUEUE_LEN);
        res_count = RCP_TX_QUEUE_LEN;
        r.refuse_all = true;
        rig_process(&r, deliver_results);
        r.refuse_all = false;
        EXPECT_NONE();
        CHECK_EQ(r.rcp.stats.replies_lost, (round + 1) * RCP_TX_QUEUE_LEN);
    }
    r.calls[0] = 0;
    SEND("81 03 31 0B");
    EXPECT("81 06 31 0B");
    r.refuse_all = true;
    SEND("81 03 30 02");
    r.cb.energy_scan_done(r.cb_ctx, 11, -90);
    r.refuse_all = false;
    r.calls[0] = 0;
    EXCHANGE("81 03 21 0C", "81 06 21 0C", "set_channel(12)");
    EXCHANGE("81 03 30 02", "81 06 30 02", "energy_scan(11,100)");
    RIG_DONE();
}

/* Off and on again while frames are outstanding: old results first, with their own flags. */
TEST(disable_enable_with_outstanding_transmits)
{
    enable();
    SEND("82 03 71 05 00 01 00 01 00 00 0F 01 01 01 01"); /* header updated */
    SEND("83 03 71 05 00 01 00 02 00 00 0F 01 01 01 00");
    SEND("84 03 20 00");
    EXPECT("84 06 20 00");
    SEND("85 03 71 05 00 01 00 03 00 00 0F");
    EXPECT("85 06 00 04");
    SEND("84 03 20 01");
    EXPECT("84 06 20 01");
    SEND("86 03 71 05 00 01 00 04 00 00 0F 01 01 01 01");
    CHECK_EQ(r.tx_count, 3);
    res[0] = (rcp_tx_result_t){.tid = 2, .status = RCP_TX_ABORTED};
    res[1] = (rcp_tx_result_t){.tid = 3, .status = RCP_TX_ABORTED};
    res[2] = (rcp_tx_result_t){.tid = 6, .status = RCP_TX_CCA_FAILURE};
    res_count = 3;
    rig_process(&r, deliver_results);
    EXPECT("82 06 00 0E 00 01");
    EXPECT("83 06 00 0E 00 00");
    EXPECT("86 06 00 12 00 01");
    r.calls[0] = 0;
    RIG_DONE();
}

/* A scan with transmits outstanding, cancelled, then the PHY switched off and on in the middle. */
TEST(scan_overlapping_everything)
{
    enable();
    SEND("82 03 71 05 00 01 00 01 00 00 0F");
    SEND("81 03 31 0B 0C");
    EXPECT("81 06 31 0B 0C");
    SEND("81 03 30 02");
    EXPECT("81 06 30 02");
    SEND("81 03 30 00");
    EXPECT("81 06 30 00");
    SEND("81 03 30 00"); /* twice */
    EXPECT("81 06 30 00");
    SEND("81 03 20 00"); /* the radio drops the scan without a report */
    EXPECT("81 06 20 00");
    SEND("81 03 20 01");
    EXPECT("81 06 20 01");
    r.calls[0] = 0;
    EXCHANGE("81 03 30 02", "81 06 30 02", "energy_scan(11,100)");
    rig_tx_done(&r, 0, RCP_TX_ABORTED);
    EXPECT("82 06 00 0E 00 00");
    r.cb.energy_scan_done(r.cb_ctx, 11, 5);
    EXPECT("80 06 39 0B 05");
    EXPECT_CALLS("energy_scan(12,100)");
    r.cb.energy_scan_done(r.cb_ctx, 12, 6);
    EXPECT("80 06 39 0C 06");
    EXPECT("80 06 30 00");
    RIG_DONE();
}

/* Switching the radio on fails half way: nothing is left on, and trying again works. */
TEST(failed_enable_rolls_back)
{
    rig_init(&r);
    SEND("81 03 37 01");
    EXPECT("81 06 37 01");
    r.calls[0] = 0;
    r.fail = RCP_ERR_TIMEOUT;
    r.fail_op = "set_rx_on";
    EXCHANGE("81 03 20 01", "81 06 00 01", "set_enabled(1) set_rx_on(1) set_enabled(0)");
    EXCHANGE("81 02 20", "81 06 20 00", "");
    r.fail = RCP_OK;
    EXCHANGE("81 03 20 01", "81 06 20 01", "set_enabled(1) set_rx_on(1)");
    RIG_DONE();
}

/* Three single-line faults that the first test set did not notice. */
TEST(pending_bit_only_from_a_real_ack)
{
    enable();
    SEND("82 03 71 05 00 01 00 01 00 00 0F");
    res[0] = (rcp_tx_result_t){.tid = 2, .status = RCP_TX_NO_ACK, .acked = false, .ack_fp = true};
    res_count = 1; /* ack_fp is meaningless without acked, see rcp_radio.h */
    rig_process(&r, deliver_results);
    EXPECT("82 06 00 11 00 00");
    r.calls[0] = 0;
    RIG_DONE();
}

TEST(debug_text_boundary)
{
    /* 256 octets less header, command, property and NUL */
    for (unsigned len = 250; len <= 255; len++) {
        char text[300];
        memset(text, 'x', len);
        text[len] = 0;
        rig_init(&r);
        spinel_rcp_debug(&r.rcp, text);
        CHECK_EQ(r.out_count, 1);
        CHECK_EQ(r.out[0].len, (len < 252 ? len : 252) + 4);
        CHECK_EQ(r.out[0].data[r.out[0].len - 1], 0);
        r.out_head = r.out_count = 0;
        RIG_DONE();
    }
}

static void deliver_reset(void *p)
{
    rig_t *g = p;
    g->cb.radio_reset(g->cb_ctx, RCP_RESET_WATCHDOG);
}

TEST(radio_restart_frees_every_transmit_slot)
{
    enable();
    for (unsigned i = 0; i < RCP_TX_QUEUE_LEN; i++)
        SEND("82 03 71 05 00 01 00 01 00 00 0F");
    rig_process(&r, deliver_reset);
    EXPECT("80 06 00 78");
    for (unsigned i = 0; i < RCP_TX_QUEUE_LEN; i++)
        SEND("82 03 71 05 00 01 00 01 00 00 0F");
    EXPECT_NONE(); /* no NOMEM */
    CHECK_EQ(r.tx_count, 2 * RCP_TX_QUEUE_LEN);
    r.calls[0] = 0;
    RIG_DONE();
}

ZBTEST_MAIN()
