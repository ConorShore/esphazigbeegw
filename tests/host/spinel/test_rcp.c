// SPDX-License-Identifier: AGPL-3.0-or-later
/* Property table, commands, STREAM_RAW, scans and resets, all byte-exact. docs/INTERFACES.md 5. */
#include "rig.h"
#include "spinel_hdlc.h"
#include "vectors.h"
#include "zb_phy.h"
#include "zbtest.h"

static rig_t r; /* 20 KiB, and callbacks need it */

#define HWADDR "01 02 03 04 05 06 07 08"

/* ---- framing and commands ---------------------------------------------------------------- */

TEST(vector_conversation)
{
    /* wire level, in every chunk size that matters */
    static const uint8_t pairs[][2] = {{2, 3}, {4, 5}, {6, 7}, {8, 9}, {10, 11}};
    for (size_t piece = 1; piece <= 12; piece++) {
        rig_init(&r);
        for (size_t i = 0; i < sizeof pairs / sizeof pairs[0]; i++) {
            const spinel_vector_t *q = &spinel_vectors[pairs[i][0]];
            const spinel_vector_t *a = &spinel_vectors[pairs[i][1]];
            rig_feed(&r, q->wire, q->wire_len, piece);
            REQUIRE(r.out_count - r.out_head == 1);
            CHECK_EQ(r.out[r.out_head].len, a->payload_len);
            CHECK_MEM(r.out[r.out_head].data, a->payload, a->payload_len);
            CHECK(r.out[r.out_head].solicited);
            r.out_head = r.out_count = 0;
        }
        EXPECT_CALLS("set_channel(17) src_match_short(replace,1234,5678)");
        RIG_DONE();
    }
}

TEST(start_announces_with_flush)
{
    rig_init(&r);
    spinel_rcp_start(&r.rcp, RCP_RESET_WATCHDOG);
    CHECK_EQ(r.raw_count, 1);
    CHECK_EQ(r.raw[0], 0x11);
    CHECK_EQ(r.raw[1], 0x7E);
    EXPECT("80 06 00 78");
    EXCHANGE("81 02 00", "81 06 00 78", ""); /* GET LAST_STATUS */
    RIG_DONE();
}

TEST(commands)
{
    rig_init(&r);
    EXCHANGE("81 00", "81 06 00 00", "");             /* NOOP */
    EXCHANGE("82 06 21 0F", "82 06 00 05", "");       /* IS from a host: INVALID_COMMAND */
    EXCHANGE("83 7F", "83 06 00 05", "");             /* unknown */
    EXCHANGE("84 80 01 00", "84 06 00 05", "");       /* unknown, two octets */
    EXCHANGE("85", "85 06 00 09", "");                /* no command: PARSE_ERROR */
    EXCHANGE("86 80 80 80 01", "86 06 00 09", "");    /* over-long command number */
    EXCHANGE("87 02", "87 06 00 09", "");             /* no property */
    EXCHANGE("88 03 83", "88 06 00 09", "");          /* half a property id */
    EXCHANGE("92 02 01", "92 06 00 06", "");          /* IID 1: INVALID_INTERFACE */
    EXCHANGE("B3 01 02", "B3 06 00 06", "");          /* RESET for IID 3 must not reset us */
    EXCHANGE("81 02 00", "81 06 00 06", "");          /* last status emitted */
    EXCHANGE("8E 02 01 99 99", "8E 06 01 04 03", ""); /* extra octets */
    CHECK_EQ(r.rcp.stats.commands, 12);
    RIG_DONE();
}

TEST(not_spinel_is_ignored)
{
    rig_init(&r);
    SEND("01 02 01"); /* header flag not 0b10 */
    SEND("41 02 01");
    SEND("C1 02 01");
    CHECK_EQ(r.rcp.stats.hdlc_frames, 3);
    CHECK_EQ(r.rcp.stats.commands, 0);
    RIG_DONE();
}

TEST(tid_0_executes_silently)
{
    rig_init(&r);
    SEND("80 02 01");
    SEND("80 03 21 0F");
    SEND("80 03 21 01"); /* bad value */
    SEND("80 02 0D");    /* unknown property */
    SEND("80 00");
    SEND("80 7F");
    EXPECT_CALLS("set_channel(15)");
    EXPECT_NONE();
    EXCHANGE("81 02 00", "81 06 00 70", ""); /* nothing was emitted, so nothing changed */
    RIG_DONE();
}

TEST(tid_is_echoed)
{
    rig_init(&r);
    for (unsigned tid = 1; tid <= 15; tid++) {
        char cmd[16], reply[16];
        snprintf(cmd, sizeof cmd, "%02X 02 21", 0x80 | tid);
        snprintf(reply, sizeof reply, "%02X 06 21 0B", 0x80 | tid);
        EXCHANGE(cmd, reply, "");
    }
    RIG_DONE();
}

/* ---- property table ---------------------------------------------------------------------- */

TEST(get_defaults)
{
    static const struct {
        const char *id, *value, *ops;
    } t[] = {
        {"00", "70", ""},
        {"01", "04 03", ""},
        {"02", "54 45 53 54 2F 31 2E 30 00", ""}, /* TEST/1.0 */
        {"03", "03", ""},
        {"05", "18 22 40 41 81 04", ""},
        {"08", HWADDR, ""},
        {"20", "00", ""},
        {"21", "0B", ""},
        {"24", "B5", ""}, /* -75 */
        {"25", "05", ""},
        {"26", "A5", "get_rssi()"}, /* -91 */
        {"27", "A1", ""},           /* -95 */
        {"30", "00", ""},
        {"31", "", ""},
        {"32", "64 00", ""},
        {"34", HWADDR, ""},
        {"35", "FE FF", ""},
        {"36", "FF FF", ""},
        {"37", "00", ""},
        {"38", "00", ""},
        {"3B", "01", ""},
        {"B0 01", "0C", ""},
        {"B1 01", "04", ""},
        {"83 26", "00", ""},
    };
    rig_init(&r);
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        char cmd[32], reply[64];
        snprintf(cmd, sizeof cmd, "8A 02 %s", t[i].id);
        snprintf(reply, sizeof reply, "8A 06 %s %s", t[i].id, t[i].value);
        EXCHANGE(cmd, reply, t[i].ops);
    }
    RIG_DONE();
}

TEST(set_happy_paths)
{
    static const struct {
        const char *id, *value, *echo, *ops;
    } t[] = {
        {"20", "01", "01", "set_enabled(1) set_rx_on(0)"},
        {"37", "01", "01", "set_rx_on(1)"},
        {"37", "FF", "01", "set_rx_on(1)"}, /* any non-zero octet is true */
        {"3B", "00", "00", "set_rx_on(0)"},
        {"3B", "80", "01", "set_rx_on(1)"},
        {"20", "02", "01", "set_enabled(1) set_rx_on(1)"},
        {"20", "00", "00", "set_enabled(0) set_rx_on(0)"},
        {"21", "0B", "0B", "set_channel(11)"},
        {"21", "1A", "1A", "set_channel(26)"},
        {"24", "B0", "B0", "set_cca_threshold(-80)"},
        {"24", "80", "80", "set_cca_threshold(-128)"},
        {"25", "03", "03", "set_tx_power(3)"},
        {"25", "14", "08", "set_tx_power(20)"}, /* echo is the level in use */
        {"25", "F6", "F6", "set_tx_power(-10)"},
        {"30", "00", "00", ""},
        {"31", "1A 0B 14 0B", "0B 14 1A", ""}, /* ascending, no duplicates */
        {"31", "", "", ""},
        {"32", "2C 01", "2C 01", ""},
        {"32", "FF FF", "FF FF", ""},
        {"34", "00 12 4B 00 01 02 03 04", "00 12 4B 00 01 02 03 04",
         "set_ext_addr(00124b0001020304)"},
        {"35", "34 12", "34 12", "set_short_addr(1234)"},
        {"36", "62 10", "62 10", "set_pan_id(1062)"},
        {"38", "01", "01", "set_promiscuous(1)"},
        {"38", "02", "02", "set_promiscuous(2)"},
        {"38", "00", "00", "set_promiscuous(0)"},
        {"83 26", "05", "01", "src_match_enable(1)"},
        {"83 26", "00", "00", "src_match_enable(0)"},
    };
    rig_init(&r);
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        char cmd[80], reply[80];
        snprintf(reply, sizeof reply, "8B 06 %s %s", t[i].id, t[i].echo);
        snprintf(cmd, sizeof cmd, "8B 03 %s %s", t[i].id, t[i].value);
        EXCHANGE(cmd, reply, t[i].ops);
        snprintf(cmd, sizeof cmd, "8B 02 %s", t[i].id); /* GET agrees with the echo */
        EXCHANGE(cmd, reply, "");
    }
    SEND("8B 03 21 0F AA BB"); /* extra octets are ignored */
    EXPECT("8B 06 21 0F");
    RIG_DONE();
}

TEST(set_bad_values)
{
    static const struct {
        const char *cmd;
        unsigned status;
    } t[] = {
        {"8C 03 21 0A", 3}, {"8C 03 21 1B", 3}, {"8C 03 21 00", 3}, {"8C 03 21 FF", 3},
        {"8C 03 31 0B 0A", 3}, {"8C 03 31 1B", 3}, {"8C 03 32 00 00", 3}, {"8C 03 38 03", 3},
        {"8C 03 30 01", 3}, {"8C 03 30 03", 3}, {"8C 03 30 02", 4},
        /* every truncation of every fixed-size value */
        {"8C 03 20", 9}, {"8C 03 21", 9}, {"8C 03 24", 9}, {"8C 03 25", 9}, {"8C 03 30", 9},
        {"8C 03 32", 9}, {"8C 03 32 01", 9}, {"8C 03 35", 9}, {"8C 03 35 01", 9},
        {"8C 03 36", 9}, {"8C 03 36 01", 9}, {"8C 03 37", 9}, {"8C 03 38", 9}, {"8C 03 3B", 9},
        {"8C 03 83 26", 9}, {"8C 03 34", 9}, {"8C 03 34 01 02 03 04 05 06 07", 9},
        /* address lists with a partial entry, or none where one is needed */
        {"8C 03 84 26 01", 9}, {"8C 03 84 26 01 02 03", 9}, {"8C 04 84 26", 9},
        {"8C 05 84 26", 9}, {"8C 04 84 26 01", 9}, {"8C 03 85 26 01 02 03 04 05 06 07", 9},
        {"8C 04 85 26", 9}, {"8C 05 85 26", 9},
        {"8C 05 85 26 01 02 03 04 05 06 07 08 09", 9},
    };
    rig_init(&r);
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        char reply[20];
        snprintf(reply, sizeof reply, "8C 06 00 %02X", t[i].status);
        EXCHANGE(t[i].cmd, reply, "");
    }
    EXCHANGE("8C 02 31", "8C 06 31", ""); /* a refused mask changed nothing */
    RIG_DONE();
}

/* All ids, all four property commands: whatever the table does not list is PROP_NOT_FOUND. */
TEST(access_not_allowed)
{
    static const uint16_t get_ids[] = {
        0x00, 0x01, 0x02, 0x03, 0x05, 0x08, 0x20, 0x21, 0x24, 0x25, 0x26, 0x27, 0x30, 0x31,
        0x32, 0x34, 0x35, 0x36, 0x37, 0x38, 0x3B, 0xB0, 0xB1, 0x1303, 0x3CF0};
    static const uint16_t set_ids[] = {0x20, 0x21, 0x24, 0x25, 0x30, 0x31, 0x32, 0x34, 0x35, 0x36,
                                       0x37, 0x38, 0x3B, 0x71, 0x1303, 0x1304, 0x1305};
    rig_init(&r);
    for (unsigned cmd = 2; cmd <= 5; cmd++) {
        for (unsigned id = 0; id < 0x4000; id++) {
            if (id == 0x400)
                id = 0x1200;
            if (id == 0x1400)
                id = 0x3C00;
            bool allowed = false;
            for (size_t i = 0; cmd == 2 && i < sizeof get_ids / 2; i++)
                allowed |= get_ids[i] == id;
            for (size_t i = 0; cmd == 3 && i < sizeof set_ids / 2; i++)
                allowed |= set_ids[i] == id;
            allowed |= cmd >= 4 && (id == 0x1304 || id == 0x1305);
            char hex[64];
            if (id < 0x80)
                snprintf(hex, sizeof hex, "81 %02X %02X", cmd, id);
            else
                snprintf(hex, sizeof hex, "81 %02X %02X %02X", cmd, (id & 0x7F) | 0x80, id >> 7);
            SEND(hex);
            REQUIRE(r.out_count - r.out_head == 1);
            const uint8_t *o = r.out[r.out_head].data;
            const bool refused = o[2] == 0x00 && o[3] == 0x0D && r.out[r.out_head].len == 4;
            if (refused == allowed)
                printf("command %u, property 0x%X\n", cmd, id);
            CHECK_EQ(refused, !allowed);
            r.out_head = r.out_count = 0;
        }
    }
    CHECK(!strstr(r.calls, "set_")); /* values were missing */
    r.calls[0] = 0;
    RIG_DONE();
}

TEST(op_errors_are_mapped_and_change_nothing)
{
    static const struct {
        rcp_err_t err;
        unsigned status;
    } map[] = {{RCP_ERR_INVALID_ARG, 3}, {RCP_ERR_INVALID_STATE, 4}, {RCP_ERR_NO_MEM, 11},
               {RCP_ERR_BUSY, 12},       {RCP_ERR_NOT_FOUND, 20},    {RCP_ERR_UNSUPPORTED, 2},
               {RCP_ERR_TIMEOUT, 1},     {RCP_ERR_FAILED, 1}};
    static const struct {
        const char *set, *get, *unchanged;
    } t[] = {
        {"8D 03 20 01", "8D 02 20", "8D 06 20 00"},
        {"8D 03 21 0F", "8D 02 21", "8D 06 21 0B"},
        {"8D 03 24 01", "8D 02 24", "8D 06 24 B5"},
        {"8D 03 25 01", "8D 02 25", "8D 06 25 05"},
        {"8D 03 34 01 01 01 01 01 01 01 01", "8D 02 34", "8D 06 34 " HWADDR},
        {"8D 03 35 01 01", "8D 02 35", "8D 06 35 FE FF"},
        {"8D 03 36 01 01", "8D 02 36", "8D 06 36 FF FF"},
        {"8D 03 37 01", "8D 02 37", "8D 06 37 00"},
        {"8D 03 38 01", "8D 02 38", "8D 06 38 00"},
        {"8D 03 3B 00", "8D 02 3B", "8D 06 3B 01"},
        {"8D 03 83 26 01", "8D 02 83 26", "8D 06 83 26 00"},
        {"8D 03 84 26 01 02", NULL, NULL},
        {"8D 04 85 26 01 02 03 04 05 06 07 08", NULL, NULL},
    };
    rig_init(&r);
    for (size_t m = 0; m < sizeof map / sizeof map[0]; m++) {
        for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
            char reply[20];
            snprintf(reply, sizeof reply, "8D 06 00 %02X", map[m].status);
            r.fail = map[m].err;
            SEND(t[i].set);
            EXPECT(reply);
            r.fail = RCP_OK;
            if (t[i].get) {
                SEND(t[i].get);
                EXPECT(t[i].unchanged);
            }
        }
    }
    r.calls[0] = 0;
    /* second op of PHY_ENABLED fails: the first is undone */
    r.fail = RCP_ERR_TIMEOUT;
    r.fail_op = "set_rx_on";
    EXCHANGE("8D 03 20 01", "8D 06 00 01", "set_enabled(1) set_rx_on(0) set_enabled(0)");
    EXCHANGE("8D 02 20", "8D 06 20 00", "");
    r.fail_op = "get_rssi";
    EXCHANGE("8D 02 26", "8D 06 26 80", "get_rssi()"); /* -128, not an error */
    RIG_DONE();
}

TEST(rx_on_rule_all_eight)
{
    for (unsigned k = 0; k < 8; k++) {
        const unsigned en = k & 1, raw = (k >> 1) & 1, idle = (k >> 2) & 1;
        rig_init(&r);
        char cmd[16], ops[64];
        snprintf(cmd, sizeof cmd, "81 03 37 %02X", raw);
        SEND(cmd);
        EXPECT_CALLS("set_rx_on(0)");
        snprintf(cmd, sizeof cmd, "81 03 3B %02X", idle);
        SEND(cmd);
        EXPECT_CALLS("set_rx_on(0)");
        snprintf(cmd, sizeof cmd, "81 03 20 %02X", en);
        SEND(cmd);
        snprintf(ops, sizeof ops, "set_enabled(%u) set_rx_on(%u)", en, en & raw & idle);
        EXPECT_CALLS(ops);
        r.out_head = r.out_count = 0;
        RIG_DONE();
    }
}

TEST(source_match_tables)
{
    rig_init(&r);
    EXCHANGE("81 03 84 26 34 12 78 56", "81 06 00 00", "src_match_short(replace,1234,5678)");
    EXCHANGE("81 03 84 26", "81 06 00 00", "src_match_short(replace)");
    EXCHANGE("81 04 84 26 01 00", "81 06 00 00", "src_match_short(add,0001)");
    EXCHANGE("81 05 84 26 01 00 02 00", "81 06 00 00", "src_match_short(remove,0001,0002)");
    EXCHANGE("81 03 85 26 00 12 4B 00 01 02 03 04", "81 06 00 00",
             "src_match_ext(replace,00124b0001020304)");
    EXCHANGE("81 03 85 26", "81 06 00 00", "src_match_ext(replace)");
    EXCHANGE("81 04 85 26 11 12 13 14 15 16 17 18", "81 06 00 00",
             "src_match_ext(add,1112131415161718)");
    EXCHANGE("81 05 85 26 11 12 13 14 15 16 17 18", "81 06 00 00",
             "src_match_ext(remove,1112131415161718)");
    r.fail = RCP_ERR_NOT_FOUND;
    EXCHANGE("81 05 84 26 01 00", "81 06 00 14", "src_match_short(remove,0001)");
    RIG_DONE();
}

/* One command, one op, however long the list is; too long is NOMEM, never silence. */
TEST(source_match_sizes)
{
    static const struct {
        unsigned entries, size;
        unsigned status;
        bool reaches_radio;
    } t[] = {{64, 2, 0, true},   {65, 2, 11, true},  {512, 2, 11, true}, {516, 2, 11, false},
             {64, 8, 0, true},   {65, 8, 11, true},  {128, 8, 11, true}, {129, 8, 11, false}};
    static char hex[4000];
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        rig_init(&r);
        size_t n = (size_t)snprintf(hex, sizeof hex, "87 03 %s", t[i].size == 2 ? "84 26" : "85 26");
        for (unsigned k = 0; k < t[i].entries * t[i].size; k++)
            n += (size_t)snprintf(hex + n, sizeof hex - n, "%02X", (k * 7) & 0xFF);
        SEND(hex);
        char reply[20];
        snprintf(reply, sizeof reply, "87 06 00 %02X", t[i].status);
        EXPECT(reply);
        CHECK_EQ(r.calls[0] != 0, t[i].reaches_radio);
        RIG_DONE();
    }
}

TEST(vendor_stats)
{
    rig_init(&r);
    SEND("81 02 F0 79");
    REQUIRE(r.out_count == 1);
    const uint8_t *o = r.out[0].data;
    CHECK_EQ(r.out[0].len, 4 + 2 + 4 * 23);
    const uint8_t head[] = {0x81, 0x06, 0xF0, 0x79, 15, 8};
    CHECK_MEM(o, head, sizeof head);
    for (unsigned i = 0; i < 15; i++)
        CHECK_EQ(o[6 + 4 * i] | o[7 + 4 * i] << 8, 0x100 + i);
    CHECK_EQ(o[66], 1); /* hdlc_frames */
    CHECK_EQ(o[74], 1); /* commands */
    r.out_head = r.out_count = 0;
    RIG_DONE();
}

TEST(version_is_cut)
{
    rig_init(&r);
    char text[200];
    memset(text, 'v', sizeof text);
    text[199] = 0;
    const rcp_radio_t radio = r.rcp.radio;
    spinel_rcp_init(&r.rcp, &radio, r.rcp.write, &r, text);
    SEND("81 02 02");
    CHECK_EQ(r.out[0].len, 3 + SPINEL_VERSION_MAX);
    CHECK_EQ(r.out[0].data[3 + 62], 'v');
    CHECK_EQ(r.out[0].data[3 + 63], 0);
    r.out_head = r.out_count = 0;
    r.calls[0] = 0;
    RIG_DONE();
}

/* ---- STREAM_RAW set ---------------------------------------------------------------------- */

#define PSDU "61 88 A5 62 10 34 12 00 00 DE AD E0 53"
#define TX_HEAD "03 71 0D 00 " PSDU

static void enable(void)
{
    rig_init(&r);
    EXCHANGE("81 03 20 01", "81 06 20 01", "set_enabled(1) set_rx_on(0)");
}

static void check_tx(const rcp_tx_request_t *q, uint8_t tid, uint8_t ch, uint8_t after, bool csma,
                     uint8_t backoffs, uint8_t retries)
{
    uint8_t psdu[13];
    rig_hex(psdu, sizeof psdu, PSDU);
    CHECK_EQ(q->len, 13);
    CHECK_MEM(q->psdu, psdu, 13);
    CHECK_EQ(q->tid, tid);
    CHECK_EQ(q->channel, ch);
    CHECK_EQ(q->rx_channel_after, after);
    CHECK_EQ(q->csma, csma);
    CHECK_EQ(q->max_backoffs, backoffs);
    CHECK_EQ(q->max_retries, retries);
    CHECK_EQ(q->channel_epoch, 0);
}

TEST(tx_zoh_form)
{
    enable();
    const spinel_vector_t *q = &spinel_vectors[13];
    REQUIRE(!strcmp(q->name, "tx_zoh"));
    rig_feed(&r, q->wire, q->wire_len, 5);
    EXPECT_CALLS("submit_tx(9)");
    EXPECT_NONE(); /* no reply before completion */
    check_tx(&r.tx[0], 9, 15, 15, true, 1, 4);
    CHECK(!r.tx[0].timed);
    CHECK_EQ(r.tx[0].tx_power_dbm, RCP_TX_POWER_DEFAULT);
    rig_process(&r, NULL);
    EXPECT_NONE();
    rig_tx_done(&r, 0, RCP_TX_NO_ACK);
    EXPECT("89 06 00 11 00 01");
    RIG_DONE();
}

/* What Ziggurat's tx_frame_to_spinel leaves out: normal, off-channel and timed frames. */
TEST(tx_ziggurat_forms)
{
    enable();
    SEND("82 " TX_HEAD " 0F 04 03 01 01 00 01");
    check_tx(&r.tx[0], 2, 15, 15, true, 4, 3);
    SEND("83 " TX_HEAD " 14 04 03 01 01 00 01 00 00 00 00 00 00 00 00 0F");
    check_tx(&r.tx[1], 3, 20, 15, true, 4, 3);
    CHECK(!r.tx[1].timed);
    SEND("84 " TX_HEAD " 0F 04 00 00 01 00 01 F4 01 00 00 00 FF FF FF 0F");
    check_tx(&r.tx[2], 4, 15, 15, false, 4, 0);
    CHECK(r.tx[2].timed);
    CHECK_EQ(r.tx[2].sfd_at_us, 0xFFFFFF00u + 500u); /* wraps like the radio clock */
    EXPECT_CALLS("submit_tx(2) submit_tx(3) submit_tx(4)");
    RIG_DONE();
}

TEST(tx_every_metadata_length)
{
    /* backoffs, retries, csma, header updated, is retx, security, delay, base, rx after, power */
    static const uint8_t meta[] = {0x0F, 2, 6, 0, 1, 1, 1, 0x10, 0, 0, 0, 0x20, 0, 0, 0, 0x12, 0xFB};
    enable();
    for (unsigned n = 0; n <= sizeof meta; n++) {
        char hex[200];
        int at = snprintf(hex, sizeof hex, "85 " TX_HEAD);
        for (unsigned i = 0; i < n; i++)
            at += snprintf(hex + at, sizeof hex - (size_t)at, " %02X", meta[i]);
        r.tx_count = 0;
        SEND(hex);
        if (n == 0) { /* the channel is required */
            EXPECT("85 06 00 09");
            EXPECT_CALLS("");
            continue;
        }
        EXPECT_CALLS("submit_tx(5)");
        EXPECT_NONE();
        REQUIRE(r.tx_count == 1);
        const rcp_tx_request_t *q = &r.tx[0];
        check_tx(q, 5, 15, n >= 16 ? 18 : 15, n < 4, n >= 2 ? 2 : 4, n >= 3 ? 6 : 3);
        CHECK_EQ(q->timed, n >= 11);
        CHECK_EQ(q->sfd_at_us, n >= 15 ? 0x30 : n >= 11 ? 0x10 : 0);
        CHECK_EQ(q->tx_power_dbm, n >= 17 ? -5 : RCP_TX_POWER_DEFAULT);
        rig_tx_done(&r, 0, RCP_TX_CCA_FAILURE);
        EXPECT(n >= 5 ? "85 06 00 12 00 01" : "85 06 00 12 00 00");
    }
    RIG_DONE();
}

TEST(tx_truncated_psdu_and_bad_arguments)
{
    static const struct {
        const char *tail;
        unsigned status;
    } t[] = {
        {"", 9}, {"05", 9}, {"05 00", 9}, {"05 00 02 00 A5 1F", 9}, {"05 00 02 00 A5 1F 47", 9},
        {"FF FF 02 00", 9},
        {"04 00 02 00 A5 1F 0F", 3},       /* too short */
        {"00 00 0F", 3},
        {"05 00 02 00 A5 1F 47 0A", 3},    /* channel 10 */
        {"05 00 02 00 A5 1F 47 1B", 3},    /* channel 27 */
        {"05 00 02 00 A5 1F 47 0F 01 01 01 01 01 01 00 00 00 00 00 00 00 00 00", 3}, /* after = 0 */
    };
    enable();
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        char hex[200], reply[20];
        snprintf(hex, sizeof hex, "86 03 71 %s", t[i].tail);
        snprintf(reply, sizeof reply, "86 06 00 %02X", t[i].status);
        EXCHANGE(hex, reply, "");
    }
    char big[500];
    for (unsigned len = 127; len <= 128; len++) {
        int at = snprintf(big, sizeof big, "86 03 71 %02X 00 ", len);
        for (unsigned i = 0; i < len; i++)
            at += snprintf(big + at, sizeof big - (size_t)at, "%02X", i);
        snprintf(big + at, sizeof big - (size_t)at, " 0F");
        SEND(big);
        if (len == 128)
            EXPECT("86 06 00 03");
        else
            EXPECT_CALLS("submit_tx(6)");
    }
    CHECK_EQ(r.tx[0].len, 127);
    CHECK_EQ(r.tx[0].psdu[126], 126);
    CHECK_EQ(r.rcp.stats.tx_accepted, 1);
    CHECK_EQ(r.rcp.stats.tx_rejected, 12);
    RIG_DONE();
}

TEST(tx_needs_phy_enabled)
{
    rig_init(&r);
    EXCHANGE("86 " TX_HEAD " 0F", "86 06 00 04", "");
    RIG_DONE();
}

TEST(tx_limits_are_clamped)
{
    enable();
    SEND("81 " TX_HEAD " 0F FF 0F 01");
    CHECK_EQ(r.tx[0].max_backoffs, RCP_TX_MAX_BACKOFFS);
    CHECK_EQ(r.tx[0].max_retries, RCP_TX_MAX_RETRIES);
    EXPECT_CALLS("submit_tx(1)");
    RIG_DONE();
}

TEST(tx_radio_refusal_is_reported_at_once)
{
    enable();
    r.fail = RCP_ERR_NO_MEM;
    EXCHANGE("81 " TX_HEAD " 0F", "81 06 00 0B", "submit_tx(1)");
    r.fail = RCP_OK;
    SEND("82 " TX_HEAD " 0F 01 01 01 01"); /* the refused one left no flag behind */
    rig_tx_done(&r, 0, RCP_TX_FAILED);
    EXPECT("82 06 00 01 00 01");
    r.calls[0] = 0;
    RIG_DONE();
}

static rcp_tx_result_t result;
static void deliver_result(void *p)
{
    rig_t *g = p;
    g->cb.tx_done(g->cb_ctx, &result);
}

TEST(tx_results_byte_exact)
{
    enable();
    /* acknowledged: vector tx_ok_acked */
    SEND("89 " TX_HEAD " 0F 01 04 01 01 00 01");
    result = (rcp_tx_result_t){.tid = 9, .status = RCP_TX_OK, .attempts = 1, .acked = true,
                               .ack_seq = 0xA5, .ack_rssi_dbm = -52, .ack_lqi = 240, .channel = 15,
                               .timestamp_us = 0x112233};
    rig_process(&r, deliver_result);
    const spinel_vector_t *v = &spinel_vectors[14];
    REQUIRE(!strcmp(v->name, "tx_ok_acked"));
    REQUIRE(r.out_count == 1);
    CHECK_EQ(r.out[0].len, v->payload_len);
    CHECK_MEM(r.out[0].data, v->payload, v->payload_len);
    CHECK(r.out[0].solicited);
    r.out_head = r.out_count = 0;

    /* the same with frame pending = 1 and another sequence number */
    SEND("89 " TX_HEAD " 0F");
    result.ack_fp = true;
    result.ack_seq = 0x5A;
    rig_process(&r, deliver_result);
    EXPECT("89 06 00 00 01 00  05 00 12 00 5A F2 CD  CC 80 00 00  0A 00 0F F0 33 22 11 00 00 00 00 "
           "00  01 00 00  05 00 00 00 00 00 00");

    /* sent without an ACK request */
    SEND("8A " TX_HEAD " 0F");
    result = (rcp_tx_result_t){.tid = 10, .status = RCP_TX_OK, .channel = 15, .timestamp_us = 99};
    rig_process(&r, deliver_result);
    EXPECT("8A 06 00 00 00 00  00 00  00 80 00 00  0A 00 00 00 00 00 00 00 00 00 00 00  01 00 00  "
           "05 00 00 00 00 00 00");

    static const struct {
        rcp_tx_status_t s;
        const char *want;
    } t[] = {{RCP_TX_NO_ACK, "8B 06 00 11 00 00"},
             {RCP_TX_CCA_FAILURE, "8B 06 00 12 00 00"},
             {RCP_TX_ABORTED, "8B 06 00 0E 00 00"},
             {RCP_TX_FAILED, "8B 06 00 01 00 00"}};
    for (size_t i = 0; i < 4; i++) {
        SEND("8B " TX_HEAD " 0F");
        result = (rcp_tx_result_t){.tid = 11, .status = t[i].s};
        rig_process(&r, deliver_result);
        EXPECT(t[i].want);
    }
    EXPECT_CALLS("submit_tx(9) submit_tx(9) submit_tx(10) submit_tx(11) submit_tx(11) "
                 "submit_tx(11) submit_tx(11)");
    EXCHANGE("81 02 00", "81 06 00 01", "");
    RIG_DONE();
}

/* OpenThread's host reads key index and frame counter after a true "header updated" of a secured
 * frame. We do not send them, so it must be false. */
TEST(tx_secured_frame_reports_header_not_updated)
{
    enable();
    SEND("81 03 71 05 00 69 88 A5 00 00 0F 01 04 01 01 00 01");
    rig_tx_done(&r, 0, RCP_TX_NO_ACK);
    EXPECT("81 06 00 11 00 00");
    r.calls[0] = 0;
    RIG_DONE();
}

TEST(tx_overlapping)
{
    enable();
    for (unsigned round = 0; round < 3; round++) { /* three times, so that the flag ring wraps */
        r.tx_count = 0;
        for (unsigned tid = 1; tid <= 14; tid++) {
            char hex[120];
            snprintf(hex, sizeof hex, "%02X " TX_HEAD " 0F 01 04 01 %02X", 0x80 | tid,
                     tid % 3 == 0 ? 1u : 0u);
            SEND(hex);
        }
        CHECK_EQ(r.tx_count, 14);
        EXPECT_NONE();
        r.calls[0] = 0;
        EXCHANGE("8F " TX_HEAD " 0F", "8F 06 00 0B", ""); /* NOMEM without asking the radio */
        EXCHANGE("8F 02 21", "8F 06 21 0B", "");          /* other commands are not held up */
        for (unsigned tid = 1; tid <= 14; tid++) {
            rig_tx_done(&r, tid - 1, tid & 1 ? RCP_TX_NO_ACK : RCP_TX_CCA_FAILURE);
            char want[32];
            snprintf(want, sizeof want, "%02X 06 00 %02X 00 %02X", 0x80 | tid, tid & 1 ? 17u : 18u,
                     tid % 3 == 0 ? 1u : 0u);
            EXPECT(want);
            if (tid == 1) { /* one slot is free again */
                SEND("8F " TX_HEAD " 0F");
                EXPECT_CALLS("submit_tx(15)");
            }
        }
        rig_tx_done(&r, 14, RCP_TX_NO_ACK);
        EXPECT("8F 06 00 11 00 00");
    }
    RIG_DONE();
}

TEST(tx_tid_0_is_sent_but_not_answered)
{
    enable();
    SEND("80 " TX_HEAD " 0F 01 04 01 01");
    SEND("83 " TX_HEAD " 0F");
    EXPECT_CALLS("submit_tx(0) submit_tx(3)");
    rig_tx_done(&r, 0, RCP_TX_NO_ACK);
    EXPECT_NONE();
    rig_tx_done(&r, 1, RCP_TX_NO_ACK);
    EXPECT("83 06 00 11 00 00");
    RIG_DONE();
}

TEST(disable_drops_queued_frames_after_the_echo)
{
    enable();
    SEND("83 " TX_HEAD " 0F");
    EXCHANGE("84 03 20 00", "84 06 20 00", "submit_tx(3) set_enabled(0) set_rx_on(0)");
    rig_tx_done(&r, 0, RCP_TX_ABORTED);
    EXPECT("83 06 00 0E 00 00");
    RIG_DONE();
}

/* ---- STREAM_RAW emit --------------------------------------------------------------------- */

static rcp_rx_frame_t frame;
static void deliver_frame(void *p)
{
    rig_t *g = p;
    g->cb.rx_frame(g->cb_ctx, &frame);
}

static void data_request(void)
{
    frame = (rcp_rx_frame_t){.timestamp_us = 1000000, .flags = RCP_RX_FLAG_ACKED_FP,
                             .rssi_dbm = -60, .lqi = 255, .channel = 15, .len = 12};
    rig_hex(frame.psdu, sizeof frame.psdu, "63 88 5A 62 10 00 00 34 12 04 A4 FE");
}

TEST(rx_vector)
{
    const spinel_vector_t *v = &spinel_vectors[16];
    REQUIRE(!strcmp(v->name, "rx_data_request"));
    data_request();
    for (unsigned k = 0; k < 4; k++) { /* both enables are needed */
        rig_init(&r);
        if (k & 1)
            SEND("81 03 20 01");
        if (k & 2)
            SEND("81 03 37 01");
        r.out_head = r.out_count = 0;
        r.calls[0] = 0;
        rig_process(&r, deliver_frame);
        CHECK_EQ(r.out_count, k == 3);
        CHECK_EQ(r.rcp.stats.rx_sent, k == 3);
    }
    CHECK_EQ(r.out[0].len, v->payload_len);
    CHECK_MEM(r.out[0].data, v->payload, v->payload_len);
    CHECK(!r.out[0].solicited);
    r.out_head = r.out_count = 0;
    RIG_DONE();
}

static void rx_ready(void)
{
    enable();
    EXCHANGE("81 03 37 01", "81 06 37 01", "set_rx_on(1)");
}

TEST(rx_longest_frame_and_64_bit_time)
{
    rx_ready();
    frame = (rcp_rx_frame_t){.timestamp_us = 0x1122334455667788u, .rssi_dbm = -100, .lqi = 1,
                             .channel = 26, .len = 127};
    memset(frame.psdu, 0x7E, 127); /* everything escaped */
    rig_process(&r, deliver_frame);
    REQUIRE(r.out_count == 1);
    const uint8_t *o = r.out[0].data;
    CHECK_EQ(r.out[0].len, 3 + 2 + 127 + 4 + 12 + 3 + 7);
    CHECK_EQ(o[3], 127);
    CHECK_EQ(o[4], 0);
    CHECK_EQ(o[5 + 126], 0x7E);
    uint8_t tail[26];
    rig_hex(tail, sizeof tail,
            "9C 80 00 00 0A 00 1A 01 88 77 66 55 44 33 22 11 01 00 00 05 00 00 00 00 00 00");
    CHECK_MEM(o + 132, tail, 26);
    r.out_head = r.out_count = 0;
    RIG_DONE();
}

TEST(rx_dropped_when_transport_is_full)
{
    rx_ready();
    data_request();
    r.refuse_unsolicited = true;
    for (int i = 0; i < 100; i++)
        rig_process(&r, deliver_frame);
    CHECK_EQ(r.rcp.stats.rx_dropped, 100);
    CHECK_EQ(r.rcp.stats.rx_sent, 0);
    EXCHANGE("81 02 21", "81 06 21 0B", ""); /* replies still get through */
    r.refuse_all = true;
    SEND("81 02 21");
    CHECK_EQ(r.rcp.stats.replies_lost, 1);
    r.refuse_all = r.refuse_unsolicited = false;
    rig_process(&r, deliver_frame);
    CHECK_EQ(r.rcp.stats.rx_sent, 1);
    r.out_head = r.out_count = 0;
    RIG_DONE();
}

TEST(debug_text)
{
    rig_init(&r);
    spinel_rcp_debug(&r.rcp, "hi");
    CHECK(!r.out[0].solicited);
    EXPECT("80 06 70 68 69 00");
    char text[600];
    memset(text, 'x', sizeof text);
    text[599] = 0;
    spinel_rcp_debug(&r.rcp, text);
    CHECK_EQ(r.out[0].len, SPINEL_TX_FRAME_MAX);
    CHECK_EQ(r.out[0].data[SPINEL_TX_FRAME_MAX - 1], 0);
    CHECK_EQ(r.out[0].data[SPINEL_TX_FRAME_MAX - 2], 'x');
    r.out_head = r.out_count = 0;
    RIG_DONE();
}

/* ---- energy scan ------------------------------------------------------------------------- */

static uint8_t scan_ch;
static int8_t scan_dbm;
static void deliver_scan(void *p)
{
    rig_t *g = p;
    g->cb.energy_scan_done(g->cb_ctx, scan_ch, scan_dbm);
}
static void scan_done(uint8_t ch, int8_t dbm)
{
    scan_ch = ch;
    scan_dbm = dbm;
    rig_process(&r, deliver_scan);
}

TEST(scan_one_channel)
{
    enable();
    SEND("81 03 31 14");
    SEND("81 03 32 F4 01");
    EXPECT("81 06 31 14");
    EXPECT("81 06 32 F4 01");
    EXCHANGE("82 03 30 02", "82 06 30 02", "energy_scan(20,500)");
    EXCHANGE("83 02 30", "83 06 30 02", "");
    EXCHANGE("84 03 21 0F", "84 06 00 04", ""); /* no retuning now */
    EXCHANGE("85 03 30 02", "85 06 00 04", ""); /* nor a second scan */
    scan_done(20, -75);
    EXPECT("80 06 39 14 B5"); /* vectors scan_result, scan_idle */
    EXPECT("80 06 30 00");
    EXCHANGE("84 03 21 0F", "84 06 21 0F", "set_channel(15)");
    EXCHANGE("83 02 30", "83 06 30 00", "");
    scan_done(20, -75); /* a stray report is ignored */
    RIG_DONE();
}

TEST(scan_list_ascending)
{
    enable();
    SEND("81 03 31 1A 0B 0F");
    EXPECT("81 06 31 0B 0F 1A");
    EXCHANGE("82 03 30 02", "82 06 30 02", "energy_scan(11,100)");
    scan_done(11, -90);
    EXPECT("80 06 39 0B A6");
    EXPECT_CALLS("energy_scan(15,100)");
    scan_done(15, -128);
    EXPECT("80 06 39 0F 80");
    EXPECT_CALLS("energy_scan(26,100)");
    EXPECT_NONE();
    scan_done(26, 0);
    EXPECT("80 06 39 1A 00");
    EXPECT("80 06 30 00");
    EXPECT_CALLS("");
    RIG_DONE();
}

TEST(scan_cancel)
{
    enable();
    SEND("81 03 31 0B 0C 0D");
    EXPECT("81 06 31 0B 0C 0D");
    EXCHANGE("82 03 30 02", "82 06 30 02", "energy_scan(11,100)");
    EXCHANGE("83 03 30 00", "83 06 30 00", "");
    EXCHANGE("84 03 30 02", "84 06 00 04", ""); /* still ending */
    scan_done(11, -90);
    EXPECT("80 06 39 0B A6");
    EXPECT("80 06 30 00");
    EXCHANGE("84 03 30 02", "84 06 30 02", "energy_scan(11,100)"); /* the mask is kept */
    RIG_DONE();
}

TEST(scan_errors)
{
    rig_init(&r);
    SEND("81 03 31 0B 0C");
    EXPECT("81 06 31 0B 0C");
    EXCHANGE("81 03 30 02", "81 06 00 04", ""); /* disabled */
    SEND("81 03 20 01");
    EXPECT("81 06 20 01");
    r.calls[0] = 0;
    r.fail = RCP_ERR_TIMEOUT;
    r.fail_op = "energy_scan";
    EXCHANGE("81 03 30 02", "81 06 00 01", "energy_scan(11,100)");
    r.fail = RCP_OK;
    EXCHANGE("81 03 30 02", "81 06 30 02", "energy_scan(11,100)");
    r.fail = RCP_ERR_BUSY; /* the second channel cannot be started: finish */
    scan_done(11, -90);
    EXPECT("80 06 39 0B A6");
    EXPECT("80 06 30 00");
    EXPECT_CALLS("energy_scan(12,100)");
    r.fail = RCP_OK;
    SEND("81 03 31");
    EXPECT("81 06 31");
    EXCHANGE("81 03 30 02", "81 06 00 03", ""); /* empty mask */
    RIG_DONE();
}

TEST(scan_ended_by_disable)
{
    enable();
    SEND("81 03 31 0B 0C");
    EXPECT("81 06 31 0B 0C");
    EXCHANGE("82 03 30 02", "82 06 30 02", "energy_scan(11,100)");
    EXCHANGE("83 03 20 00", "83 06 20 00", "set_enabled(0) set_rx_on(0)");
    EXCHANGE("83 02 30", "83 06 30 00", "");
    EXCHANGE("83 03 21 0F", "83 06 21 0F", "set_channel(15)");
    RIG_DONE();
}

/* ---- resets ------------------------------------------------------------------------------ */

static void configure(void)
{
    static const char *const cmds[] = {
        "81 03 20 01", "81 03 37 01", "81 03 3B 00", "81 03 21 14", "81 03 24 01",
        "81 03 25 01", "81 03 31 0B", "81 03 32 01 00", "81 03 34 11 12 13 14 15 16 17 18",
        "81 03 35 00 00", "81 03 36 62 10", "81 03 38 02", "81 03 83 26 01"};
    rig_init(&r);
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++)
        SEND(cmds[i]);
    r.out_head = r.out_count = 0;
    r.calls[0] = 0;
}

static void expect_defaults(void)
{
    static const char *const want[] = {"20 00", "37 00", "3B 01", "21 0B", "24 B5", "25 05",
                                       "30 00", "31", "32 64 00", ("34 " HWADDR), "35 FE FF",
                                       "36 FF FF", "38 00", "83 26 00"};
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        char cmd[16], reply[64];
        snprintf(cmd, sizeof cmd, "81 02 %.*s", strncmp(want[i], "83", 2) ? 2 : 5, want[i]);
        snprintf(reply, sizeof reply, "81 06 %s", want[i]);
        EXCHANGE(cmd, reply, "");
    }
}

TEST(reset_stack)
{
    static const char *const forms[] = {"8A 01 02", "8A 01", "80 01 02"}; /* the last: Ziggurat */
    for (size_t i = 0; i < 3; i++) {
        configure();
        SEND("83 " TX_HEAD " 0F");
        SEND("84 " TX_HEAD " 0F");
        r.calls[0] = 0;
        EXCHANGE(forms[i], "80 06 00 70", "reset()");
        EXPECT_NONE();
        rig_tx_done(&r, 0, RCP_TX_OK); /* must never be answered */
        EXPECT_NONE();
        expect_defaults();
        /* a full queue is available again */
        SEND("81 03 20 01");
        EXPECT("81 06 20 01");
        for (unsigned k = 0; k < 14; k++)
            SEND("85 " TX_HEAD " 0F");
        EXPECT_NONE();
        r.calls[0] = 0;
        RIG_DONE();
    }
}

TEST(reset_during_scan)
{
    configure();
    SEND("81 03 30 02");
    EXPECT("81 06 30 02");
    r.calls[0] = 0;
    EXCHANGE("81 01 02", "80 06 00 70", "reset()");
    scan_done(11, -90);
    EXPECT_NONE();
    RIG_DONE();
}

TEST(reset_platform_and_bad_types)
{
    configure();
    EXCHANGE("81 01 01", "80 06 00 72", "platform_reset() reset()"); /* simulator returns */
    expect_defaults();
    configure();
    EXCHANGE("81 01 03", "81 06 00 03", ""); /* BOOTLOADER */
    EXCHANGE("81 01 00", "81 06 00 03", "");
    EXCHANGE("81 02 21", "81 06 21 14", ""); /* nothing was lost */
    RIG_DONE();
}

TEST(reset_failure_is_not_announced)
{
    configure();
    r.fail = RCP_ERR_TIMEOUT;
    EXCHANGE("81 01 02", "81 06 00 01", "reset()");
    RIG_DONE();
}

static void deliver_reset(void *p)
{
    rig_t *g = p;
    g->cb.radio_reset(g->cb_ctx, RCP_RESET_FAULT);
}

#define REAPPLY                                                                                    \
    "set_channel(20) set_pan_id(1062) set_short_addr(0000) set_ext_addr(1112131415161718) "        \
    "set_promiscuous(2) set_tx_power(1) set_cca_threshold(1) set_enabled(1) set_rx_on(0)"

TEST(radio_restart_reapplies_configuration)
{
    configure();
    SEND("81 03 30 02");
    EXPECT("81 06 30 02");
    r.calls[0] = 0;
    rig_process(&r, deliver_reset);
    EXPECT("80 06 00 73");
    EXPECT_CALLS(REAPPLY);
    EXCHANGE("81 02 83 26", "81 06 83 26 00", ""); /* source match stays off */
    EXCHANGE("81 02 30", "81 06 30 00", "");       /* the scan is forgotten */
    EXCHANGE("81 02 21", "81 06 21 14", "");
    RIG_DONE();
}

TEST(restore_after_crash)
{
    configure();
    spinel_rcp_config_t saved;
    spinel_rcp_get_config(&r.rcp, &saved);
    CHECK(saved.phy_enabled && saved.raw_stream && !saved.rx_on_when_idle);
    CHECK_EQ(saved.channel, 20);
    CHECK_EQ(saved.pan_id, 0x1062);

    rig_init(&r);
    CHECK(spinel_rcp_restore(&r.rcp, &saved));
    EXPECT_NONE();
    EXPECT_CALLS(REAPPLY);
    spinel_rcp_start(&r.rcp, RCP_RESET_CRASH);
    EXPECT("80 06 00 74");
    EXCHANGE("81 02 36", "81 06 36 62 10", "");
    RIG_DONE();

    rig_init(&r);
    r.fail = RCP_ERR_FAILED;
    r.fail_op = "set_short_addr";
    CHECK(!spinel_rcp_restore(&r.rcp, &saved));
    EXPECT_CALLS("set_channel(20) set_pan_id(1062) set_short_addr(0000) reset()");
    expect_defaults();

    rig_init(&r);
    saved.channel = 27;
    CHECK(!spinel_rcp_restore(&r.rcp, &saved));
    saved.channel = 26;
    saved.promiscuous = 3;
    CHECK(!spinel_rcp_restore(&r.rcp, &saved));
    expect_defaults();
    RIG_DONE();
}

/* ---- robustness -------------------------------------------------------------------------- */

TEST(line_errors_do_not_stop_the_dialogue)
{
    rig_init(&r);
    const spinel_vector_t *q = &spinel_vectors[2];
    uint8_t w[16];
    memcpy(w, q->wire, q->wire_len);
    w[2] ^= 1;
    rig_feed(&r, w, q->wire_len, 3);
    EXPECT_NONE();
    CHECK_EQ(r.rcp.stats.hdlc_errors, 1);
    rig_feed(&r, q->wire, q->wire_len, 3);
    EXPECT("82 06 01 04 03");
    RIG_DONE();
}

static uint32_t fuzz_seed;
static void deliver_anything(void *p)
{
    rig_t *g = p;
    if (g->tx_count) {
        result = (rcp_tx_result_t){.tid = g->tx[0].tid,
                                   .status = (rcp_tx_status_t)(zbtest_rand(&fuzz_seed) % 5),
                                   .acked = zbtest_rand(&fuzz_seed) & 1};
        g->cb.tx_done(g->cb_ctx, &result);
        memmove(&g->tx[0], &g->tx[1], sizeof g->tx - sizeof g->tx[0]);
        g->tx_count--;
    }
    if (zbtest_rand(&fuzz_seed) % 8 == 0)
        g->cb.energy_scan_done(g->cb_ctx, 11, -50);
    if (zbtest_rand(&fuzz_seed) % 512 == 0)
        g->cb.radio_reset(g->cb_ctx, RCP_RESET_FAULT);
}

/* Well-framed random payloads, biased to real commands and ids, and raw random octets. */
TEST(fuzz)
{
    static const uint8_t ids[][2] = {{0x20}, {0x21}, {0x25}, {0x30}, {0x31}, {0x32}, {0x34},
                                     {0x37}, {0x71}, {0x71}, {0x71}, {0x83, 0x26}, {0x84, 0x26},
                                     {0x85, 0x26}, {0xF0, 0x79}, {0x05}};
    fuzz_seed = 12345;
    rig_init(&r);
    unsigned replies = 0;
    for (unsigned k = 0; k < 100000; k++) {
        uint8_t p[64] = {0}, wire[200]; /* a frame made longer below must not end in stack garbage */
        size_t n = 1 + zbtest_rand(&fuzz_seed) % 48;
        for (size_t i = 0; i < n; i++)
            p[i] = (uint8_t)zbtest_rand(&fuzz_seed);
        if (k % 4) {
            p[0] = 0x80 | (p[0] & 0x0F);
            p[1] = (uint8_t)(2 + p[1] % 4);
            const uint8_t *id = ids[p[2] % (sizeof ids / sizeof ids[0])];
            p[2] = id[0];
            if (id[1])
                p[3] = id[1];
            else if (id[0] == 0x71) {
                p[3] = (uint8_t)(5 + p[3] % 20);
                p[4] = 0;
                p[5 + p[3]] = 15;
                n = n < 6u + p[3] ? 6u + p[3] : n;
            }
        }
        if (k % 16 == 0)
            rig_feed(&r, p, n, 7);
        else
            rig_feed(&r, wire, hdlc_encode(wire, sizeof wire, p, n), 64);
        if (k % 3 == 0)
            rig_process(&r, deliver_anything);
        CHECK(r.rcp.tx_count <= RCP_TX_QUEUE_LEN);
        CHECK(r.tx_count <= RCP_TX_QUEUE_LEN);
        if (strstr(r.calls, "reset()"))
            r.tx_count = 0;
        replies += r.out_count;
        r.out_head = r.out_count = 0;
        r.calls[0] = 0;
    }
    CHECK(replies > 50000);
    CHECK(r.rcp.stats.tx_accepted > 1000);
    CHECK_EQ(r.rcp.stats.replies_lost, 0);
    TRACE("%u replies, %u transmits\n", replies, (unsigned)r.rcp.stats.tx_accepted);
    RIG_DONE();
}

ZBTEST_MAIN()
