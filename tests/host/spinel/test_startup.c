// SPDX-License-Identifier: AGPL-3.0-or-later
/* The exact messages the two host stacks send, transcribed from their sources, in order, with
 * the replies they need. Payloads are given without HDLC framing.
 *   zoh:      zigbee-on-host src/drivers/ot-rcp-driver.ts start(), formNetwork(), startSniffer(),
 *             startEnergyScan(), stop(); TIDs run 1..14 (nextSpinelTID)
 *   Ziggurat: crates/ziggurat-phy-spinel/src/lib.rs apply_config(), energy_detect(),
 *             tx_frame_to_spinel(); crates/ziggurat-spinel client.rs; RESET uses TID 0 */
#include "rig.h"
#include "zbtest.h"

static rig_t r;

typedef struct {
    const char *host, *reply, *ops;
} step_t;

static void play(const step_t *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        SEND(s[i].host);
        EXPECT(s[i].reply);
        EXPECT_CALLS(s[i].ops);
        EXPECT_NONE();
    }
}
#define PLAY(s) play((s), sizeof (s) / sizeof (s)[0])

static const step_t zoh_start[] = {
    {"82 02 01", "82 06 01 04 03", ""},                         /* PROTOCOL_VERSION */
    {"83 02 02", "83 06 02 54 45 53 54 2F 31 2E 30 00", ""},    /* NCP_VERSION */
    {"84 02 03", "84 06 03 03", ""},                            /* INTERFACE_TYPE */
    {"85 02 B0 01", "85 06 B0 01 0C", ""},                      /* RCP_API_VERSION */
    {"86 02 B1 01", "86 06 B1 01 04", ""},                      /* RCP_MIN_HOST_API_VERSION */
    {"87 01 02", "80 06 00 70", "reset()"},                     /* RESET, STACK */
};

TEST(zoh_start_and_form_network)
{
    static const step_t form[] = {
        {"88 03 20 01", "88 06 20 01", "set_enabled(1) set_rx_on(0)"},
        {"89 03 21 0F", "89 06 21 0F", "set_channel(15)"},
        {"8A 03 25 05", "8A 06 25 05", "set_tx_power(5)"},
        /* zoh's default eui64, "ZoHonZ2M" read little endian */
        {"8B 03 34 4D 32 5A 6E 6F 48 6F 5A", "8B 06 34 4D 32 5A 6E 6F 48 6F 5A",
         "set_ext_addr(4d325a6e6f486f5a)"},
        {"8C 03 35 00 00", "8C 06 35 00 00", "set_short_addr(0000)"},
        {"8D 03 36 62 1A", "8D 06 36 62 1A", "set_pan_id(1a62)"},
        {"8E 03 3B 01", "8E 06 3B 01", "set_rx_on(0)"},
        {"81 03 37 01", "81 06 37 01", "set_rx_on(1)"},
        {"82 02 25", "82 06 25 05", ""},
        {"83 02 26", "83 06 26 A5", "get_rssi()"},
        {"84 02 27", "84 06 27 A1", ""},
        {"85 02 24", "85 06 24 B5", ""},
    };
    static const step_t stop[] = {
        {"86 03 20 00", "86 06 20 00", "set_enabled(0) set_rx_on(0)"},
        {"87 03 37 00", "87 06 37 00", "set_rx_on(0)"},
    };
    rig_init(&r);
    const uint8_t flush = 0x7E;
    rig_feed(&r, &flush, 1, 1);
    PLAY(zoh_start);
    PLAY(form);
    PLAY(stop);
    CHECK_EQ(r.rcp.stats.hdlc_errors, 0);
    RIG_DONE();
}

TEST(zoh_sniffer)
{
    static const step_t sniff[] = {
        {"88 03 20 01", "88 06 20 01", "set_enabled(1) set_rx_on(0)"},
        {"89 03 21 19", "89 06 21 19", "set_channel(25)"},
        {"8A 03 38 02", "8A 06 38 02", "set_promiscuous(2)"},
        {"8B 03 3B 01", "8B 06 3B 01", "set_rx_on(0)"},
        {"8C 03 37 01", "8C 06 37 01", "set_rx_on(1)"},
        /* stopSniffer */
        {"8D 03 38 00", "8D 06 38 00", "set_promiscuous(0)"},
        {"8E 03 20 00", "8E 06 20 00", "set_enabled(0) set_rx_on(0)"},
        {"81 03 37 00", "81 06 37 00", "set_rx_on(0)"},
    };
    rig_init(&r);
    PLAY(zoh_start);
    PLAY(sniff);
    RIG_DONE();
}

static uint8_t channel;
static void deliver(void *p)
{
    rig_t *g = p;
    g->cb.energy_scan_done(g->cb_ctx, channel, -75);
}

TEST(zoh_energy_scan)
{
    static const step_t scan[] = {
        {"88 02 26", "88 06 26 A5", "get_rssi()"},
        {"89 02 27", "89 06 27 A1", ""},
        {"8A 03 20 01", "8A 06 20 01", "set_enabled(1) set_rx_on(0)"},
        {"8B 03 25 05", "8B 06 25 05", "set_tx_power(5)"},
        {"8C 03 3B 01", "8C 06 3B 01", "set_rx_on(0)"},
        {"8D 03 31 0B 0F", "8D 06 31 0B 0F", ""},
        {"8E 03 32 C8 00", "8E 06 32 C8 00", ""},
        {"81 03 30 02", "81 06 30 02", "energy_scan(11,200)"},
    };
    static const step_t stop[] = {
        {"82 03 32 64 00", "82 06 32 64 00", ""},
        {"83 03 30 00", "83 06 30 00", ""},
        {"84 03 20 00", "84 06 20 00", "set_enabled(0) set_rx_on(0)"},
    };
    rig_init(&r);
    PLAY(zoh_start);
    PLAY(scan);
    channel = 11;
    rig_process(&r, deliver);
    EXPECT("80 06 39 0B B5");
    EXPECT_CALLS("energy_scan(15,200)");
    channel = 15;
    rig_process(&r, deliver);
    EXPECT("80 06 39 0F B5");
    EXPECT("80 06 30 00");
    PLAY(stop);
    RIG_DONE();
}

TEST(ziggurat_start_and_scan)
{
    static const step_t start[] = {
        {"81 02 08", "81 06 08 01 02 03 04 05 06 07 08", ""}, /* hw_eui64 */
        {"80 01 02", "80 06 00 70", "reset()"},
        /* apply_config */
        {"82 03 20 01", "82 06 20 01", "set_enabled(1) set_rx_on(0)"},
        {"83 03 21 0F", "83 06 21 0F", "set_channel(15)"},
        {"84 03 38 00", "84 06 38 00", "set_promiscuous(0)"},
        {"85 03 34 00 12 4B 00 01 02 03 04", "85 06 34 00 12 4B 00 01 02 03 04",
         "set_ext_addr(00124b0001020304)"},
        {"86 03 35 00 00", "86 06 35 00 00", "set_short_addr(0000)"},
        {"87 03 36 62 10", "87 06 36 62 10", "set_pan_id(1062)"},
        {"81 03 3B 01", "81 06 3B 01", "set_rx_on(0)"},
        {"82 03 37 01", "82 06 37 01", "set_rx_on(1)"},
        {"83 03 83 26 01", "83 06 83 26 01", "src_match_enable(1)"},
        {"84 03 84 26", "84 06 00 00", "src_match_short(replace)"},
        {"85 03 85 26", "85 06 00 00", "src_match_ext(replace)"},
        {"86 03 25 08", "86 06 25 08", "set_tx_power(8)"},
        /* an indirect frame is waiting for a child */
        {"87 03 84 26 34 12", "87 06 00 00", "src_match_short(replace,1234)"},
        {"81 03 85 26 00 12 4B 00 AA BB CC DD", "81 06 00 00",
         "src_match_ext(replace,00124b00aabbccdd)"},
        /* energy_detect(20, 500 ms): one channel at a time */
        {"82 03 31 14", "82 06 31 14", ""},
        {"83 03 32 F4 01", "83 06 32 F4 01", ""},
        {"84 03 30 02", "84 06 30 02", "energy_scan(20,500)"},
    };
    static const step_t home[] = {{"85 03 21 0F", "85 06 21 0F", "set_channel(15)"}};
    rig_init(&r);
    PLAY(start);
    channel = 20;
    rig_process(&r, deliver);
    EXPECT("80 06 39 14 B5");
    EXPECT("80 06 30 00");
    PLAY(home);
    RIG_DONE();
}

ZBTEST_MAIN()
