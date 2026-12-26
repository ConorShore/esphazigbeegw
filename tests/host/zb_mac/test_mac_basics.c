// SPDX-License-Identifier: AGPL-3.0-or-later
/* Ring and constants of zb_mac. Scaffold test: keep, and add test_srcmatch.c etc. */
#include "rcp_radio.h"
#include "zb_mac_rx.h"
#include "zb_mac_tx.h"
#include "zb_spsc.h"
#include "zb_srcmatch.h"
#include "zbtest.h"

#include <pthread.h>

TEST(spsc_fill_and_drain)
{
    zb_spsc_t q;
    uint32_t i;
    zb_spsc_init(&q, 4);
    CHECK(!zb_spsc_can_pop(&q, &i));
    for (uint32_t k = 0; k < 4; k++) {
        CHECK(zb_spsc_can_push(&q, &i));
        CHECK_EQ(i, k);
        zb_spsc_push(&q);
    }
    CHECK(!zb_spsc_can_push(&q, &i));
    CHECK_EQ(zb_spsc_count(&q), 4);
    CHECK(zb_spsc_can_pop(&q, &i));
    CHECK_EQ(i, 0);
    zb_spsc_pop(&q);
    CHECK(zb_spsc_can_push(&q, &i));
    CHECK_EQ(i, 0);
}

TEST(spsc_index_wrap)
{
    zb_spsc_t q;
    uint32_t i;
    zb_spsc_init(&q, 2);
    atomic_store(&q.head, UINT32_MAX);
    atomic_store(&q.tail, UINT32_MAX);
    for (int k = 0; k < 5; k++) {
        REQUIRE(zb_spsc_can_push(&q, &i));
        zb_spsc_push(&q);
        CHECK_EQ(zb_spsc_count(&q), 1);
        REQUIRE(zb_spsc_can_pop(&q, &i));
        zb_spsc_pop(&q);
    }
}

#define N_ITEMS 200000u
static zb_spsc_t tq;
static uint32_t titem[8];
static void *producer(void *arg)
{
    uint32_t i;
    for (uint32_t k = 0; k < N_ITEMS;) {
        if (zb_spsc_can_push(&tq, &i)) {
            titem[i] = k++;
            zb_spsc_push(&tq);
        }
    }
    return arg;
}
TEST(spsc_two_threads)
{
    pthread_t t;
    uint32_t i;
    zb_spsc_init(&tq, 8);
    REQUIRE(pthread_create(&t, NULL, producer, NULL) == 0);
    unsigned wrong = 0;
    for (uint32_t k = 0; k < N_ITEMS;) {
        if (zb_spsc_can_pop(&tq, &i)) {
            wrong += titem[i] != k++;
            zb_spsc_pop(&tq);
        }
    }
    pthread_join(t, NULL);
    CHECK_EQ(wrong, 0);
}

/* Values from IEEE 802.15.4-2006 (docs/research/05, section 2.2). */
TEST(mac_timing_constants)
{
    CHECK_EQ(ZB_CSMA_MIN_BE, 3);
    CHECK_EQ(ZB_CSMA_MAX_BE, 5);
    CHECK_EQ(ZB_CSMA_UNIT_US, 20 * ZB_SYMBOL_US);
    CHECK_EQ(ZB_CCA_US, 8 * ZB_SYMBOL_US);
    CHECK_EQ(ZB_ACK_WAIT_US, 54 * ZB_SYMBOL_US);
    CHECK_EQ(ZB_TURNAROUND_US, 12 * ZB_SYMBOL_US);
    /* An on-time ACK fits in the wait, and so does one that is 100 us late. */
    CHECK(ZB_TURNAROUND_US + 100 + ZB_ACK_AIR_US <= ZB_ACK_WAIT_US);
}

/* Links every stub; asserts nothing about unimplemented behaviour. */
static uint32_t zero_rng(void *ctx)
{
    (void)ctx;
    return 0;
}
TEST(links)
{
    static zb_srcmatch_t m;
    zb_srcmatch_init(&m);
    CHECK(zb_srcmatch_pending_short(&m, 0x1234)); /* disabled: always pending */
    CHECK(zb_srcmatch_pending_ext(&m, 1));
    CHECK(zb_srcmatch_pending_none(&m));
    static zb_txq_t q;
    zb_txq_init(&q);
    CHECK(zb_txq_peek(&q) == NULL);
    zb_mac_tx_t tx;
    zb_mac_tx_init(&tx, -75, zero_rng, NULL);
    CHECK_EQ(zb_mac_tx_current(&tx).kind, ZB_TX_DO_IDLE);
    const zb_mac_rx_cfg_t cfg = {.srcmatch = &m};
    zb_mac_rx_t rx;
    zb_mac_rx_begin(&rx, &cfg, 5);
    CHECK_EQ(zb_mac_rx_end(&rx, false)->accept, ZB_DECISION_NO); /* bad FCS */
}

ZBTEST_MAIN()
